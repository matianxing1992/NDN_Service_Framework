#include "shared-model-source.hpp"

#include "NativePlanning.hpp"

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>

#include <openssl/crypto.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace ndnsf::di {
namespace {

namespace fs = std::filesystem;

void
check(bool ok)
{
  if (!ok)
    throw std::runtime_error("DI_SHARED_MODEL_SOURCE_INVALID");
}

std::string
identity(const NativeJson& row)
{
  auto backend = row.at("backend").get<std::string>();
  if (backend == "onnxruntime-cpu" || backend == "onnxruntime-cuda")
    backend = "onnxruntime";
  return nativePlanningDigest(nativeCanonicalJson(NativeJson::array({
    row.at("artifact_digest"), row.at("model_manifest_digest"), row.at("graph_digest"),
    row.at("role"), row.at("rank"), backend, row.at("protection_epoch")})));
}

std::vector<std::uint8_t>
readVerified(const fs::path& file, std::uint64_t size, const std::string& digest)
{
  check(fs::is_regular_file(fs::symlink_status(file)) && fs::file_size(file) == size);
  std::ifstream input(file, std::ios::binary);
  std::vector<std::uint8_t> wire(size);
  check(input.read(reinterpret_cast<char*>(wire.data()), size).good() &&
        nativePlanningDigest(wire.data(), wire.size()) == digest);
  return wire;
}

// Seed Providers can share weights. Serialize only the short file updates,
// never network retrieval. Closing the directory releases the lock on errors.
template<typename F>
void
withSeedLock(const fs::path& root, const std::function<bool()>& active, F write)
{
  struct Directory
  {
    int fd;
    ~Directory() { if (fd >= 0) ::close(fd); }
  } dir{::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)};
  check(dir.fd >= 0);
  while (::flock(dir.fd, LOCK_EX | LOCK_NB) != 0) {
    check(errno == EWOULDBLOCK && active());
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  check(active());
  write();
}

NativeJson
readIndex(const fs::path& file)
{
  check(fs::is_regular_file(fs::symlink_status(file)) && fs::file_size(file) <= 32U << 20);
  std::ifstream input(file);
  return NativeJson::parse(input);
}

// Preparation uses exclusive creation. An interrupted write is never indexed
// and cannot be mistaken for a complete object on a subsequent attempt.
void
store(const fs::path& path, const std::uint8_t* bytes, std::size_t size)
{
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0400);
  check(fd >= 0);
  std::size_t done = 0;
  while (done < size) {
    const auto n = ::write(fd, bytes + done, size - done);
    if (n <= 0)
      break;
    done += n;
  }
  const bool closed = ::close(fd) == 0;
  if (!closed || done != size) {
    ::unlink(path.c_str());
    throw std::runtime_error("DI_SHARED_MODEL_PREPARATION_WRITE_FAILED");
  }
}

} // namespace

std::set<std::string>
NativeStoredModelObjectKeyLease::objectNames() const
{
  check(m_finalized);
  std::set<std::string> result;
  for (const auto& entry : m_entries)
    result.insert(entry.first);
  return result;
}

void
NativeStoredModelObjectKeyLease::bindSharedSource(const std::string& directory)
{
  check(m_finalized && m_sharedSource.empty() && !directory.empty());
  m_sharedSource = directory;
}

std::vector<std::uint8_t>
NativeStoredModelObjectKeyLease::readShared(const ndn::Name& name) const
{
  check(hasSharedSource());
  const auto& ref = object(name);
  const auto file = fs::path(m_sharedSource) / ref.ciphertextDigest.substr(7);
  return open(name, readVerified(file, ref.ciphertextBytes, ref.ciphertextDigest));
}

NativeSharedModelSource::NativeSharedModelSource(const NativeJson& config)
  : m_root(config.at("root").get<std::string>())
  , m_prepare(config.at("mode") == "prepare")
{
  check(config.size() == 3 && fs::path(m_root).is_absolute() &&
        fs::canonical(m_root) == fs::path(m_root) && fs::is_directory(m_root));
  const auto& visible = config.at("visible");
  if (m_prepare) {
    check(visible.is_array() && visible.empty());
    return;
  }
  check(config.at("mode") == "shared_verified");
  const auto manifest = fs::path(m_root) / "source.json";
  const auto source = readIndex(manifest);
  m_publication = source.at("publication").get<std::string>();
  const auto& objects = source.at("objects");
  check(objects.is_object() && !objects.empty() && objects.size() <= 4096);
  std::set<std::string> available;
  for (auto it = objects.begin(); it != objects.end(); ++it) {
    const auto digest = it->at("digest").get<std::string>();
    const auto bytes = it->at("bytes").get<std::uint64_t>();
    check(digest.size() == 71 && digest.compare(0, 7, "sha256:") == 0 &&
          digest.find_first_not_of("0123456789abcdef", 7) == std::string::npos &&
          bytes > 28 && bytes <= (1ULL << 30) + 28);
    const auto file = fs::path(m_root) / digest.substr(7);
    check(fs::is_regular_file(fs::symlink_status(file)) && fs::file_size(file) == bytes);
    available.insert(digest);
    m_objects.emplace(it.key(), Object{digest, bytes});
  }
  const auto& roles = source.at("roles");
  check(roles.is_object() && roles.size() <= MAX_NATIVE_PLACEMENT_CANDIDATE_ARTIFACTS);
  for (auto it = roles.begin(); it != roles.end(); ++it) {
    auto& names = m_roles[it.key()];
    check(it->is_array() && !it->empty());
    for (const auto& name : *it)
      check(m_objects.count(name.get<std::string>()) && names.insert(name.get<std::string>()).second);
  }
  if (visible == "all")
    m_visible = std::move(available);
  else {
    check(visible.is_array());
    for (const auto& item : visible) {
      const auto digest = item.get<std::string>();
      check(available.count(digest) && m_visible.insert(digest).second);
    }
  }
}

void
NativeSharedModelSource::apply(NativeProviderResidencySnapshotV4& snapshot) const
{
  if (m_prepare || !snapshot.known)
    return;
  std::lock_guard<std::mutex> lock(m_mutex);
  for (auto& row : snapshot.rows) {
    if (row.at("state") != "ABSENT_ACQUIRABLE")
      continue;
    const auto role = m_roles.find(identity(row));
    if (role == m_roles.end()) {
      if (!m_visible.empty())
        row["missing_verified_bytes"] = nullptr;
      continue;
    }
    std::uint64_t total = 0;
    std::uint64_t missing = 0;
    for (const auto& name : role->second) {
      const auto& object = m_objects.at(name);
      total += object.bytes;
      if (!m_visible.count(object.digest))
        missing += object.bytes;
    }
    if (row.at("missing_verified_bytes") != total) {
      row["missing_verified_bytes"] = nullptr;
      continue;
    }
    row["missing_verified_bytes"] = missing;
    if (missing == 0 && row.value("acquirable", false))
      row["state"] = "CANONICAL_ONLY";
  }
}

std::uint64_t
NativeSharedModelSource::acquire(NativeStoredModelObjectKeyLease& lease,
  const NativeJson& candidate,
  const std::function<std::vector<std::uint8_t>(const ndn::Name&)>& fetch,
  const std::function<bool()>& active,
  const std::function<void(const ndn::Name&)>& verified)
{
  const auto names = lease.objectNames();
  const auto role = identity(candidate);
  const auto& publication = lease.publication().rootWireDigest;
  check(!names.empty() && !lease.hasSharedSource() && active());
  std::set<std::string> visible;
  const auto manifestPath = fs::path(m_root) / "source.json";
  if (m_prepare && fs::exists(manifestPath))
    check(readIndex(manifestPath).at("publication") == publication);
  if (!m_prepare) {
    const auto known = m_roles.find(role);
    check(m_publication == publication && (known == m_roles.end() || known->second == names));
    std::lock_guard<std::mutex> lock(m_mutex);
    visible = m_visible;
  }
  NativeJson index = NativeJson::object();
  std::uint64_t downloaded = 0;
  for (const auto& uri : names) {
    const ndn::Name name(uri);
    const auto& ref = lease.object(name);
    const auto& digest = ref.ciphertextDigest;
    if (!m_prepare) {
      const auto it = m_objects.find(uri);
      check(it != m_objects.end() && it->second.digest == digest &&
            it->second.bytes == ref.ciphertextBytes);
      if (visible.count(digest))
        continue;
    }
    check(active());
    const auto wire = fetch(name);
    check(wire.size() == ref.ciphertextBytes &&
          nativePlanningDigest(wire.data(), wire.size()) == digest);
    auto plain = lease.open(name, wire);
    OPENSSL_cleanse(plain.data(), plain.size());
    check(active());
    downloaded += wire.size();
    if (verified)
      verified(name);
    if (m_prepare) {
      const auto path = fs::path(m_root) / digest.substr(7);
      withSeedLock(m_root, active, [&] {
        if (fs::exists(path))
          (void)readVerified(path, ref.ciphertextBytes, digest);
        else
          store(path, wire.data(), wire.size());
      });
      index[uri] = {{"digest", digest}, {"bytes", ref.ciphertextBytes}};
    }
  }
  check(active());
  if (m_prepare) {
    withSeedLock(m_root, active, [&] {
      const auto path = fs::path(m_root) / "source.json";
      auto manifest = fs::exists(path) ? readIndex(path) : NativeJson{
        {"publication", publication}, {"objects", NativeJson::object()},
        {"roles", NativeJson::object()}};
      check(manifest.at("publication") == publication);
      auto& objects = manifest.at("objects");
      for (auto it = index.begin(); it != index.end(); ++it) {
        check(!objects.contains(it.key()) || objects.at(it.key()) == it.value());
        objects[it.key()] = it.value();
      }
      auto& roles = manifest.at("roles");
      check(!roles.contains(role) || roles.at(role) == NativeJson(names));
      roles[role] = names;
      check(roles.size() <= MAX_NATIVE_PLACEMENT_CANDIDATE_ARTIFACTS && objects.size() <= 4096);
      const auto json = nativeCanonicalJson(manifest);
      check(json.size() <= 32U << 20);
      const auto temporary = fs::path(m_root) / ("source.tmp." + std::to_string(::getpid()));
      store(temporary, reinterpret_cast<const std::uint8_t*>(json.data()), json.size());
      fs::rename(temporary, path);
    });
  }
  check(active());
  lease.bindSharedSource(m_root);
  return downloaded;
}

void
NativeSharedModelSource::complete(const std::set<std::string>& admittedNames)
{
  if (m_prepare)
    return;
  std::lock_guard<std::mutex> lock(m_mutex);
  for (const auto& name : admittedNames)
    m_visible.insert(m_objects.at(name).digest);
}

} // namespace ndnsf::di
