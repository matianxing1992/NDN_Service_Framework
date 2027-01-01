#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-gguf-logits-runner.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <thread>
#include <atomic>
#include <csignal>
#include <cstddef>
#include <fcntl.h>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>
#include <mutex>
#include <poll.h>

namespace ndnsf::di::deepseek {
namespace {

bool waitFd(int descriptor, short events, std::uint32_t timeoutMs);

bool
writeAll(int descriptor, const char* data, std::size_t size, std::uint32_t timeoutMs = 0)
{
  std::size_t offset = 0;
  while (offset < size) {
    if (!waitFd(descriptor, POLLOUT, timeoutMs))
      return false;
    const auto written = write(descriptor, data + offset, std::min<std::size_t>(size - offset, 4096));
    if (written < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (written == 0) return false;
    offset += static_cast<std::size_t>(written);
  }
  return true;
}

bool
readExact(int descriptor, void* data, std::size_t size, std::uint32_t timeoutMs = 0)
{
  std::size_t offset = 0;
  auto* bytes = static_cast<char*>(data);
  while (offset < size) {
    if (!waitFd(descriptor, POLLIN, timeoutMs))
      return false;
    const auto got = read(descriptor, bytes + offset, size - offset);
    if (got < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (got == 0) return false;
    offset += static_cast<std::size_t>(got);
  }
  return true;
}

bool
waitFd(int descriptor, short events, std::uint32_t timeoutMs)
{
  if (timeoutMs == 0)
    return true;
  pollfd entry{descriptor, events, 0};
  int result = 0;
  do {
    result = poll(&entry, 1, static_cast<int>(timeoutMs));
  } while (result < 0 && errno == EINTR);
  return result > 0 && (entry.revents & events) != 0;
}

const NamedTensorView*
findInput(const RoleExecutionContext& context, const std::string& name,
          std::vector<NamedTensor>& decoded, std::vector<NamedTensorView>& views)
{
  for (const auto& [scope, bundle] : context.inputsByScope) {
    if (bundle.localTensors) {
      views = decodeTensorBundleViews(bundle);
      for (const auto& view : views)
        if (view.name == name || scope == name) return &view;
    } else if (!bundle.payload.empty()) {
      decoded = decodeTensorBundle(bundle.payload);
      for (const auto& tensor : decoded)
        if (tensor.name == name || scope == name) {
          views.push_back({tensor.name, tensor.elementType, tensor.shape,
                            {tensor.payload.data(), tensor.payload.size()}});
          return &views.back();
        }
    }
  }
  return nullptr;
}

std::vector<std::int64_t>
tokenIds(const NamedTensorView& input)
{
  std::vector<std::int64_t> tokens;
  if (input.elementType == TensorElementType::Int64) {
    if (input.payload.size() % sizeof(std::int64_t) != 0)
      throw std::runtime_error("GGUF_RUNNER_TOKEN_TYPE");
    tokens.resize(input.payload.size() / sizeof(std::int64_t));
    std::memcpy(tokens.data(), input.payload.data(), input.payload.size());
  } else if (input.elementType == TensorElementType::Int32) {
    if (input.payload.size() % sizeof(std::int32_t) != 0)
      throw std::runtime_error("GGUF_RUNNER_TOKEN_TYPE");
    tokens.resize(input.payload.size() / sizeof(std::int32_t));
    for (std::size_t index = 0; index < tokens.size(); ++index) {
      std::int32_t value = 0;
      std::memcpy(&value, input.payload.data() + index * sizeof(value),
                  sizeof(value));
      tokens[index] = value;
    }
  } else {
    throw std::runtime_error("GGUF_RUNNER_TOKEN_TYPE");
  }
  return tokens;
}

bool
parseMoeFlag(const std::string& text)
{
  if (text == "true" || text == "1")
    return true;
  if (text == "false" || text == "0")
    return false;
  throw std::runtime_error("GGUF_SERVE_CPU_MOE_INVALID");
}

std::uint32_t
parseMoeCacheMib(const std::string& text)
{
  std::uint32_t value = 0;
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end ||
      value > GGUF_MOE_CACHE_MIB_LIMIT) {
    throw std::runtime_error("GGUF_SERVE_MOE_CACHE_INVALID");
  }
  return value;
}

std::uint32_t
parseMoeCacheCpuSharePct(const std::string& text)
{
  std::uint32_t value = 0;
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end ||
      value > GGUF_MOE_CACHE_CPU_SHARE_PCT_LIMIT) {
    throw std::runtime_error("GGUF_SERVE_MOE_CACHE_CPU_SHARE_INVALID");
  }
  return value;
}

constexpr std::size_t GGUF_STRATA_STAGE_MAX_LINE_BYTES = 64 * 1024;
constexpr std::uint32_t GGUF_STRATA_STAGE_MAX_REPLY_ELEMENTS = 1U << 26;

std::uint64_t
nextGgufChildIdentity()
{
  static std::atomic<std::uint64_t> sequence{0};
  return sequence.fetch_add(1, std::memory_order_relaxed) + 1;
}

std::vector<std::string_view>
splitAsciiFields(std::string_view line)
{
  std::vector<std::string_view> fields;
  std::size_t index = 0;
  while (index < line.size()) {
    while (index < line.size() &&
           (line[index] == ' ' || line[index] == '\t')) {
      ++index;
    }
    if (index == line.size())
      break;
    const auto begin = index;
    while (index < line.size() && line[index] != ' ' && line[index] != '\t')
      ++index;
    fields.push_back(line.substr(begin, index - begin));
    if (fields.size() > 8)
      break;
  }
  return fields;
}

bool
parseStageU32(std::string_view text, std::uint32_t& value)
{
  if (text.empty() || text.size() > 10)
    return false;
  value = 0;
  const auto result =
    std::from_chars(text.data(), text.data() + text.size(), value);
  return result.ec == std::errc{} &&
    result.ptr == text.data() + text.size();
}

bool
validStrataStageProtocol(const GgufStrataStageProtocol& protocol)
{
  if (protocol.contextTokens == 0 || protocol.totalLayers == 0 ||
      protocol.layers.begin >= protocol.layers.end ||
      protocol.layers.end > protocol.totalLayers ||
      protocol.vocabularySize == 0 || protocol.prefillWidth == 0 ||
      protocol.verifyWidth == 0 || protocol.maxPrefillChunk == 0 ||
      protocol.maxPrefillChunk > protocol.contextTokens ||
      protocol.vocabularySize > GGUF_STRATA_STAGE_MAX_REPLY_ELEMENTS ||
      protocol.verifyWidth > GGUF_STRATA_STAGE_MAX_REPLY_ELEMENTS) {
    return false;
  }
  const auto prefillElements =
    static_cast<std::uint64_t>(protocol.maxPrefillChunk) *
    protocol.prefillWidth;
  return prefillElements <= GGUF_STRATA_STAGE_MAX_REPLY_ELEMENTS;
}

} // namespace

GgufStrataStageProtocol::GgufStrataStageProtocol(
  std::uint32_t contextTokensValue, std::uint32_t timeoutMsValue,
  GgufServeStageRange layersValue, std::uint32_t totalLayersValue,
  std::uint32_t vocabularySizeValue, std::uint32_t prefillWidthValue,
  std::uint32_t verifyWidthValue, std::uint32_t maxPrefillChunkValue)
  : contextTokens(contextTokensValue)
  , timeoutMs(timeoutMsValue)
  , layers(layersValue)
  , totalLayers(totalLayersValue)
  , vocabularySize(vocabularySizeValue)
  , prefillWidth(prefillWidthValue)
  , verifyWidth(verifyWidthValue)
  , maxPrefillChunk(maxPrefillChunkValue)
{
}

GgufFileIdentity
nativeGgufFileIdentity(const std::filesystem::path& path)
{
  struct stat info{};
  if (path.empty() || ::lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
    throw std::invalid_argument("DI_GGUF_FILE_IDENTITY");
  GgufFileIdentity identity;
  identity.path = path.string();
  identity.device = static_cast<std::uint64_t>(info.st_dev);
  identity.inode = static_cast<std::uint64_t>(info.st_ino);
  identity.size = static_cast<std::uint64_t>(info.st_size);
  identity.ctimeNs = static_cast<std::uint64_t>(info.st_ctim.tv_sec) * 1000000000ULL +
    static_cast<std::uint64_t>(info.st_ctim.tv_nsec);
  return identity;
}

GgufProcessBackend::GgufProcessBackend(std::string runner, std::string model,
                                       std::uint32_t threads,
                                       std::int32_t gpuLayers)
  : m_runner(std::move(runner))
  , m_model(std::move(model))
  , m_threads(threads)
  , m_gpuLayers(gpuLayers)
{
  if (m_runner.empty() || m_model.empty() || m_threads == 0 || m_gpuLayers < 0)
    throw std::invalid_argument("GGUF_PROCESS_BACKEND_ARGUMENT");
  if (access(m_runner.c_str(), X_OK) != 0)
    throw std::invalid_argument("GGUF_PROCESS_RUNNER_NOT_EXECUTABLE");
  if (access(m_model.c_str(), R_OK) != 0)
    throw std::invalid_argument("GGUF_PROCESS_MODEL_NOT_READABLE");
}

std::vector<float>
GgufProcessBackend::logits(const std::vector<std::int64_t>& tokens)
{
  if (tokens.empty())
    throw std::runtime_error("GGUF_PROCESS_TOKENS_EMPTY");
  std::string tokenText;
  for (const auto token : tokens) {
    if (!tokenText.empty()) tokenText += ',';
    tokenText += std::to_string(token);
  }
  char pathTemplate[] = "/tmp/ndnsf-gguf-logits-XXXXXX";
  const int descriptor = mkstemp(pathTemplate);
  if (descriptor < 0)
    throw std::runtime_error("GGUF_PROCESS_TEMP_FILE");
  close(descriptor);
  const std::string logitsPath(pathTemplate);
  std::vector<std::string> arguments = {
    m_runner, "-m", m_model, "--tokens", tokenText, "-n", "0",
    "-ngl", std::to_string(m_gpuLayers), "-t", std::to_string(m_threads),
    "-c", std::to_string(tokens.size() + 1), "--logits-out", logitsPath};
  std::vector<char*> argv;
  argv.reserve(arguments.size() + 1);
  for (auto& argument : arguments)
    argv.push_back(argument.data());
  argv.push_back(nullptr);
  const auto child = fork();
  if (child < 0) {
    unlink(logitsPath.c_str());
    throw std::runtime_error("GGUF_PROCESS_FORK");
  }
  if (child == 0) {
    const auto null = open("/dev/null", O_WRONLY);
    if (null >= 0) {
      dup2(null, STDOUT_FILENO);
      dup2(null, STDERR_FILENO);
      close(null);
    }
    execv(argv[0], argv.data());
    _exit(127);
  }
  int status = 0;
  if (waitpid(child, &status, 0) < 0) {
    unlink(logitsPath.c_str());
    throw std::runtime_error("GGUF_PROCESS_WAIT");
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    unlink(logitsPath.c_str());
    throw std::runtime_error("GGUF_PROCESS_RUNNER_FAILED");
  }
  std::FILE* input = std::fopen(logitsPath.c_str(), "rb");
  if (input == nullptr) {
    unlink(logitsPath.c_str());
    throw std::runtime_error("GGUF_PROCESS_LOGITS_OPEN");
  }
  std::fseek(input, 0, SEEK_END);
  const auto bytes = std::ftell(input);
  std::fseek(input, 0, SEEK_SET);
  if (bytes <= 0 || bytes % static_cast<long>(sizeof(float)) != 0) {
    std::fclose(input);
    unlink(logitsPath.c_str());
    throw std::runtime_error("GGUF_PROCESS_LOGITS_SIZE");
  }
  std::vector<float> result(static_cast<std::size_t>(bytes) / sizeof(float));
  if (std::fread(result.data(), sizeof(float), result.size(), input) != result.size()) {
    std::fclose(input);
    unlink(logitsPath.c_str());
    throw std::runtime_error("GGUF_PROCESS_LOGITS_READ");
  }
  std::fclose(input);
  unlink(logitsPath.c_str());
  return result;
}

struct GgufServeBackend::Process
{
  int child = -1;
  int input = -1;
  int output = -1;
  std::uint64_t instanceId = 0;
  std::uint32_t contextTokens = 0;
  bool failed = false;
  std::atomic<bool> cancelled{false};
  std::uint32_t timeoutMs = 0;
  bool incremental = false;
  bool receivesResidual = false;
  bool reportResidentDeviceMemory = false;
  std::atomic<std::uint64_t> residentDeviceMemoryMb{0};
  bool stage = false;
  GgufStrataStageProtocol stageProtocol;
  std::uint64_t stagePosition = 0;
  std::mutex mutex;

  [[noreturn]] void
  failStage(const char* code)
  {
    failed = true;
    throw std::runtime_error(code);
  }

  void
  launch(const std::vector<std::string>& argv,
              const std::vector<std::string>& environment);

  void
  readStageReady();

  void
  writeStage(std::string_view data);

  std::string
  readStageLine();

  std::uint32_t
  readStageU32();

  std::vector<float>
  readStageFloats(std::uint32_t count);
};

void
GgufServeBackend::Process::launch(
  const std::vector<std::string>& argv,
  const std::vector<std::string>& environment)
{
  std::vector<char*> childArgv;
  childArgv.reserve(argv.size() + 1);
  for (const auto& argument : argv)
    childArgv.push_back(const_cast<char*>(argument.c_str()));
  childArgv.push_back(nullptr);
  std::vector<char*> childEnv;
  childEnv.reserve(environment.size() + 1);
  for (const auto& field : environment)
    childEnv.push_back(const_cast<char*>(field.c_str()));
  childEnv.push_back(nullptr);

  int inputPipe[2] = {-1, -1};
  int outputPipe[2] = {-1, -1};
  if (pipe2(inputPipe, O_CLOEXEC) != 0)
    throw std::runtime_error("GGUF_SERVE_PIPE");
  if (pipe2(outputPipe, O_CLOEXEC) != 0) {
    close(inputPipe[0]);
    close(inputPipe[1]);
    throw std::runtime_error("GGUF_SERVE_PIPE");
  }
  const auto child = fork();
  if (child < 0) {
    close(inputPipe[0]);
    close(inputPipe[1]);
    close(outputPipe[0]);
    close(outputPipe[1]);
    throw std::runtime_error("GGUF_SERVE_FORK");
  }
  if (child == 0) {
    if (dup2(inputPipe[0], STDIN_FILENO) < 0 ||
        dup2(outputPipe[1], STDOUT_FILENO) < 0) {
      _exit(127);
    }
    if (inputPipe[0] != STDIN_FILENO && inputPipe[0] != STDOUT_FILENO)
      close(inputPipe[0]);
    if (inputPipe[1] != STDIN_FILENO && inputPipe[1] != STDOUT_FILENO)
      close(inputPipe[1]);
    if (outputPipe[0] != STDIN_FILENO && outputPipe[0] != STDOUT_FILENO)
      close(outputPipe[0]);
    if (outputPipe[1] != STDIN_FILENO && outputPipe[1] != STDOUT_FILENO)
      close(outputPipe[1]);
    if (environment.empty())
      execv(childArgv[0], childArgv.data());
    else
      execve(childArgv[0], childArgv.data(), childEnv.data());
    _exit(127);
  }
  close(inputPipe[0]);
  close(outputPipe[1]);
  this->child = child;
  input = inputPipe[1];
  output = outputPipe[0];
}

void
GgufServeBackend::Process::writeStage(std::string_view data)
{
  if (!data.empty() && !writeAll(input, data.data(), data.size(), timeoutMs))
    failStage("GGUF_STRATA_STAGE_WRITE");
}

std::string
GgufServeBackend::Process::readStageLine()
{
  std::string line;
  line.reserve(64);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (true) {
    const auto remaining =
      std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    // A closed pipe is readable as EOF even when poll only reports POLLHUP.
    if (remaining.count() <= 0 || !waitFd(output, POLLIN | POLLHUP, remaining.count()))
      failStage("GGUF_STRATA_STAGE_TIMEOUT");
    char byte = 0;
    const auto got = read(output, &byte, 1);
    if (got < 0) {
      if (errno == EINTR)
        continue;
      failStage("GGUF_STRATA_STAGE_READ");
    }
    if (got == 0)
      failStage("GGUF_STRATA_STAGE_EOF");
    if (byte == '\0')
      failStage("GGUF_STRATA_STAGE_LINE");
    if (byte == '\n')
      return line;
    line.push_back(byte);
    if (line.size() > GGUF_STRATA_STAGE_MAX_LINE_BYTES)
      failStage("GGUF_STRATA_STAGE_LINE");
  }
}

std::uint32_t
GgufServeBackend::Process::readStageU32()
{
  if (!waitFd(output, POLLIN, timeoutMs))
    failStage("GGUF_STRATA_STAGE_TIMEOUT");
  std::uint32_t value = 0;
  if (!readExact(output, &value, sizeof(value), timeoutMs))
    failStage("GGUF_STRATA_STAGE_READ");
  return value;
}

std::vector<float>
GgufServeBackend::Process::readStageFloats(std::uint32_t count)
{
  if (count > GGUF_STRATA_STAGE_MAX_REPLY_ELEMENTS)
    failStage("GGUF_STRATA_STAGE_COUNT");
  std::vector<float> result(count);
  if (count == 0)
    return result;
  if (!waitFd(output, POLLIN, timeoutMs))
    failStage("GGUF_STRATA_STAGE_TIMEOUT");
  if (!readExact(output, result.data(), result.size() * sizeof(float),
                 timeoutMs)) {
    failStage("GGUF_STRATA_STAGE_READ");
  }
  return result;
}

void
GgufServeBackend::Process::readStageReady()
{
  const auto line = readStageLine();
  const auto fields = splitAsciiFields(line);
  if (fields.size() != 8 || fields[0] != "NDNSF-STRATA-STAGE")
    failStage("GGUF_STRATA_STAGE_READY");
  std::uint32_t values[7] = {};
  for (std::size_t index = 1; index < fields.size(); ++index) {
    if (!parseStageU32(fields[index], values[index - 1]))
      failStage("GGUF_STRATA_STAGE_READY");
  }
  if (values[0] != 1 || values[1] != stageProtocol.layers.begin ||
      values[2] != stageProtocol.layers.end ||
      values[3] != stageProtocol.prefillWidth ||
      values[4] != stageProtocol.verifyWidth ||
      values[5] != stageProtocol.vocabularySize ||
      values[6] != stageProtocol.maxPrefillChunk) {
    failStage("GGUF_STRATA_STAGE_READY");
  }
}

GgufServeBackend::GgufServeBackend(std::string runner, std::string model,
                                   std::uint32_t threads, std::int32_t gpuLayers,
                                   std::uint32_t contextTokens,
                                   std::uint32_t timeoutMs,
                                   bool cpuMoe,
                                   std::uint32_t moeCacheMib,
                                   std::uint32_t moeCacheCpuSharePct,
                                   bool incremental, std::int32_t cudaDevice,
                                   std::optional<GgufServeStageRange> layers,
                                   bool reportResidentDeviceMemory)
  : m_process(std::make_unique<Process>())
{
  m_process->instanceId = nextGgufChildIdentity();
  if (runner.empty() || model.empty() || threads == 0 || gpuLayers < 0 ||
      contextTokens == 0)
    throw std::invalid_argument("GGUF_SERVE_ARGUMENT");
  if (moeCacheMib > GGUF_MOE_CACHE_MIB_LIMIT ||
      (moeCacheMib > 0 && (!cpuMoe || gpuLayers == 0)))
    throw std::invalid_argument("GGUF_SERVE_OFFLOAD_ARGUMENT");
  if (moeCacheCpuSharePct > GGUF_MOE_CACHE_CPU_SHARE_PCT_LIMIT ||
      (moeCacheCpuSharePct > 0 &&
       (moeCacheMib == 0 || !cpuMoe || gpuLayers == 0)))
    throw std::invalid_argument("GGUF_SERVE_MOE_CACHE_CPU_SHARE_ARGUMENT");
  if (incremental && (timeoutMs == 0 || (gpuLayers > 0) != (cudaDevice >= 0)))
    throw std::invalid_argument("GGUF_SERVE_INCREMENTAL_ARGUMENT");
  if (layers && (!incremental || layers->begin >= layers->end))
    throw std::invalid_argument("GGUF_SERVE_STAGE_RANGE");
  if (reportResidentDeviceMemory && (!incremental || cudaDevice < 0))
    throw std::invalid_argument("GGUF_SERVE_RESIDENT_DEVICE_MEMORY_ARGUMENT");
  if (access(runner.c_str(), X_OK) != 0)
    throw std::invalid_argument("GGUF_SERVE_RUNNER_NOT_EXECUTABLE");
  if (access(model.c_str(), R_OK) != 0)
    throw std::invalid_argument("GGUF_SERVE_MODEL_NOT_READABLE");
  // A write to a dead runner must become EPIPE, not terminate the Provider.
  std::signal(SIGPIPE, SIG_IGN);
  std::vector<std::string> arguments = {
    runner, "-m", model, "--serve", "-ngl", std::to_string(gpuLayers),
    "-t", std::to_string(threads), "-c", std::to_string(contextTokens)};
  if (cpuMoe)
    arguments.push_back("--cpu-moe");
  if (moeCacheMib > 0) {
    arguments.push_back("--moe-cache-mib");
    arguments.push_back(std::to_string(moeCacheMib));
  }
  if (moeCacheCpuSharePct > 0) {
    arguments.push_back("--moe-cache-cpu-share-pct");
    arguments.push_back(std::to_string(moeCacheCpuSharePct));
  }
  if (incremental) {
    arguments.push_back("--serve-incremental");
    if (cudaDevice >= 0) {
      arguments.push_back("--cuda-device");
      arguments.push_back(std::to_string(cudaDevice));
    }
  }
  if (layers) {
    arguments.push_back("--stage-layer-begin");
    arguments.push_back(std::to_string(layers->begin));
    arguments.push_back("--stage-layer-end");
    arguments.push_back(std::to_string(layers->end));
  }
  if (reportResidentDeviceMemory)
    arguments.push_back("--report-resident-device-memory");
  m_process->launch(arguments, {});
  m_process->contextTokens = contextTokens;
  m_process->timeoutMs = timeoutMs;
  m_process->incremental = incremental;
  m_process->receivesResidual = layers && layers->begin != 0;
  m_process->reportResidentDeviceMemory = reportResidentDeviceMemory;
  if (incremental) {
    char ready[4] = {};
    if (!readExact(m_process->output, ready, sizeof(ready), timeoutMs) ||
        std::memcmp(ready, "GGUF", sizeof(ready)) != 0) {
      cancel();
      stop();
      throw std::runtime_error("GGUF_SERVE_STARTUP");
    }
  }
}

GgufServeBackend::GgufServeBackend(std::vector<std::string> argv,
                                   const GgufStrataStageProtocol& protocol,
                                   const std::vector<std::string>& environment)
  : m_process(std::make_unique<Process>())
{
  if (argv.empty() || argv[0].empty() || argv[0].front() != '/')
    throw std::invalid_argument("GGUF_STRATA_STAGE_ARGUMENT");
  for (const auto& argument : argv) {
    if (argument.find('\0') != std::string::npos)
      throw std::invalid_argument("GGUF_STRATA_STAGE_ARGUMENT");
  }
  for (const auto& field : environment) {
    const auto separator = field.find('=');
    if (separator == 0 || separator == field.npos ||
        field.find('\0') != field.npos) {
      throw std::invalid_argument("GGUF_STRATA_STAGE_ENVIRONMENT");
    }
  }
  if (!validStrataStageProtocol(protocol))
    throw std::invalid_argument("GGUF_STRATA_STAGE_ARGUMENT");
  if (access(argv[0].c_str(), X_OK) != 0)
    throw std::invalid_argument("GGUF_STRATA_STAGE_EXECUTABLE");

  m_process->instanceId = nextGgufChildIdentity();
  m_process->stage = true;
  m_process->stageProtocol = protocol;
  m_process->contextTokens = protocol.contextTokens;
  m_process->timeoutMs = protocol.timeoutMs;
  // Stage writes use the same bounded POSIX pipe path as the serve child; a
  // dead child must become EPIPE instead of terminating the Provider.
  std::signal(SIGPIPE, SIG_IGN);
  try {
    m_process->launch(argv, environment);
    m_process->readStageReady();
  }
  catch (...) {
    cancel();
    stop();
    throw;
  }
}

GgufServeBackend::~GgufServeBackend()
{
  stop();
}

void
GgufServeBackend::stop() noexcept
{
  if (!m_process || m_process->child < 0) return;
  close(m_process->input);
  close(m_process->output);
  int status = 0;
  for (int attempt = 0; attempt < 50; ++attempt) {
    const auto waited = waitpid(m_process->child, &status, WNOHANG);
    if (waited == m_process->child || waited < 0)
      return;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  kill(m_process->child, SIGKILL);
  waitpid(m_process->child, &status, 0);
}

std::vector<float>
GgufServeBackend::logits(const std::vector<std::int64_t>& tokens)
{
  return request(tokens, nullptr);
}

std::vector<float>
GgufServeBackend::advance(const std::vector<std::int64_t>& tokens, bool reset,
                          const std::vector<float>& residual)
{
  return advanceFromResidualWire(tokens, reset,
    {reinterpret_cast<const std::uint8_t*>(residual.data()), residual.size() * sizeof(float)});
}

std::vector<float>
GgufServeBackend::advanceFromResidualWire(const std::vector<std::int64_t>& tokens, bool reset,
                                         ndn::span<const std::uint8_t> residual)
{
  return request(tokens, reset ? "reset " : "append ", residual);
}

void
GgufServeBackend::clear()
{
  if (!m_process->stage) {
    (void)request({}, "clear");
    return;
  }
  std::lock_guard<std::mutex> lock(m_process->mutex);
  if (m_process->cancelled.load())
    throw std::runtime_error("GGUF_SERVE_CANCELLED");
  if (m_process->failed)
    throw std::runtime_error("GGUF_SERVE_POISONED");
  m_process->writeStage("RESET\n");
  const auto count = m_process->readStageU32();
  if (count != 0)
    m_process->failStage("GGUF_STRATA_STAGE_RESET");
  m_process->stagePosition = 0;
}

std::vector<float>
GgufServeBackend::advanceStrataStage(
  const std::vector<std::int64_t>& tokens, bool prefill,
  const std::vector<float>& residual)
{
  return advanceStrataStageFromResidualWire(tokens, prefill,
    {reinterpret_cast<const std::uint8_t*>(residual.data()),
     residual.size() * sizeof(float)});
}

std::vector<float>
GgufServeBackend::advanceStrataStageFromResidualWire(
  const std::vector<std::int64_t>& tokens, bool prefill,
  ndn::span<const std::uint8_t> residual)
{
  std::lock_guard<std::mutex> lock(m_process->mutex);
  if (!m_process->stage)
    throw std::invalid_argument("GGUF_STRATA_STAGE_PROTOCOL");
  if (m_process->cancelled.load())
    throw std::runtime_error("GGUF_SERVE_CANCELLED");
  if (m_process->failed)
    throw std::runtime_error("GGUF_SERVE_POISONED");

  const auto& protocol = m_process->stageProtocol;
  if ((prefill && (tokens.empty() || tokens.size() > protocol.maxPrefillChunk)) ||
      (!prefill && tokens.size() != 1)) {
    throw std::invalid_argument("GGUF_STRATA_STAGE_COUNT");
  }
  for (const auto token : tokens) {
    if (token < 0 ||
        static_cast<std::uint64_t>(token) >= protocol.vocabularySize) {
      throw std::invalid_argument("GGUF_STRATA_STAGE_VOCABULARY");
    }
  }
  const std::uint64_t count = prefill ? tokens.size() : 1;
  if (m_process->stagePosition + count > protocol.contextTokens)
    throw std::invalid_argument("GGUF_STRATA_STAGE_CONTEXT");

  const std::uint64_t width =
    prefill ? protocol.prefillWidth : protocol.verifyWidth;
  const std::uint64_t expected =
    protocol.layers.end == protocol.totalLayers
      ? (prefill ? 0 : protocol.vocabularySize)
      : count * width;
  if (expected > GGUF_STRATA_STAGE_MAX_REPLY_ELEMENTS)
    throw std::invalid_argument("GGUF_STRATA_STAGE_COUNT");

  const std::uint64_t residualBytes = count * width * sizeof(float);
  if (protocol.layers.begin == 0) {
    if (!residual.empty())
      throw std::invalid_argument("GGUF_STRATA_STAGE_RESIDUAL");
  }
  else if (residual.size() != residualBytes) {
    throw std::invalid_argument("GGUF_STRATA_STAGE_RESIDUAL");
  }

  std::string line = prefill ? "PREFILL " : "STEP ";
  line += std::to_string(count);
  if (prefill) {
    for (const auto token : tokens) {
      line += ' ';
      line += std::to_string(token);
    }
  }
  else {
    line += ' ';
    line += std::to_string(tokens.front());
  }
  line += '\n';
  if (line.size() > GGUF_STRATA_STAGE_MAX_LINE_BYTES)
    throw std::invalid_argument("GGUF_STRATA_STAGE_COUNT");

  m_process->writeStage(line);
  if (!residual.empty()) {
    m_process->writeStage(
      {reinterpret_cast<const char*>(residual.data()), residual.size()});
  }
  const auto replyCount = m_process->readStageU32();
  if (replyCount != expected)
    m_process->failStage("GGUF_STRATA_STAGE_REPLY");
  auto result = m_process->readStageFloats(replyCount);
  m_process->stagePosition += count;
  return result;
}

std::vector<float>
GgufServeBackend::request(const std::vector<std::int64_t>& tokens, const char* command,
                          ndn::span<const std::uint8_t> residual)
{
  std::lock_guard<std::mutex> lock(m_process->mutex);
  if (m_process->stage)
    throw std::invalid_argument("GGUF_STRATA_STAGE_PROTOCOL");
  if (m_process->cancelled.load())
    throw std::runtime_error("GGUF_SERVE_CANCELLED");
  if (m_process->failed)
    throw std::runtime_error("GGUF_SERVE_POISONED");
  if (m_process->incremental != (command != nullptr))
    throw std::invalid_argument("GGUF_SERVE_PROTOCOL");
  const auto clear = command != nullptr && std::strcmp(command, "clear") == 0;
  if ((!clear && m_process->receivesResidual) != !residual.empty() ||
      residual.size() % sizeof(float) != 0 ||
      residual.size() / sizeof(float) > (1u << 24))
    throw std::invalid_argument("GGUF_SERVE_RESIDUAL_COUNT");
  if (tokens.empty() && !clear)
    throw std::runtime_error("GGUF_SERVE_TOKENS_EMPTY");
  if (tokens.size() > m_process->contextTokens)
    throw std::runtime_error("GGUF_SERVE_CONTEXT");
  std::string line = command == nullptr ? "" : command;
  bool first = true;
  for (const auto token : tokens) {
    if (!first) line += ',';
    line += std::to_string(token);
    first = false;
  }
  line += '\n';
  const auto poison = [&] (const char* code) -> void {
    m_process->failed = true;
    throw std::runtime_error(code);
  };
  if (!waitFd(m_process->input, POLLOUT, m_process->timeoutMs))
    poison("GGUF_SERVE_TIMEOUT");
  if (!writeAll(m_process->input, line.data(), line.size(), m_process->timeoutMs) ||
      !writeAll(m_process->input, reinterpret_cast<const char*>(residual.data()),
                residual.size(), m_process->timeoutMs))
    poison("GGUF_SERVE_WRITE");
  if (!waitFd(m_process->output, POLLIN, m_process->timeoutMs))
    poison("GGUF_SERVE_TIMEOUT");
  std::uint32_t count = 0;
  if (!readExact(m_process->output, &count, sizeof(count), m_process->timeoutMs) ||
      (count == 0) != clear || count > (1u << 24))
    poison("GGUF_SERVE_COUNT");
  if (clear) {
    if (m_process->reportResidentDeviceMemory) {
      std::uint64_t memoryMb = 0;
      if (!readExact(m_process->output, &memoryMb, sizeof(memoryMb), m_process->timeoutMs))
        poison("GGUF_SERVE_RESIDENT_DEVICE_MEMORY_READ");
      m_process->residentDeviceMemoryMb.store(memoryMb);
    }
    return {};
  }
  std::vector<float> result(count);
  if (!waitFd(m_process->output, POLLIN, m_process->timeoutMs))
    poison("GGUF_SERVE_TIMEOUT");
  if (!readExact(m_process->output, result.data(), result.size() * sizeof(float),
                 m_process->timeoutMs))
    poison("GGUF_SERVE_READ");
  return result;
}

void
GgufServeBackend::cancel()
{
  if (!m_process || m_process->cancelled.exchange(true)) return;
  if (m_process->child > 0) kill(m_process->child, SIGKILL);
}

std::uint64_t
GgufServeBackend::instanceIdentity() const noexcept
{
  return m_process ? m_process->instanceId : 0;
}

bool
GgufServeBackend::isRunning() const noexcept
{
  if (!m_process || m_process->child <= 0 || m_process->cancelled.load())
    return false;
  pollfd pipe{m_process->output, 0, 0};
  return poll(&pipe, 1, 0) == 0;
}

bool
GgufServeBackend::isStrataStage() const noexcept
{
  return m_process && m_process->stage;
}

bool
GgufServeBackend::isLeadingStage() const noexcept
{
  return isStrataStage() && m_process->stageProtocol.layers.begin == 0;
}

bool
GgufServeBackend::isFinalStage() const noexcept
{
  return isStrataStage() &&
    m_process->stageProtocol.layers.end == m_process->stageProtocol.totalLayers;
}

std::uint64_t
GgufServeBackend::residentDeviceMemoryMb() const noexcept
{
  return isRunning() ? m_process->residentDeviceMemoryMb.load() : 0;
}

GgufResidentLease::GgufResidentLease(std::shared_ptr<GgufResidentSlot> slot,
                                     std::uint64_t generation)
  : m_slot(std::move(slot))
  , m_generation(generation)
{
}

GgufResidentLease::~GgufResidentLease()
{
  if (!m_released)
    poison();
}

GgufServeBackend&
GgufResidentLease::backend()
{
  if (m_released)
    throw std::logic_error("DI_GGUF_RESIDENT_LEASE_RELEASED");
  return m_slot->leasedBackend(m_generation);
}

const GgufServeBackend&
GgufResidentLease::backend() const
{
  if (m_released)
    throw std::logic_error("DI_GGUF_RESIDENT_LEASE_RELEASED");
  return m_slot->leasedBackend(m_generation);
}

GgufStrataSession&
GgufResidentLease::strataBackend()
{
  if (m_released)
    throw std::logic_error("DI_GGUF_RESIDENT_LEASE_RELEASED");
  return m_slot->leasedStrata(m_generation);
}

void
GgufResidentLease::releaseHealthy()
{
  if (m_released) return;
  try {
    m_slot->clearLeasedChild(m_generation);
  }
  catch (...) {
    poison();
    throw;
  }
  m_released = true;
  m_slot->releaseHealthy(m_generation);
}

void
GgufResidentLease::poison() noexcept
{
  if (m_released) return;
  m_released = true;
  m_slot->poison(m_generation);
}

GgufResidentSlot::~GgufResidentSlot()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  discardChild();
}

std::unique_ptr<GgufResidentLease>
GgufResidentSlot::acquire(const GgufResidentIdentity& identity,
                          const BackendFactory& create)
{
  if (!create)
    throw std::invalid_argument("DI_GGUF_RESIDENT_FACTORY");
  return acquireChild(identity, ChildKind::SERVE, [&create] {
    return Child{std::in_place_index<static_cast<std::size_t>(ChildKind::SERVE)>,
                 create()};
  });
}

std::unique_ptr<GgufResidentLease>
GgufResidentSlot::acquireStrata(const GgufResidentIdentity& identity,
                                const StrataFactory& create)
{
  if (!create)
    throw std::invalid_argument("DI_GGUF_RESIDENT_FACTORY");
  return acquireChild(identity, ChildKind::STRATA, [&create] {
    return Child{std::in_place_index<static_cast<std::size_t>(ChildKind::STRATA)>,
                 create()};
  });
}

std::unique_ptr<GgufResidentLease>
GgufResidentSlot::acquireChild(const GgufResidentIdentity& identity,
                               ChildKind kind, const ChildFactory& create)
{
  std::unique_lock<std::mutex> lock(m_mutex);
  if (m_busy)
    throw std::runtime_error("DI_GGUF_RESIDENT_BUSY");
  if (!std::holds_alternative<std::monostate>(m_child) &&
      (m_child.index() != static_cast<std::size_t>(kind) ||
       !(m_identity == identity) || !childUsable())) {
    // Close an incompatible or unusable idle child before constructing its
    // replacement.
    discardChild();
  }
  const bool reuse = !std::holds_alternative<std::monostate>(m_child);
  if (!reuse)
    m_identity = identity;
  auto lease = std::unique_ptr<GgufResidentLease>(
    new GgufResidentLease(shared_from_this(), m_generation + 1));
  m_busy = true;
  const auto generation = ++m_generation;
  lock.unlock();
  if (reuse)
    return lease;

  auto child = create();
  const auto present = [](const Child& value) {
    if (const auto* serve = std::get_if<std::unique_ptr<GgufServeBackend>>(&value))
      return static_cast<bool>(*serve);
    if (const auto* strata = std::get_if<std::unique_ptr<GgufStrataSession>>(&value))
      return static_cast<bool>(*strata);
    return false;
  };
  if (child.index() != static_cast<std::size_t>(kind) || !present(child))
    throw std::runtime_error("DI_GGUF_RESIDENT_FACTORY");
  {
    std::lock_guard<std::mutex> install(m_mutex);
    if (m_generation != generation) {
      child = Child{};
      throw std::runtime_error("DI_GGUF_RESIDENT_STALE");
    }
    m_child = std::move(child);
  }
  return lease;
}

void
GgufResidentSlot::discardChild() noexcept
{
  m_child = Child{};
  m_identity = {};
}

bool
GgufResidentSlot::childUsable() const noexcept
{
  if (const auto* serve = std::get_if<std::unique_ptr<GgufServeBackend>>(&m_child))
    return *serve && (*serve)->isRunning();
  if (const auto* strata = std::get_if<std::unique_ptr<GgufStrataSession>>(&m_child))
    return *strata && (*strata)->isAlive();
  return false;
}

void
GgufResidentSlot::clearLeasedChild(std::uint64_t generation)
{
  GgufServeBackend* serve = nullptr;
  GgufStrataSession* strata = nullptr;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_generation != generation || !m_busy)
      throw std::runtime_error("DI_GGUF_RESIDENT_LEASE");
    if (auto* child = std::get_if<std::unique_ptr<GgufServeBackend>>(&m_child)) {
      if (!*child)
        throw std::runtime_error("DI_GGUF_RESIDENT_LEASE");
      serve = child->get();
    }
    else if (auto* child = std::get_if<std::unique_ptr<GgufStrataSession>>(&m_child)) {
      if (!*child)
        throw std::runtime_error("DI_GGUF_RESIDENT_LEASE");
      strata = child->get();
    }
    else {
      throw std::runtime_error("DI_GGUF_RESIDENT_LEASE");
    }
  }
  if (serve != nullptr)
    serve->clear();
  else
    strata->stopAndDrain();
}

std::optional<GgufResidentSlot::DeviceMemoryObservation>
GgufResidentSlot::observeIdleDeviceMemory() const
{
  std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
  if (!lock.owns_lock() || m_busy)
    return std::nullopt;
  if (m_identity.warmDeviceMemoryMb != 0 &&
      std::holds_alternative<std::unique_ptr<GgufStrataSession>>(m_child) && childUsable()) {
    const auto& strata = std::get<std::unique_ptr<GgufStrataSession>>(m_child);
    return DeviceMemoryObservation{m_identity, m_generation, 0, m_identity.warmDeviceMemoryMb,
                                   strata->privateHostBytes()};
  }
  const auto* serve = std::get_if<std::unique_ptr<GgufServeBackend>>(&m_child);
  if (serve == nullptr || !*serve)
    return std::nullopt;
  const auto memoryMb = (*serve)->residentDeviceMemoryMb();
  if (memoryMb == 0)
    return std::nullopt;
  return DeviceMemoryObservation{m_identity, (*serve)->instanceIdentity(), memoryMb};
}

void
GgufResidentSlot::releaseHealthy(std::uint64_t generation) noexcept
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_generation == generation && m_busy)
    m_busy = false;
}

void
GgufResidentSlot::poison(std::uint64_t generation) noexcept
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_generation != generation)
    return;
  discardChild();
  m_busy = false;
  ++m_generation;
}

GgufServeBackend&
GgufResidentSlot::leasedBackend(std::uint64_t generation)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_generation != generation || !m_busy)
    throw std::runtime_error("DI_GGUF_RESIDENT_LEASE");
  auto* serve = std::get_if<std::unique_ptr<GgufServeBackend>>(&m_child);
  if (serve == nullptr || !*serve)
    throw std::runtime_error("DI_GGUF_RESIDENT_ALTERNATIVE");
  return **serve;
}

GgufStrataSession&
GgufResidentSlot::leasedStrata(std::uint64_t generation)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_generation != generation || !m_busy)
    throw std::runtime_error("DI_GGUF_RESIDENT_LEASE");
  auto* strata = std::get_if<std::unique_ptr<GgufStrataSession>>(&m_child);
  if (strata == nullptr || !*strata)
    throw std::runtime_error("DI_GGUF_RESIDENT_ALTERNATIVE");
  return **strata;
}

GgufLogitsRunner::GgufLogitsRunner(std::shared_ptr<GgufLogitsBackend> backend,
                                   std::string tokenInputName,
                                   std::string logitsOutputName)
  : m_backend(std::move(backend))
  , m_tokenInputName(std::move(tokenInputName))
  , m_logitsOutputName(std::move(logitsOutputName))
{
  if (!m_backend)
    throw std::invalid_argument("GGUF_RUNNER_BACKEND_MISSING");
  if (m_tokenInputName.empty() || m_logitsOutputName.empty())
    throw std::invalid_argument("GGUF_RUNNER_TENSOR_NAME");
}

std::map<std::string, TensorBundle>
GgufLogitsRunner::run(const RoleExecutionContext& context)
{
  std::vector<NamedTensor> decoded;
  std::vector<NamedTensorView> views;
  const auto* input = findInput(context, m_tokenInputName, decoded, views);
  if (input == nullptr)
    throw std::runtime_error("GGUF_RUNNER_TOKEN_INPUT_MISSING");
  const auto tokens = tokenIds(*input);
  if (tokens.empty())
    throw std::runtime_error("GGUF_RUNNER_TOKEN_INPUT_EMPTY");
  const auto logits = m_backend->logits(tokens);
  if (logits.empty())
    throw std::runtime_error("GGUF_RUNNER_LOGITS_EMPTY");
  NamedTensor output;
  output.name = m_logitsOutputName;
  output.elementType = TensorElementType::Float32;
  output.shape = {static_cast<std::int64_t>(logits.size())};
  output.payload.resize(logits.size() * sizeof(float));
  std::memcpy(output.payload.data(), logits.data(), output.payload.size());
  TensorBundle bundle;
  bundle.name = m_logitsOutputName;
  bundle.payload = encodeTensorBundle({std::move(output)});
  bundle.expectedBytes = bundle.payload.size();
  return {{m_logitsOutputName, std::move(bundle)}};
}

void
registerGgufProcessBackend(RegistryNativeModelRunnerFactory& factory)
{
  factory.registerBackend("gguf-llama-process",
    [](const NativeModelRunnerSpec& spec) -> std::shared_ptr<NativeModelRunner> {
      const auto runner = spec.metadata.find("gguf_runner");
      const auto model = spec.metadata.find("gguf_model");
      if (runner == spec.metadata.end() || model == spec.metadata.end())
        throw std::runtime_error("GGUF_PROCESS_METADATA_MISSING");
      auto threads = std::uint32_t{8};
      auto gpuLayers = std::int32_t{0};
      auto contextTokens = std::uint32_t{2048};
      auto timeoutMs = std::uint32_t{0};
      if (const auto entry = spec.metadata.find("gguf_timeout_ms");
          entry != spec.metadata.end())
        timeoutMs = static_cast<std::uint32_t>(std::stoul(entry->second));
      if (const auto entry = spec.metadata.find("gguf_context");
          entry != spec.metadata.end())
        contextTokens = static_cast<std::uint32_t>(std::stoul(entry->second));
      if (const auto entry = spec.metadata.find("gguf_threads");
          entry != spec.metadata.end())
        threads = static_cast<std::uint32_t>(std::stoul(entry->second));
      if (const auto entry = spec.metadata.find("gguf_gpu_layers");
          entry != spec.metadata.end())
        gpuLayers = static_cast<std::int32_t>(std::stol(entry->second));
      auto tokenInput = std::string{"input_ids"};
      auto logitsOutput = std::string{"logits"};
      if (const auto entry = spec.metadata.find("token_input");
          entry != spec.metadata.end())
        tokenInput = entry->second;
      if (const auto entry = spec.metadata.find("logits_output");
          entry != spec.metadata.end())
        logitsOutput = entry->second;
      auto backend = std::make_shared<GgufProcessBackend>(
        runner->second, model->second, threads, gpuLayers);
      return std::make_shared<GgufLogitsRunner>(std::move(backend),
                                                tokenInput, logitsOutput);
    });
}

void
registerGgufServeBackend(RegistryNativeModelRunnerFactory& factory)
{
  factory.registerBackend("gguf-llama-serve",
    [](const NativeModelRunnerSpec& spec) -> std::shared_ptr<NativeModelRunner> {
      const auto runner = spec.metadata.find("gguf_runner");
      const auto model = spec.metadata.find("gguf_model");
      if (runner == spec.metadata.end() || model == spec.metadata.end())
        throw std::runtime_error("GGUF_SERVE_METADATA_MISSING");
      auto threads = std::uint32_t{8};
      auto gpuLayers = std::int32_t{0};
      auto contextTokens = std::uint32_t{2048};
      auto timeoutMs = std::uint32_t{0};
      auto cpuMoe = false;
      auto moeCacheMib = std::uint32_t{0};
      auto moeCacheCpuSharePct = std::uint32_t{0};
      if (const auto entry = spec.metadata.find("gguf_timeout_ms");
          entry != spec.metadata.end())
        timeoutMs = static_cast<std::uint32_t>(std::stoul(entry->second));
      if (const auto entry = spec.metadata.find("gguf_context");
          entry != spec.metadata.end())
        contextTokens = static_cast<std::uint32_t>(std::stoul(entry->second));
      if (const auto entry = spec.metadata.find("gguf_threads");
          entry != spec.metadata.end())
        threads = static_cast<std::uint32_t>(std::stoul(entry->second));
      if (const auto entry = spec.metadata.find("gguf_gpu_layers");
          entry != spec.metadata.end())
        gpuLayers = static_cast<std::int32_t>(std::stol(entry->second));
      if (const auto entry = spec.metadata.find("gguf_cpu_moe");
          entry != spec.metadata.end())
        cpuMoe = parseMoeFlag(entry->second);
      if (const auto entry = spec.metadata.find("gguf_moe_cache_mib");
          entry != spec.metadata.end())
        moeCacheMib = parseMoeCacheMib(entry->second);
      if (const auto entry = spec.metadata.find("gguf_moe_cache_cpu_share_pct");
          entry != spec.metadata.end())
        moeCacheCpuSharePct = parseMoeCacheCpuSharePct(entry->second);
      if (moeCacheMib > 0 && (!cpuMoe || gpuLayers <= 0))
        throw std::runtime_error("GGUF_SERVE_MOE_CACHE_UNSUPPORTED");
      if (moeCacheCpuSharePct > 0 &&
          (moeCacheMib == 0 || !cpuMoe || gpuLayers <= 0))
        throw std::runtime_error("GGUF_SERVE_MOE_CACHE_CPU_SHARE_UNSUPPORTED");
      auto tokenInput = std::string{"input_ids"};
      auto logitsOutput = std::string{"logits"};
      if (const auto entry = spec.metadata.find("token_input");
          entry != spec.metadata.end())
        tokenInput = entry->second;
      if (const auto entry = spec.metadata.find("logits_output");
          entry != spec.metadata.end())
        logitsOutput = entry->second;
      auto backend = std::make_shared<GgufServeBackend>(
        runner->second, model->second, threads, gpuLayers, contextTokens, timeoutMs,
        cpuMoe, moeCacheMib, moeCacheCpuSharePct);
      return std::make_shared<GgufLogitsRunner>(std::move(backend),
                                                tokenInput, logitsOutput);
    });
}

} // namespace ndnsf::di::deepseek
