#include "placement-advice.hpp"
#include "NativeV3Placement.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <map>
#include <random>
#include <set>
#include <sstream>

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace ndnsf::di {
namespace {

void
require(bool ok)
{
  if (!ok)
    throw std::invalid_argument("invalid anonymous placement advice");
}

unsigned
bucket(double value)
{
  require(std::isfinite(value) && value >= 0);
  return value == 0 ? 0 : std::clamp(static_cast<int>(std::ceil(std::log2(value))) + 1, 1, 48);
}

bool
containsId(const NativeJson& table, const std::string& id)
{
  const auto& choices = table.at("choices");
  return std::any_of(choices.begin(), choices.end(),
                     [&](const auto& row) { return row.at("id") == id; });
}

void
validateRows(const NativeJson& rows, unsigned width)
{
  require(rows.is_array() && !rows.empty() && rows.size() <= 32);
  for (const auto& row : rows) {
    require(row.is_array() && row.size() == width);
    for (const auto& item : row)
      require(item.is_number_unsigned() && item.get<std::uint64_t>() <= 48);
  }
}

} // namespace

NativePlacementAdvisorMode
parsePlacementAdvisor(const std::string& mode)
{
  if (mode == "online") return NativePlacementAdvisorMode::Online;
  if (mode == "shadow") return NativePlacementAdvisorMode::Shadow;
  if (mode == "off") return NativePlacementAdvisorMode::Off;
  throw std::invalid_argument("unsupported placement advisor");
}

void
validateAdviceTable(const NativeJson& table)
{
  require(table.is_object() && table.size() == 3 && table.dump().size() <= 16384);
  for (auto key : {"input", "output"})
    require(table.at(key).is_number_unsigned() && table.at(key) <= 48);
  const auto& choices = table.at("choices");
  require(choices.is_array() && choices.size() >= 2 && choices.size() <= 8);
  std::set<std::string> seen;
  for (const auto& row : choices) {
    require(row.is_object() && row.size() == 4);
    const auto id = row.at("id").get<std::string>();
    require(id.size() == 9 && id[0] == 'c' && id.find_first_not_of("0123456789abcdef", 1)
            == std::string::npos && seen.insert(id).second);
    validateRows(row.at("roles"), 4);
    validateRows(row.at("links"), 5);
    validateRows(row.at("timing"), 3);
    require(row.at("timing").size() == 1);
  }
}

NativeAdviceTable
makeAdviceTable(const std::vector<const NativeRolePlacementProposalV3*>& choices,
                std::uint64_t inputTokens, std::uint64_t outputTokens)
{
  require(choices.size() >= 2 && choices.size() <= 8);
  std::random_device generator;
  std::vector<unsigned> nodes;
  for (unsigned i = 0; i < 32; ++i)
    nodes.push_back(i);
  std::shuffle(nodes.begin(), nodes.end(), generator);
  std::map<std::string, unsigned> peers;
  const auto node = [&](const std::string& provider) {
    if (!peers.count(provider))
      peers.emplace(provider, nodes.at(peers.size()));
    return peers.at(provider);
  };
  NativeAdviceTable result;
  for (std::size_t i = 0; i < choices.size(); ++i)
    result.indices.push_back(i);
  std::shuffle(result.indices.begin(), result.indices.end(), generator);
  auto rows = NativeJson::array();
  for (const auto index : result.indices) {
    const auto& proposal = *choices.at(index);
    const auto& decision = proposal.placementDecisionV4.value();
    const auto adviceScoreMode = decision.at("score_mode").get<std::string>();
    require(decision.at("status") == "SCORED" &&
            (adviceScoreMode == "request-cost" ||
             adviceScoreMode == "request-cost-v2" ||
             adviceScoreMode == "preparation-and-network"));
    const auto& assignments = decision.at("selected_assignments");
    require(assignments.size() == proposal.roles.size());
    auto roles = NativeJson::array();
    std::map<std::string, unsigned> degrees;
    for (const auto& role : proposal.roles)
      ++degrees[role.role];
    for (const auto& role : proposal.roles) {
      require(role.deviceSet.empty() && role.layerEnd > role.layerBegin);
      const auto key = degrees.at(role.role) == 1 ? role.role :
        role.role + "#" + std::to_string(role.rank);
      const auto& peer = proposal.providerByRole.at(key);
      roles.push_back(NativeJson::array({node(peer), role.layerBegin, role.layerEnd - role.layerBegin,
                                         degrees.at(role.role)}));
    }
    auto links = NativeJson::array();
    for (const auto& link : decision.at("edge_costs")) {
      links.push_back(NativeJson::array({
        node(link.at("src_peer")), node(link.at("dst_peer")),
        bucket(link.at("estimated_bytes")), bucket(link.at("round_trip_ms").get<double>() * 1000),
        bucket(link.at("estimated_transfer_rate_mbps"))}));
    }
    std::ostringstream id;
    id << 'c' << std::hex << std::setfill('0') << std::setw(8) << generator();
    rows.push_back({{"id", id.str()}, {"roles", roles}, {"links", links},
      {"timing", NativeJson::array({NativeJson::array({bucket(decision.at("prepare_ms")),
        bucket(decision.at("prefill_ms")), bucket(decision.at("decode_ms"))})})}});
  }
  result.values = {{"input", bucket(inputTokens)}, {"output", bucket(outputTokens)},
                   {"choices", std::move(rows)}};
  validateAdviceTable(result.values);
  return result;
}

NativePlacementAdviceResult
parseAdviceResponse(const NativeJson& table, const std::string& stream,
                    NativeJson* rejection)
{
  // Only local classifications and numeric usage may leave a rejected stream.
  const auto stage = [&](const char* label) {
    if (rejection) (*rejection)["stage"] = label;
  };
  stage("STREAM");
  validateAdviceTable(table);
  require(stream.size() <= 65536);
  std::istringstream input(stream);
  std::string event, data, line;
  NativePlacementAdviceResult result;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.compare(0, 6, "event:") == 0) {
      event = line.substr(6);
      if (!event.empty() && event.front() == ' ')
        event.erase(0, 1);
    }
    else if (line.compare(0, 5, "data:") == 0) {
      if (!data.empty()) data.push_back('\n');
      data += line.substr(line.size() > 5 && line[5] == ' ' ? 6 : 5);
    }
    else if (line.empty()) {
      if (data == "[DONE]") {
        require(result.choice.has_value());
        data.clear();
        event.clear();
        continue;
      }
      if (data.empty()) {
        event.clear();
        continue;
      }
      const auto frame = nativeParseJson(data, 32);
      const auto type = frame.at("type").get<std::string>();
      stage("EVENT");
      if (type == "response.incomplete")
        stage("INCOMPLETE");
      if (type == "response.completed" || type == "response.incomplete") {
        const auto& response = frame.at("response");
        if (response.contains("usage") && response.at("usage").is_object()) {
          const auto& usage = response.at("usage");
          for (auto key : {"input_tokens", "output_tokens"}) {
            if (usage.contains(key) && usage.at(key).is_number_unsigned())
              result.usage[key] = usage.at(key);
          }
          if (usage.contains("input_tokens_details")) {
            const auto& details = usage.at("input_tokens_details");
            if (details.contains("cached_tokens") && details.at("cached_tokens").is_number_unsigned())
              result.usage["cached_tokens"] = details.at("cached_tokens");
          }
        }
        if (rejection) (*rejection)["usage"] = result.usage;
      }
      require((event.empty() || event == type) && !result.choice &&
              type.compare(0, 9, "response.") == 0 && type != "response.failed" &&
              type != "response.incomplete" && type != "response.error" &&
              type.find("refusal") == std::string::npos);
      data.clear();
      event.clear();
      if (type != "response.completed") continue;
      const auto& response = frame.at("response");
      stage("MODEL");
      require(response.at("model") == "deepseek-v4.1-flash");
      stage("COMPLETION");
      require(response.at("status") == "completed" &&
              (!response.contains("error") || response.at("error").is_null()) &&
              response.at("output").is_array());
      stage("MESSAGE");
      for (const auto& item : response.at("output")) {
        if (item.at("type") == "reasoning") continue;
        require(!result.choice && item.at("type") == "message" &&
                item.at("role") == "assistant" && item.at("status") == "completed");
        const auto& content = item.at("content");
        require(content.is_array() && content.size() == 1 && content.at(0).at("type") == "output_text");
        stage("ANSWER");
        const auto answer = nativeParseJson(content.at(0).at("text").get<std::string>(), 2);
        require(answer.is_object() && answer.size() == 1 && answer.at("choice").is_string());
        const auto id = answer.at("choice").get<std::string>();
        stage("CHOICE");
        require(containsId(table, id));
        result.choice = id;
      }
      require(result.choice.has_value());
      result.status = "ACCEPTED";
      result.http = 200;
      stage("TRAILER");
    }
    else {
      require(line.front() == ':');
    }
  }
  require(data.empty() && event.empty() && result.choice.has_value());
  return result;
}

std::string
adviceDirectory(const std::string& configDigest)
{
  require(configDigest.size() == 64 &&
          configDigest.find_first_not_of("0123456789abcdef") == std::string::npos);
  return "/tmp/ndnsf-advice-" + configDigest;
}

namespace {

NativePlacementAdviceResult
exchange(const NativeJson& table, const ExtensionControl& control)
{
  using Clock = std::chrono::steady_clock;
  using namespace std::chrono;
  const char* config = std::getenv("NDNSF_DEPLOYMENT_CONFIG_SHA256");
  const char* boot = std::getenv("NDNSF_DEPLOYMENT_BOOT_ID");
  if (!config || !boot || getuid() != 0) return {};
  const auto dir = adviceDirectory(config);
  struct stat info{};
  if (lstat(dir.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid == 0 ||
      (info.st_mode & 0777) != 0700)
    return {};
  const auto path = dir + "/socket";
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  require(path.size() < sizeof(address.sun_path));
  std::copy(path.begin(), path.end(), address.sun_path);
  struct Connection
  {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    ~Connection() { if (fd >= 0) close(fd); }
  } connection;
  const auto fd = connection.fd;
  if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
    return {};
  ucred peer{};
  socklen_t size = sizeof(peer);
  require(getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.pid > 1 &&
          peer.uid == info.st_uid);
  const auto exe = std::filesystem::read_symlink("/proc/self/exe");
  const auto helper = exe.parent_path() / "di-placement-advice-client";
  require(exe.filename() == "DI_NativeRequester" &&
          std::filesystem::read_symlink("/proc/" + std::to_string(peer.pid) + "/exe") == helper &&
          stat(helper.c_str(), &info) == 0 && info.st_uid == 0 && (info.st_mode & 0022) == 0);

  const auto transfer = [&](void* buffer, size_t bytes, bool writing) {
    auto* pos = static_cast<char*>(buffer);
    while (bytes != 0) {
      control.requireActive();
      // Truncating the final fraction of a millisecond would classify an
      // expired receive as malformed IPC. Recheck the deadline after poll.
      const auto left = ceil<milliseconds>(control.deadline - Clock::now()).count();
      require(left > 0);
      pollfd watch{fd, static_cast<short>(writing ? POLLOUT : POLLIN), 0};
      const auto ready = poll(&watch, 1, static_cast<int>(std::min<long>(left, 10)));
      if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
      control.requireActive();
      require(ready == 1);
      const auto n = writing ? send(fd, pos, bytes, MSG_NOSIGNAL) : recv(fd, pos, bytes, 0);
      if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
      require(n > 0);
      pos += n;
      bytes -= n;
    }
  };
  const auto sendFrame = [&](std::string wire) {
    require(!wire.empty() && wire.size() <= 16384);
    auto length = htonl(static_cast<uint32_t>(wire.size()));
    transfer(&length, sizeof(length), true);
    transfer(wire.data(), wire.size(), true);
  };
  const auto receive = [&] {
    std::uint32_t length = 0;
    transfer(&length, sizeof(length), false);
    require(ntohl(length) > 0 && ntohl(length) <= 65536);
    std::string wire(ntohl(length), '\0');
    transfer(wire.data(), wire.size(), false);
    return wire;
  };
  sendFrame(boot);
  require(receive() == "READY");
  sendFrame(nativeCanonicalJson(table));
  const auto response = nativeParseJson(receive(), 5);
  NativePlacementAdviceResult result;
  result.http = response.at("http").get<unsigned>();
  const auto status = response.at("status").get<std::string>();
  static const std::set<std::string> ALLOWED{"ACCEPTED", "REPLAY", "UNAVAILABLE", "INVALID", "HTTP",
                                             "TIMEOUT", "BUDGET", "TRANSPORT"};
  require(ALLOWED.count(status));
  result.status = status;
  if (status == "ACCEPTED" || status == "REPLAY") {
    require(result.http == (status == "REPLAY" ? 0U : 200U));
    result.choice = response.at("choice").get<std::string>();
    const auto& usage = response.at("usage");
    for (auto key : {"input_tokens", "output_tokens", "cached_tokens"}) {
      if (usage.contains(key) && usage.at(key).is_number_unsigned())
        result.usage[key] = usage.at(key);
    }
  }
  return result;
}

} // namespace

NativePlacementAdviceResult
requestPlacementAdvice(const NativeJson& table, NativePlacementAdviceState& state,
                       const ExtensionControl& control)
{
  using namespace std::chrono;
  if (control.cancelled && control.cancelled())
    control.requireActive();
  if (state.attempted) return {};
  validateAdviceTable(table);
  state.attempted = true;
  NativePlacementAdviceResult result;
  if (steady_clock::now() >= control.deadline) {
    result.status = "TIMEOUT";
    return result;
  }
  try {
    result = state.transport ? state.transport(table, control) : exchange(table, control);
    if (result.choice && ((result.status != "ACCEPTED" && result.status != "REPLAY") ||
                          !containsId(table, *result.choice)))
      throw std::invalid_argument("foreign placement option");
  }
  catch (const std::exception&) {
    result = {};
    result.status = "INVALID";
  }
  if (control.cancelled && control.cancelled())
    control.requireActive();
  if (steady_clock::now() >= control.deadline) {
    result = {};
    result.status = "TIMEOUT";
  }
  return result;
}

} // namespace ndnsf::di
