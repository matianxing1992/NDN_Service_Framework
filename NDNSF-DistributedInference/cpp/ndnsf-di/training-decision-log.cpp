#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-decision-log.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-private-checkpoint-file.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-object-delivery.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace ndnsf::di {

namespace {

constexpr char SLOT_SCHEMA_V1[] = "ndnsf-di-training-decision-slot-v1";
constexpr char SLOT_PREFIX[] = "decision-";
constexpr char SLOT_SUFFIX[] = ".json";

/** Serialize the capacity check, slot lookup and publication across processes.
 *  The snapshot saver can hold the directory lock for the entire session, so
 *  use a separate, stable inode. Closing the fd also releases it on a crash. */
class DecisionWriteLock
{
public:
  explicit DecisionWriteLock(const std::filesystem::path& directory)
  {
    m_fd = ::open((directory / ".decision-log.lock").c_str(),
                  O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    struct stat info{};
    if (m_fd < 0 || ::fstat(m_fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_uid != ::geteuid() || info.st_nlink != 1 || info.st_size != 0 ||
        (info.st_mode & 07777) != 0600 || ::flock(m_fd, LOCK_EX) != 0) {
      if (m_fd >= 0)
        ::close(m_fd);
      throw std::runtime_error("training decision log lock unavailable");
    }
  }

  DecisionWriteLock(const DecisionWriteLock&) = delete;
  DecisionWriteLock& operator=(const DecisionWriteLock&) = delete;

  ~DecisionWriteLock()
  {
    ::close(m_fd);
  }

private:
  int m_fd;
};

std::uint64_t
defaultNowMs()
{
  return static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
}

std::string
attemptTag(const std::string& planDigest, const std::string& requestId,
           std::uint64_t attemptEpoch)
{
  const auto digest = nativePlanningDigest(nativeCanonicalJson(NativeJson{
    {"plan_digest", planDigest}, {"request_id", requestId},
    {"attempt_epoch", attemptEpoch}}));
  // The digest carries a "sha256:" prefix that must not reach a file name.
  return digest.compare(0, 7, "sha256:") == 0 ? digest.substr(7) : digest;
}

std::string
slotFileName(const TrainingDecisionKey& key)
{
  return std::string(SLOT_PREFIX) + attemptTag(key.planDigest, key.requestId, key.attemptEpoch) +
         "-" + std::to_string(key.attemptEpoch) + "-" + std::to_string(key.version) + SLOT_SUFFIX;
}

bool
isSlotFileName(const std::string& name)
{
  return name.size() > std::string(SLOT_PREFIX).size() + std::string(SLOT_SUFFIX).size() &&
         name.compare(0, std::string(SLOT_PREFIX).size(), SLOT_PREFIX) == 0 &&
         name.compare(name.size() - std::string(SLOT_SUFFIX).size(),
                      std::string(SLOT_SUFFIX).size(), SLOT_SUFFIX) == 0;
}

void
requireValidDecision(const TrainingDecisionRecord& decision)
{
  if (decision.planDigest.empty() || decision.requestId.empty() ||
      decision.parameterDigest.empty()) {
    throw std::invalid_argument(
      "training decision record lacks a plan, request or parameter digest");
  }
  if (decision.attemptEpoch == 0)
    throw std::invalid_argument("training decision record lacks a current attempt");
  if (decision.version == 0)
    throw std::invalid_argument("training decision record has no committed version");
  if (decision.members.empty())
    throw std::invalid_argument("training decision record carries no contributing member");
  if (!std::is_sorted(decision.members.begin(), decision.members.end()) ||
      std::adjacent_find(decision.members.begin(), decision.members.end()) !=
        decision.members.end()) {
    throw std::invalid_argument("training decision record member set is not sorted and unique");
  }
}

std::string
slotWire(const TrainingDecisionRecord& decision, const std::string& recordCanonical,
         std::uint64_t expiresAtMs)
{
  return nativeCanonicalJson(NativeJson{
    {"schema", SLOT_SCHEMA_V1},
    {"record_digest", nativePlanningDigest(recordCanonical)},
    {"record", nativeParseJson(recordCanonical)},
    {"expires_at_ms", expiresAtMs}});
}

/** Read one slot. An unreadable or self-inconsistent slot is a read failure,
 *  never an empty slot. A null `key` reads the record without checking which
 *  slot it is filed under. */
TrainingDecisionLookup
readSlot(const std::filesystem::path& path, const TrainingDecisionKey* key,
         TrainingDecisionRecord* record, std::uint64_t* expiresAtMs)
{
  // Open the actual slot once. A dangling link must never look like an empty
  // slot, and an unexpected FIFO must not block admission.
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    return errno == ENOENT ? TrainingDecisionLookup::Undecided :
                            TrainingDecisionLookup::ReadFailure;
  }
  struct stat info{};
  char buffer[TRAINING_OBJECT_CONTROL_MAX_BYTES];
  ssize_t size = -1;
  if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == ::geteuid() &&
      info.st_nlink == 1 && (info.st_mode & 07777) == 0600 && info.st_size > 0 &&
      static_cast<std::uint64_t>(info.st_size) <= sizeof(buffer)) {
    do {
      size = ::read(fd, buffer, sizeof(buffer));
    } while (size < 0 && errno == EINTR);
  }
  ::close(fd);
  if (size <= 0 || size != info.st_size)
    return TrainingDecisionLookup::ReadFailure;
  try {
    const auto slot = nativeParseJson(std::string(buffer, static_cast<std::size_t>(size)), 4);
    if (!slot.is_object() || slot.size() != 4 ||
        slot.at("schema").get<std::string>() != SLOT_SCHEMA_V1) {
      return TrainingDecisionLookup::ReadFailure;
    }
    const auto& stored = slot.at("record");
    const auto canonical = nativeCanonicalJson(stored);
    if (slot.at("record_digest").get<std::string>() != nativePlanningDigest(canonical))
      return TrainingDecisionLookup::ReadFailure;
    TrainingDecisionRecord decoded;
    decoded.planDigest = stored.at("plan_digest").get<std::string>();
    decoded.requestId = stored.at("request_id").get<std::string>();
    decoded.attemptEpoch = stored.at("attempt_epoch").get<std::uint64_t>();
    decoded.version = stored.at("version").get<std::uint64_t>();
    decoded.members = stored.at("members").get<std::vector<std::string>>();
    decoded.parameterDigest = stored.at("parameter_digest").get<std::string>();
    requireValidDecision(decoded);
    if (key != nullptr &&
        (decoded.planDigest != key->planDigest || decoded.requestId != key->requestId ||
         decoded.attemptEpoch != key->attemptEpoch || decoded.version != key->version)) {
      // The slot does not describe the key it is filed under.
      return TrainingDecisionLookup::ReadFailure;
    }
    if (record != nullptr)
      *record = std::move(decoded);
    if (expiresAtMs != nullptr)
      *expiresAtMs = slot.at("expires_at_ms").get<std::uint64_t>();
    return TrainingDecisionLookup::Decided;
  }
  catch (const std::exception&) {
    return TrainingDecisionLookup::ReadFailure;
  }
}

std::vector<std::filesystem::path>
slotPaths(const std::filesystem::path& directory, const std::string& namePrefix)
{
  std::vector<std::filesystem::path> paths;
  std::error_code error;
  std::filesystem::directory_iterator entries(directory, error);
  if (error)
    throw std::runtime_error("training decision log directory cannot be listed");
  for (const auto& entry : entries) {
    const auto name = entry.path().filename().string();
    if (!isSlotFileName(name))
      continue;
    if (!namePrefix.empty() && name.compare(0, namePrefix.size(), namePrefix) != 0)
      continue;
    paths.push_back(entry.path());
  }
  std::sort(paths.begin(), paths.end());
  return paths;
}

std::uint64_t
countSlots(const std::filesystem::path& directory)
{
  return static_cast<std::uint64_t>(slotPaths(directory, {}).size());
}

std::uint64_t
pruneExpiredSlots(const std::filesystem::path& directory, std::uint64_t nowMs)
{
  std::uint64_t removed = 0;
  for (const auto& path : slotPaths(directory, {})) {
    std::uint64_t expiresAtMs = 0;
    // Only a readable record whose bound has ended may be dropped; an
    // unreadable slot is kept, because its history is unknown.
    if (readSlot(path, nullptr, nullptr, &expiresAtMs) != TrainingDecisionLookup::Decided)
      continue;
    if (nowMs < expiresAtMs)
      continue;
    std::error_code error;
    if (std::filesystem::remove(path, error) && !error)
      ++removed;
  }
  return removed;
}

} // namespace

std::uint64_t
TrainingDecisionRetention::boundMs() const
{
  if (requestValidityMs > std::numeric_limits<std::uint64_t>::max() - replayWindowMs)
    throw std::overflow_error("training decision retention bound overflows");
  return requestValidityMs + replayWindowMs;
}

std::string
nativeTrainingDecisionRecordCanonical(const TrainingDecisionRecord& decision)
{
  requireValidDecision(decision);
  return nativeCanonicalJson(NativeJson{
    {"schema", TRAINING_DECISION_RECORD_SCHEMA_V1},
    {"plan_digest", decision.planDigest},
    {"request_id", decision.requestId},
    {"attempt_epoch", decision.attemptEpoch},
    {"version", decision.version},
    {"members", decision.members},
    {"parameter_digest", decision.parameterDigest}});
}

std::string
nativeTrainingDecisionRecordWire(const TrainingDecisionRecord& decision)
{
  return nativeTrainingDecisionRecordCanonical(decision);
}

void
nativeTrainingRequireRestrictedDirectory(const std::filesystem::path& directory)
{
  if (directory.empty())
    throw std::invalid_argument("training restricted directory is empty");
  struct stat existing{};
  if (::lstat(directory.c_str(), &existing) != 0) {
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error)
      throw std::runtime_error("training restricted directory cannot be created");
    if (::chmod(directory.c_str(), S_IRWXU) != 0)
      throw std::runtime_error("training restricted directory mode cannot be set");
    if (::lstat(directory.c_str(), &existing) != 0)
      throw std::runtime_error("training restricted directory is unavailable");
  }
  if (!S_ISDIR(existing.st_mode))
    throw std::runtime_error("training restricted directory is not a directory");
  if (existing.st_uid != ::geteuid())
    throw std::runtime_error("training restricted directory is not owned by this user");
  if ((existing.st_mode & 0777) != 0700)
    throw std::runtime_error("training restricted directory is not owner-only");
}

TrainingDecisionLog::TrainingDecisionLog(Options options)
  : m_options(std::move(options))
{
  if (m_options.maxRecords == 0)
    throw std::invalid_argument("training decision log requires a reserved record capacity");
  (void)m_options.retention.boundMs();
  if (!m_options.nowMs)
    m_options.nowMs = defaultNowMs;
  nativeTrainingRequireRestrictedDirectory(m_options.directory);
}

std::filesystem::path
TrainingDecisionLog::slotPath(const TrainingDecisionKey& key) const
{
  return m_options.directory / slotFileName(key);
}

TrainingDecisionLookup
TrainingDecisionLog::lookup(const TrainingDecisionKey& key, TrainingDecisionRecord* record) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return readSlot(slotPath(key), &key, record, nullptr);
}

TrainingDecisionLookup
TrainingDecisionLog::record(const TrainingDecisionRecord& decision, bool requireNew)
{
  const auto canonical = nativeTrainingDecisionRecordCanonical(decision);
  const TrainingDecisionKey key{decision.planDigest, decision.requestId, decision.attemptEpoch,
                                decision.version};
  std::lock_guard<std::mutex> lock(m_mutex);
  const DecisionWriteLock writer(m_options.directory);
  const auto path = slotPath(key);
  TrainingDecisionRecord existing;
  const auto state = readSlot(path, &key, &existing, nullptr);
  if (state == TrainingDecisionLookup::ReadFailure)
    throw std::runtime_error("training decision slot exists but cannot be read");
  if (state == TrainingDecisionLookup::Decided) {
    // Only a byte-identical replay is accepted; the slot is never rewritten.
    if (nativeTrainingDecisionRecordCanonical(existing) != canonical)
      throw std::invalid_argument("training decision slot already holds a different decision");
    if (requireNew)
      throw std::runtime_error("training decision publication already claimed");
    return TrainingDecisionLookup::Decided;
  }

  const auto bound = m_options.retention.boundMs();
  const auto now = m_options.nowMs();
  if (now > std::numeric_limits<std::uint64_t>::max() - bound)
    throw std::overflow_error("training decision retention deadline overflows");
  // Reserve the retention capacity before the slot is written; expired records
  // are reclaimed first, and a full log refuses the record instead of growing.
  if (countSlots(m_options.directory) >= m_options.maxRecords) {
    (void)pruneExpiredSlots(m_options.directory, now);
    if (countSlots(m_options.directory) >= m_options.maxRecords)
      throw std::runtime_error("training decision log retention capacity is exhausted");
  }
  const auto wire = slotWire(decision, canonical, now + bound);
  if (wire.size() > TRAINING_OBJECT_CONTROL_MAX_BYTES)
    throw std::invalid_argument("training decision slot exceeds the control size limit");
  try {
    detail::writePrivateCheckpointBytes(path, wire);
  }
  catch (const std::exception&) {
    // An uncertain write outcome is resolved from the exact slot.
    TrainingDecisionRecord raced;
    if (readSlot(path, &key, &raced, nullptr) == TrainingDecisionLookup::Decided &&
        nativeTrainingDecisionRecordCanonical(raced) == canonical) {
      return TrainingDecisionLookup::Decided;
    }
    throw;
  }
  return TrainingDecisionLookup::Decided;
}

TrainingDecisionScan
TrainingDecisionLog::scan(const std::string& planDigest, const std::string& requestId,
                          std::uint64_t attemptEpoch,
                          std::vector<TrainingDecisionRecord>* records) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  const auto prefix = std::string(SLOT_PREFIX) + attemptTag(planDigest, requestId, attemptEpoch) +
                      "-" + std::to_string(attemptEpoch) + "-";
  bool failed = false;
  std::vector<TrainingDecisionRecord> found;
  for (const auto& path : slotPaths(m_options.directory, prefix)) {
    // The file name carries the attempt identity, so an unreadable slot of this
    // attempt blocks the scan instead of being skipped.
    TrainingDecisionRecord decoded;
    const auto name = path.filename().string();
    const auto suffix = std::string(SLOT_SUFFIX);
    const auto versionText = name.substr(prefix.size(),
                                         name.size() - prefix.size() - suffix.size());
    TrainingDecisionKey key{planDigest, requestId, attemptEpoch, 0};
    try {
      key.version = std::stoull(versionText);
    }
    catch (const std::exception&) {
      failed = true;
      continue;
    }
    const auto state = readSlot(path, &key, &decoded, nullptr);
    if (state != TrainingDecisionLookup::Decided || name != slotFileName(key)) {
      failed = true;
      continue;
    }
    found.push_back(std::move(decoded));
  }
  std::sort(found.begin(), found.end(),
            [] (const TrainingDecisionRecord& left, const TrainingDecisionRecord& right) {
              return left.version < right.version;
            });
  // The outcome is decided before the records are moved out: `found` is empty
  // after the move, so reading it afterwards would report an attempt that holds
  // decisions as undecided.
  const bool any = !found.empty();
  if (records != nullptr)
    *records = std::move(found);
  if (failed)
    return TrainingDecisionScan::ReadFailure;
  return any ? TrainingDecisionScan::Decided : TrainingDecisionScan::None;
}

std::uint64_t
TrainingDecisionLog::pruneExpired()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  const DecisionWriteLock writer(m_options.directory);
  return pruneExpiredSlots(m_options.directory, m_options.nowMs());
}

std::uint64_t
TrainingDecisionLog::retainedRecords() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return countSlots(m_options.directory);
}

} // namespace ndnsf::di
