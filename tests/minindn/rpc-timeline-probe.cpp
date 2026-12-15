// Optional forwarding probe for the local ndn-cxx 0.9 / SVS worker candidate ABI.
// Names and clocks only: it never records content, keys or signature bytes.
#include "../../ndn-service-framework/detail/TargetedRequestRouting.hpp"

#include <ndn-cxx/face.hpp>
#include <ndn-cxx/security/validator.hpp>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace {

uint64_t
nowUs()
{
  timespec value{};
  clock_gettime(CLOCK_MONOTONIC, &value);
  return uint64_t(value.tv_sec) * 1000000 + value.tv_nsec / 1000;
}

int
traceFile()
{
  static const int fd = [] {
    const char* directory = std::getenv("NDNSF_RPC_TRACE_DIR");
    if (directory == nullptr) return -1;
    const auto path = std::string(directory) + "/rpc-" + std::to_string(getpid()) + ".jsonl";
    const int result = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (result < 0) std::abort();
    return result;
  }();
  return fd;
}

template<typename Function>
Function
next(const char* name)
{
  auto symbol = dlsym(RTLD_NEXT, name);
  if (symbol == nullptr) std::abort();
  return reinterpret_cast<Function>(symbol);
}

unsigned
sampleInterval()
{
  static const unsigned interval = [] {
    const char* value = std::getenv("NDNSF_RPC_TRACE_SAMPLE");
    if (value == nullptr) return 1U;
    char* end = nullptr;
    const auto parsed = std::strtoul(value, &end, 10);
    if (*value == '\0' || *end != '\0' || parsed == 0 || parsed > 65536) std::abort();
    return unsigned(parsed);
  }();
  return interval;
}

std::string
requestId(const ndn::Name& name)
{
  // The measured unary API has a one-component requestId at the end.
  const auto value = [](const ndn::name::Component& component) {
    return std::string_view(reinterpret_cast<const char*>(component.value()),
                            component.value_size());
  };
  for (size_t i = 0; i + 1 < name.size(); ++i) {
    if (name[i].type() != ndn::tlv::GenericNameComponent || value(name[i]) != "NDNSF" ||
        name[i + 1].type() != ndn::tlv::GenericNameComponent) continue;
    const auto type = value(name[i + 1]);
    if (type == "REQUEST" || type == "ACK" || type == "SELECTION" || type == "RESPONSE")
      return '/' + name[-1].toUri();
  }
  return {};
}

bool
sampleAllows(const std::string& id)
{
  if (id.empty()) return true;
  uint64_t hash = 1469598103934665603ULL;
  for (const unsigned char ch : id) {
    hash ^= ch;
    hash *= 1099511628211ULL;
  }
  return hash % sampleInterval() == 0;
}

std::string
quote(const std::string& value)
{
  std::string out = "\"";
  for (unsigned char ch : value) {
    if (ch == '"' || ch == '\\') out += '\\';
    if (ch < 0x20) {
      char encoded[7];
      std::snprintf(encoded, sizeof(encoded), "\\u%04x", ch);
      out += encoded;
    }
    else out += char(ch);
  }
  return out + '"';
}

void
record(const char* event, const char* layer, const ndn::Name& name,
       const std::string& packetName, uint64_t stamp, const void* face = nullptr,
       bool forceRetrievalRecord = false)
{
  const auto id = requestId(name);
  if (!sampleAllows(id)) return;
  const auto uri = name.toUri();
  if (!forceRetrievalRecord && id.empty() && sampleInterval() > 1 &&
      uri.find("/MAPPING/") == std::string::npos &&
      uri.find("/input/") == std::string::npos &&
      !sampleAllows(packetName.empty() ? uri : packetName)) return;
  const auto row = std::string("{\"event\":") + quote(event) + ",\"layer\":" + quote(layer) +
    ",\"name\":" + quote(uri) + ",\"packetName\":" + quote(packetName) +
    ",\"requestId\":" + quote(id) + ",\"steady_us\":" + std::to_string(stamp) +
    ",\"pid\":" + std::to_string(getpid()) + ",\"tid\":" +
    std::to_string(syscall(SYS_gettid)) + ",\"face\":" +
    std::to_string(reinterpret_cast<uintptr_t>(face)) + "}\n";
  if (write(traceFile(), row.data(), row.size()) != ssize_t(row.size())) std::abort();
}

void
visit(const ndn::Block& block, const char* event, const std::string& enclosing,
      uint64_t stamp, const void* face, unsigned depth, unsigned& remaining)
{
  if (depth > 12 || remaining == 0) return;
  --remaining;
  const auto type = block.type();
  if (type == ndn::tlv::Interest || type == ndn::tlv::Data) {
    block.parse();
    const ndn::Name name(block.get(ndn::tlv::Name));
    const auto packetName = enclosing.empty() ? name.toUri() : enclosing;
    record(event, type == ndn::tlv::Interest ? "interest" : "data", name,
           packetName, stamp, face);
    for (const auto& child : block.elements()) {
      if (child.type() == ndn::tlv::ApplicationParameters || child.type() == ndn::tlv::Content)
        visit(child, event, packetName, stamp, face, depth + 1, remaining);
    }
    return;
  }
  // SVS MappingData/Entry/InlinePublication, network payload containers, and LP.
  if (type != 205 && type != 206 && type != 252 && type != 100 && type != 80 &&
      type != ndn::tlv::ApplicationParameters && type != ndn::tlv::Content) return;
  try {
    block.parse();
    for (const auto& child : block.elements()) {
      if (type == 206 && child.type() == ndn::tlv::Name) {
        const ndn::Name name(child);
        record(event, "mapping", name, enclosing, stamp, face);
      }
      else visit(child, event, enclosing, stamp, face, depth + 1, remaining);
    }
  }
  catch (const std::exception&) {
    // Encrypted or application content need not be a nested TLV sequence.
  }
}

// Fast rejection before recursive decoding is essential near the CPU limit.
// This opt-in probe targets the timestamp/hex requestId from ServiceUser::makeRequestId.
// It is only a sampling filter; the parser still checks actual packet names.
bool
hasSampledRequest(const ndn::Block& packet, const char* event)
{
  const std::string_view wire(reinterpret_cast<const char*>(packet.data()), packet.size());
  if (std::string_view(event) == "face_interest" &&
      (wire.find("MAPPING") != wire.npos || wire.find("input") != wire.npos)) return true;
  // Targeted IDs pack the provider URI and nonce into one component, so their
  // timestamp is not at a generic component boundary. Let record() hash the
  // full escaped URI instead of dropping a selected targeted packet here.
  if (wire.find(ndn_service_framework::detail::TARGETED_REQUEST_ID_PREFIX) != wire.npos)
    return true;
  size_t pos = 0;
  while ((pos = wire.find('T', pos)) != wire.npos) {
    const auto marker = pos++;
    if (marker < 10) continue;
    const auto begin = marker - 8;
    const auto length = static_cast<unsigned char>(wire[begin - 1]);
    // The nonce is not zero-padded. Respect the actual generic component's
    // one-byte length; the following TLV type can itself be an ASCII hex digit.
    if (static_cast<unsigned char>(wire[begin - 2]) != ndn::tlv::GenericNameComponent ||
        length < 17 || length > 39 || begin + length > wire.size()) continue;
    const auto id = wire.substr(begin, length);
    const auto separator = id.find('-', 15);
    if ((separator != 15 && separator != 22) || separator + 1 == id.size() ||
        id.size() - separator - 1 > 16 || (separator == 22 && id[15] != '.')) continue;
    bool valid = true;
    for (size_t i = 0; i < id.size(); ++i) {
      if (i == 8 || i == separator || (separator == 22 && i == 15)) continue;
      if ((id[i] < '0' || id[i] > '9') &&
          (i < separator || id[i] < 'a' || id[i] > 'f')) {
        valid = false;
        break;
      }
    }
    if (valid && sampleAllows('/' + std::string(id))) return true;
  }
  return false;
}

void
observe(const ndn::Block& packet, const char* event, const void* face) noexcept
{
  if (traceFile() < 0) return;
  const auto stamp = nowUs();
  try {
    // Parsing touches only this local Block copy, never the forwarded argument.
    ndn::Block copy(packet);
    if (std::string_view(event) == "face_receive") {
      if (copy.type() == 100) {
        copy.parse();
        copy = copy.get(80).blockFromValue();
      }
      if (copy.type() == ndn::tlv::Data) {
        copy.parse();
        const ndn::Name name(copy.get(ndn::tlv::Name));
        record("face_receive_network", "data", name, name.toUri(), stamp, face, true);
      }
    }
    if (sampleInterval() > 1 && copy.hasWire() && !hasSampledRequest(copy, event)) return;
    unsigned remaining = 256;
    visit(copy, event, {}, stamp, face, 0, remaining);
  }
  catch (const std::exception&) {
    // Let the original implementation handle malformed packets unchanged.
  }
}

} // namespace

namespace ndn {

PendingInterestHandle
Face::expressInterest(const Interest& interest, const DataCallback& success,
                      const NackCallback& nack, const TimeoutCallback& timeout)
{
  static const auto call = next<PendingInterestHandle (*)(Face*, const Interest&,
    const DataCallback&, const NackCallback&, const TimeoutCallback&)>(
    "_ZN3ndn4Face15expressInterestERKNS_8InterestERKSt8functionIFvS3_RKNS_4DataEEERKS4_"
    "IFvS3_RKNS_2lp4NackEEERKS4_IFvS3_EE");
  if (traceFile() >= 0) {
    if (!interest.hasApplicationParameters()) {
      // Count all real retrieval Interests, including publications whose Name
      // contains only producer/epoch/sequence, without recursively decoding them.
      const auto stamp = nowUs();
      record("face_interest", "interest", interest.getName(), interest.getName().toUri(),
             stamp, this, true);
    }
    else observe(interest.wireEncode(), "face_interest", this);
  }
  return call(this, interest, success, nack, timeout);
}

void
Face::put(const Data& data)
{
  static const auto call = next<void (*)(Face*, const Data&)>(
    "_ZN3ndn4Face3putERKNS_4DataE");
  if (traceFile() >= 0) observe(data.wireEncode(), "face_data", this);
  call(this, data);
}

void
Face::onReceiveElement(const Block& packet)
{
  static const auto call = next<void (*)(Face*, const Block&)>(
    "_ZN3ndn4Face16onReceiveElementERKNS_5BlockE");
  observe(packet, "face_receive", this);
  call(this, packet);
}

} // namespace ndn

namespace ndn::security {

void
Validator::validate(const Data& data, const DataValidationSuccessCallback& success,
                    const DataValidationFailureCallback& failure)
{
  static const auto call = next<void (*)(Validator*, const Data&,
    const DataValidationSuccessCallback&, const DataValidationFailureCallback&)>(
    "_ZN3ndn8security9Validator8validateERKNS_4DataERKSt8functionIFvS4_EERKS5_IFvS4_RKNS0_15ValidationErrorEEE");
  const auto id = traceFile() >= 0 ? requestId(data.getName()) : std::string();
  if (traceFile() < 0 || id.empty() || !sampleAllows(id)) {
    call(this, data, success, failure);
    return;
  }
  observe(data.wireEncode(), "validation_begin", this);
  call(this, data,
    [success](const Data& accepted) {
      observe(accepted.wireEncode(), "validation_done", nullptr);
      success(accepted);
    },
    [failure](const Data& rejected, const ValidationError& error) {
      observe(rejected.wireEncode(), "validation_failed", nullptr);
      failure(rejected, error);
    });
}

} // namespace ndn::security

extern "C" uint64_t observedPrepare(void*, const ndn::Name&, ndn::span<const uint8_t>,
  const ndn::Name&, ndn::time::milliseconds, std::vector<ndn::Block>,
  const std::shared_ptr<const void>&, const std::function<bool()>&)
  asm("_ZN3ndn3svs9SVSPubSub17prepareAndPublishERKNS_4NameEN6nonstd9span_lite4spanIKhLm18446744073709551615EEES4_N5boost6chrono8durationIlNSA_5ratioILl1ELl1000EEEEESt6vectorINS_5BlockESaISH_EERKSt10shared_ptrIKvERKSt8functionIFbvEE");

extern "C" uint64_t
observedPrepare(void* owner, const ndn::Name& name, ndn::span<const uint8_t> value,
  const ndn::Name& node, ndn::time::milliseconds freshness, std::vector<ndn::Block> mappings,
  const std::shared_ptr<const void>& ticket, const std::function<bool()>& canCommit)
{
  static const auto call = next<decltype(&observedPrepare)>(
    "_ZN3ndn3svs9SVSPubSub17prepareAndPublishERKNS_4NameEN6nonstd9span_lite4spanIKhLm18446744073709551615EEES4_N5boost6chrono8durationIlNSA_5ratioILl1ELl1000EEEEESt6vectorINS_5BlockESaISH_EERKSt10shared_ptrIKvERKSt8functionIFbvEE");
  if (traceFile() >= 0) record("sdk_prepare_begin", "application", name, {}, nowUs());
  const auto result = call(owner, name, value, node, freshness, std::move(mappings), ticket, canCommit);
  if (traceFile() >= 0) record("sdk_prepare_done", "application", name, {}, nowUs());
  return result;
}

extern "C" void observedCommit(void*, const ndn::Name&, uint64_t, const ndn::Name&,
  std::vector<ndn::Block>, ndn::span<const std::shared_ptr<const ndn::Data>>,
  const std::shared_ptr<const ndn::Data>&, const std::shared_ptr<const void>&)
  asm("_ZN3ndn3svs9SVSPubSub17commitPublicationERKNS_4NameEmS4_St6vectorINS_5BlockESaIS6_EEN6nonstd9span_lite4spanIKSt10shared_ptrIKNS_4DataEELm18446744073709551615EEERSG_RKSC_IKvE");

extern "C" void
observedCommit(void* owner, const ndn::Name& node, uint64_t sequence, const ndn::Name& name,
  std::vector<ndn::Block> mappings, ndn::span<const std::shared_ptr<const ndn::Data>> packets,
  const std::shared_ptr<const ndn::Data>& unsolicited, const std::shared_ptr<const void>& ticket)
{
  static const auto call = next<decltype(&observedCommit)>(
    "_ZN3ndn3svs9SVSPubSub17commitPublicationERKNS_4NameEmS4_St6vectorINS_5BlockESaIS6_EEN6nonstd9span_lite4spanIKSt10shared_ptrIKNS_4DataEELm18446744073709551615EEERSG_RKSC_IKvE");
  if (traceFile() >= 0) record("sdk_prepared", "application", name, {}, nowUs());
  call(owner, node, sequence, name, std::move(mappings), packets, unsolicited, ticket);
}

#ifdef NDNSF_RPC_PROBE_TEST
int
main()
{
  setenv("NDNSF_RPC_TRACE_SAMPLE", "256", 1);
  unsigned failures = 0;
  const auto check = [&](const std::string& id, bool expected, bool trailingTimestamp) {
    ndn::Name name("/example/hello/user/NDNSF/REQUEST/HELLO");
    name.append(id);
    ndn::Block wire;
    if (trailingTimestamp) {
      wire = ndn::Block(ndn::tlv::Content);
      wire.push_back(name.wireEncode());
      wire.push_back(ndn::name::Component::fromNumber(1, ndn::tlv::TimestampNameComponent));
      wire.encode();
    }
    else {
      ndn::Interest interest(name);
      interest.setCanBePrefix(false);
      wire = interest.wireEncode();
    }
    if (hasSampledRequest(wire, "face_receive") != expected) {
      ++failures;
      std::fprintf(stderr, "sampler mismatch: %s trailing=%d\n", id.c_str(), trailingTimestamp);
    }
  };
  // Actual selected/unselected IDs from the frozen 300/s run, including an unpadded nonce.
  check("20261211T170901.493969-2bdb96ffdb694be5", true, false);
  check("20261211T170903.626505-c3bf86be44977d6", true, false);
  check("20261211T170903.626505-c3bf86be44977d6", true, true);
  check("20261211T170909.769206-3dfa7859b1f2b690", false, false);
  // to_iso_string omits an exactly-zero fractional second.
  check("20261211T170903-46", true, false);
  // The complete escaped IDs hash to 0 and 105 modulo 256, respectively.
  const auto checkTargeted = [&] (const char* freshId, bool selected) {
    ndn::Name name("/example/hello/user/NDNSF/REQUEST/HELLO");
    name.append(ndn_service_framework::detail::makeTargetedRequestId(
      ndn::Name("/example/hello/provider/A"), ndn::Name(freshId)));
    ndn::Interest interest(name);
    interest.setCanBePrefix(false);
    if ((selected && !hasSampledRequest(interest.wireEncode(), "face_receive")) ||
        sampleAllows(requestId(name)) != selected) {
      ++failures;
      std::fprintf(stderr, "targeted sampler mismatch: %s\n", freshId);
    }
  };
  checkTargeted("/20261212T115921.202887-eafbfc534e2f76e4", true);
  checkTargeted("/20261212T115921.202887-eafbfc534e2f750c", false);
  std::fprintf(stderr, "5 sampler cases, 2 targeted cases, %u failures\n", failures);
  return failures == 0 ? 0 : 1;
}
#endif
