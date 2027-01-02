#include "provider-compute-benchmark.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/onnx/CudaDeviceIdentity.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderResourceProbe.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

#include <fcntl.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace ndnsf::di {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::duration<double, std::milli>;
constexpr std::size_t MAX_RESULT = 64 * 1024;

std::int64_t
nowMs()
{
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string
lineFrom(const fs::path& file, const std::string& prefix = {})
{
  std::ifstream input(file);
  std::string line;
  while (std::getline(input, line)) {
    if (line.compare(0, prefix.size(), prefix) == 0)
      return line.substr(prefix.size());
  }
  return {};
}

NativeJson
environment(const NativeModelRunnerSpec& spec, std::uint64_t cpuLimit,
            std::uint64_t memoryMiB, std::uint64_t deviceMiB)
{
  ProviderResourceProbeConfig probe;
  probe.providerName = "/benchmark";
  probe.providerBootId = "local";
  probe.limits.cpuMillicores = cpuLimit;
  const auto actual = LinuxProviderResourceProbe(probe).sample(std::chrono::milliseconds(1000));
  const auto cpu = actual.effectiveCpuMillicores();
  const auto budget = actual.cgroupMemoryLimitBytes.value_or(actual.hostAvailableMemoryBytes);
  if (!actual.isMeasured() || cpu < 1000ULL * spec.onnxCpuThreads ||
      std::min(actual.hostAvailableMemoryBytes, budget) < 512ULL * 1024 * 1024 ||
      (memoryMiB && memoryMiB < 512) || (deviceMiB && deviceMiB < 512))
    throw std::runtime_error("benchmark allocation insufficient");
  const auto host = lineFrom("/etc/machine-id");
  const auto affinity = lineFrom("/proc/self/status", "Cpus_allowed_list:\t");
  const auto model = lineFrom("/proc/cpuinfo", "model name\t: ");
  if (host.empty() || affinity.empty() || model.empty())
    throw std::runtime_error("benchmark CPU identity unavailable");
  NativeJson topology = NativeJson::array();
  cpu_set_t allowed;
  if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
    throw std::runtime_error("benchmark affinity unavailable");
  for (int id = 0; id < CPU_SETSIZE; ++id) {
    if (!CPU_ISSET(id, &allowed)) continue;
    const fs::path path = "/sys/devices/system/cpu/cpu" + std::to_string(id);
    std::string node;
    for (const auto& entry : fs::directory_iterator(path)) {
      if (entry.path().filename().string().rfind("node", 0) == 0)
        node = entry.path().filename().string();
    }
    topology.push_back({id, lineFrom(path / "topology/thread_siblings_list"), node});
  }
  // Include the installed application, DI library and loaded ORT in the local cache identity.
  NativeJson binaries;
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line)) {
    const auto pos = line.find('/');
    if (pos == std::string::npos || line.find("r-xp") == std::string::npos) continue;
    const fs::path path = line.substr(pos);
    const auto name = path.filename().string();
    if (name == "di-native-provider" || name.rfind("libndnsf-distributed-inference", 0) == 0 ||
        name.rfind("libonnxruntime.", 0) == 0) {
      binaries[name] = {path.string(), fs::file_size(path),
                        fs::last_write_time(path).time_since_epoch().count()};
    }
  }
  NativeJson result = {{"host", nativePlanningDigest(host)}, {"cpu", model},
                       {"affinity", affinity}, {"topology", topology}, {"backend", spec.backend},
                       {"binaries", binaries}, {"threads", spec.onnxCpuThreads},
                       {"cpu_cap", cpuLimit}, {"cpu_millicores", cpu},
                       {"memory_mib", memoryMiB}, {"device_mib", deviceMiB}};
  if (spec.backend == "onnxruntime-cuda") {
    const auto uuid = queryCudaDeviceUuid(std::stoi(spec.metadata.at("deviceId")));
    result["gpu"] = uuid;
    result["driver"] = lineFrom("/proc/driver/nvidia/version");
    result["ordinal"] = spec.metadata.at("deviceId");
    if (result["driver"] == "")
      throw std::runtime_error("benchmark driver identity unavailable");
  }
  return result;
}

NativeJson
measure(const NativeModelRunnerSpec& spec, const ProviderBenchmark& request,
        std::uint64_t cpuLimit, std::uint64_t memoryMiB, std::uint64_t deviceMiB,
        bool refresh, bool exclusive)
{
  const auto env = environment(spec, cpuLimit, memoryMiB, deviceMiB);
  const auto key = nativePlanningDigest(env.dump());
  const auto cache = fs::path(request.store) / "measurement.json";
  if (!refresh && fs::is_regular_file(cache) && fs::file_size(cache) <= MAX_RESULT) {
    std::ifstream input(cache);
    const std::string text(std::istreambuf_iterator<char>{input}, {});
    auto saved = nativeParseJson(text, 8);
    const auto identity = saved.at("measurement_id");
    saved.erase("measurement_id");
    if (identity != nativePlanningDigest(saved.dump()))
      throw std::runtime_error("benchmark cache identity mismatch");
    const auto now = nowMs();
    if (saved.at("config_digest") == key && saved.at("suite_digest") == request.digest &&
        saved.at("environment") == env && saved.at("measured_at_ms") <= now &&
        saved.at("expires_at_ms") > now && saved.at("score_ms") > 0) {
      saved["measurement_id"] = identity;
      saved["reused"] = true;
      return saved;
    }
  }
  if (!exclusive)
    throw std::runtime_error("benchmark resource in use");
  auto result = OnnxRuntimeModelRunner::benchmark(spec, request.digest);
  if (environment(spec, cpuLimit, memoryMiB, deviceMiB) != env ||
      (env.contains("gpu") && env.at("gpu") != result.at("uuid")))
    throw std::runtime_error("benchmark execution resources changed");
  const auto time = nowMs();
  result["config_digest"] = key;
  result["environment"] = env;
  result["measured_at_ms"] = time;
  result["expires_at_ms"] = time + 86400000;
  result["network"] = {{"nodes", 1}, {"links", NativeJson::array()}, {"network_io", false}};
  result["reused"] = false;
  return result;
}

} // namespace

void
ProviderBenchmark::run(const std::string& backend, const std::vector<std::string>& devices,
                       unsigned threads, std::uint64_t cpuLimit, std::uint64_t memoryMiB,
                       std::uint64_t deviceMiB, bool standalone,
                       const volatile std::sig_atomic_t& stop)
{
  result = nullptr;
  resourceLock.reset();
  const auto start = Clock::now();
  const auto deadline = start + std::chrono::seconds(15);
  NativeModelRunnerSpec spec;
  // The model's runner and the fixed FP32 benchmark use the same device.
  spec.backend = isGgufFolderBackend(backend)
    ? (backend == GGUF_FOLDER_CPU_BACKEND ? "onnxruntime-cpu" : "onnxruntime-cuda")
    : backend;
  spec.path = suite;
  spec.onnxCpuThreads = threads;
  if (spec.backend == "onnxruntime-cuda") {
    if (devices.size() != 1 || devices[0].rfind("cuda:", 0) != 0 || threads != 1)
      throw std::invalid_argument("benchmark requires one CUDA device");
    const auto id = devices[0].substr(5);
    if (id.empty() || id.size() > 4 || id.find_first_not_of("0123456789") != std::string::npos)
      throw std::invalid_argument("invalid benchmark CUDA ordinal");
    spec.metadata["deviceId"] = id;
    if (deviceMiB) spec.metadata["gpuMemLimitMb"] = std::to_string(deviceMiB);
  }
  else if (spec.backend != "onnxruntime-cpu" ||
           (!devices.empty() && devices != std::vector<std::string>{"cpu"})) {
    throw std::invalid_argument("invalid benchmark backend");
  }
  if (!fs::path(suite).is_absolute() || !fs::path(store).is_absolute() ||
      digest.size() != 71 || digest.rfind("sha256:", 0) != 0)
    throw std::invalid_argument("benchmark requires absolute suite, private store and digest");
  const int fd = open(store.c_str(), O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW | O_RDONLY);
  if (fd < 0) throw std::runtime_error("benchmark store unavailable");
  resourceLock = std::shared_ptr<void>(nullptr, [fd] (void*) { close(fd); });
  struct stat status{};
  if (fstat(fd, &status) || status.st_uid != geteuid() || (status.st_mode & 0077))
    throw std::runtime_error("benchmark store must be private");
  // Serialize starts on this allocation. Serving processes keep a shared lock.
  auto lock = [&] (int mode) { return flock(fd, mode | LOCK_NB) == 0; };
  bool exclusive = lock(LOCK_EX);
  while (!exclusive && !lock(LOCK_SH)) {
    if (stop || Clock::now() >= deadline)
      throw std::runtime_error("benchmark lock timeout");
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    exclusive = lock(LOCK_EX);
  }
  if (stop) throw std::runtime_error("benchmark cancelled");
  if (standalone && !exclusive)
    throw std::runtime_error("benchmark allocation busy");

  std::unique_ptr<FILE, decltype(&fclose)> output(std::tmpfile(), fclose);
  if (!output) throw std::runtime_error("benchmark temporary record unavailable");
  const auto parent = getpid();
  const pid_t child = fork();
  if (child < 0) throw std::runtime_error("benchmark worker creation failed");
  if (child == 0) {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent) _exit(1);
    NativeJson record;
    try {
      record = measure(spec, *this, cpuLimit, memoryMiB, deviceMiB, standalone, exclusive);
    }
    catch (const std::exception& error) {
      record = {{"error", error.what()}};
    }
    const auto text = record.dump();
    _exit(text.size() <= MAX_RESULT &&
          fwrite(text.data(), 1, text.size(), output.get()) == text.size() &&
          fflush(output.get()) == 0 ? 0 : 1);
  }
  int code = 0;
  struct rusage usage{};
  for (;;) {
    const auto waited = wait4(child, &code, WNOHANG, &usage);
    if (waited == child) break;
    if (waited < 0 && errno != EINTR) {
      if (errno != ECHILD) {
        kill(child, SIGKILL);
        while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
      }
      throw std::runtime_error("benchmark wait failed");
    }
    if (stop || Clock::now() >= deadline) {
      kill(child, SIGKILL);
      while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
      throw std::runtime_error(stop ? "benchmark cancelled" : "benchmark timeout");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (stop || Clock::now() >= deadline || !WIFEXITED(code) || WEXITSTATUS(code))
    throw std::runtime_error("benchmark interrupted");
  rewind(output.get());
  std::string text(MAX_RESULT, '\0');
  text.resize(fread(text.data(), 1, text.size(), output.get()));
  auto record = nativeParseJson(text, 8);
  if (record.contains("error")) throw std::runtime_error(record.at("error").get<std::string>());
  if (!record.at("reused").get<bool>()) {
    record["peak_rss_kib"] = usage.ru_maxrss;
    record["total_ms"] = Milliseconds(Clock::now() - start).count();
    record["over_budget"] = record.at("total_ms") > 10000;
    record["measurement_id"] = nativePlanningDigest(record.dump());
    const auto path = fs::path(store) / "measurement.json";
    const auto tmp = path.string() + ".tmp";
    std::ofstream saved;
    saved.exceptions(std::ios::failbit | std::ios::badbit);
    saved.open(tmp);
    saved << record.dump();
    saved.close();
    fs::rename(tmp, path);
  }
  if (exclusive && !lock(LOCK_SH)) throw std::runtime_error("benchmark lock conversion failed");
  record["startup_ms"] = Milliseconds(Clock::now() - start).count();
  result = std::move(record);
}

} // namespace ndnsf::di
