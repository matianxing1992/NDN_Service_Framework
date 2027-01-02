#include "ExecutionLeaseService.hpp"
#include "NativeExecutionPlanJson.hpp"
#include "NativeObservedOfferV3.hpp"
#include "NativePlanning.hpp"
#include "ProviderResourceProbe.hpp"
#include "detail/conflict-admission-order.hpp"
#include "detail/conflict-permit.hpp"
#include "detail/placement-host-memory.hpp"
#include "training.hpp"

#include <ndn-cxx/name.hpp>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace ndnsf::di {

std::vector<std::size_t>
detail::selectConflictAdmissions(const std::vector<ConflictAdmissionRequest>& queued,
                         const std::vector<ConflictAdmissionRequest>& granted,
                         const ConflictAdmissionLimits& limits)
{
  const auto isValid = [&limits] (const ConflictAdmissionRequest& claims) {
    std::set<std::string> seen;
    if (claims.empty())
      return false;
    for (const auto& [resource, quantity, exclusive] : claims) {
      const auto limit = limits.find(resource);
      if (resource.empty() || !seen.insert(resource).second || limit == limits.end() ||
          quantity == 0 || quantity > limit->second.first ||
          (limit->second.second && !exclusive))
        return false;
    }
    return true;
  };
  std::map<std::string, std::vector<std::pair<std::uint64_t, bool>>> active;
  const auto admit = [&active] (const ConflictAdmissionRequest& claims) {
    for (const auto& [resource, quantity, exclusive] : claims)
      active[resource].emplace_back(quantity, exclusive);
  };
  for (const auto& claims : granted) {
    if (!isValid(claims))
      throw std::invalid_argument("invalid granted conflict admission claim");
    admit(claims);
  }

  std::vector<std::size_t> selected;
  for (std::size_t index = 0; index < queued.size(); ++index) {
    const auto& claims = queued[index];
    if (!isValid(claims))
      continue;
    const bool blocked = std::any_of(claims.begin(), claims.end(), [&] (const auto& claim) {
      const auto& [resource, quantity, exclusive] = claim;
      const auto owners = active.find(resource);
      if (owners == active.end())
        return false;
      const auto& [capacity, exclusiveResource] = limits.at(resource);
      auto remaining = capacity;
      for (const auto& [units, ownerExclusive] : owners->second) {
        if (exclusiveResource || exclusive || ownerExclusive || units > remaining)
          return true;
        remaining -= units;
      }
      return quantity > remaining;
    });
    if (!blocked) {
      selected.push_back(index);
      admit(claims);
    }
  }
  return selected;
}


void
NativeLeaseResourceCharge::deductFrom(ProviderResourceSnapshot& available) const
{
  // A lease does not report how much is already visible in the OS counters.
  // Use the same conservative headroom as the host PREPARE resolver.
  const auto remaining = [](std::uint64_t capacity, std::uint64_t used) {
    return capacity > used ? capacity - used : 0;
  };
  available.hostAvailableMemoryBytes = remaining(available.effectiveAvailableMemoryBytes(),
                                                  hostBytes);
  auto& limits = available.limits;
  if (available.stagingAvailableBytes || limits.diskBytes != 0) {
    auto free = available.stagingAvailableBytes.value_or(limits.diskBytes);
    if (limits.diskBytes != 0)
      free = std::min(free, limits.diskBytes);
    available.stagingAvailableBytes = remaining(free, stagingBytes);
  }
  limits.cpuMillicores = remaining(limits.cpuMillicores, cpuMillicores);
  if (nicBytesPerSecond != 0) {
    if (available.networkInterface && available.networkInterface->linkBytesPerSecond) {
      limits.nicBytesPerSecond = std::min(limits.nicBytesPerSecond,
                                          *available.networkInterface->linkBytesPerSecond);
    }
    limits.nicBytesPerSecond = remaining(limits.nicBytesPerSecond, nicBytesPerSecond);
    if (limits.nicBytesPerSecond == 0)
      available.networkInterface.reset();
  }
}

void
NativeLeaseResourceCharge::deductFrom(NativeDeviceResourceObservationV3& device) const
{
  const auto it = deviceMemoryMiB.find(device.device);
  if (it != deviceMemoryMiB.end())
    device.freeMemoryMb -= std::min(device.freeMemoryMb, it->second);
}

NativeLeaseResourceCharge
nativeLeaseResourceCharge(const NativeSelectionRoleV3& role, std::uint32_t onnxCpuThreads)
{
  std::uint64_t hostBytes = 0;
  std::uint64_t stagingBytes = role.maxAssembledBytes;
  if (role.trainingBinding) {
    // Placement, the lease proof and the Provider recheck must charge the same
    // sealed training total; the shared function owns the overflow check.
    const auto charge = nativeTrainingRoleTotalCharge(role, role.backend);
    if (!charge || charge->hostBytes == 0)
      throw std::invalid_argument("leased training role requires a bounded host memory charge");
    hostBytes = charge->hostBytes;
    stagingBytes = charge->stagingBytes;
  }
  else {
    const auto charge = detail::roleHostMemoryCharge(role.maxSourceBytes,
                                                     role.maxAssembledBytes, role.backend,
                                                     role.requiredDeviceMemoryMb);
    if (!charge || charge->hostBytes == 0)
      throw std::invalid_argument("leased role requires a bounded host memory charge");
    hostBytes = charge->hostBytes;
    stagingBytes = charge->stagingBytes;
  }
  NativeLeaseResourceCharge result{hostBytes, stagingBytes, {},
                                   detail::roleCpuMillicores(role.backend, onnxCpuThreads),
                                   role.nicBytesPerSecond};
  for (const auto& device : role.deviceSet) {
    if (device.rfind("cuda:", 0) != 0 || role.requiredDeviceMemoryMb == 0 ||
        !result.deviceMemoryMiB.emplace(device, role.requiredDeviceMemoryMb).second)
      throw std::invalid_argument("leased accelerator role requires a bounded device charge");
  }
  return result;
}

std::string
NativeLeaseResourceProof::encode() const
{
  NativeJson roles = NativeJson::object();
  for (const auto& [role, charge] : charges) {
    auto row = NativeJson::array({charge.hostBytes, charge.stagingBytes});
    if (!charge.deviceMemoryMiB.empty() || charge.cpuMillicores != 0 || charge.nicBytesPerSecond != 0)
      row.push_back(charge.deviceMemoryMiB);
    if (charge.cpuMillicores != 0 || charge.nicBytesPerSecond != 0)
      row.push_back(charge.cpuMillicores);
    if (charge.nicBytesPerSecond != 0)
      row.push_back(charge.nicBytesPerSecond);
    roles[role] = std::move(row);
  }
  return nativeCanonicalJson({{"binding", binding}, {"roles", std::move(roles)}});
}

NativeLeaseResourceProof
NativeLeaseResourceProof::decode(const std::string& wire)
{
  if (wire.size() > (32U << 10))
    throw std::invalid_argument("execution lease resource proof exceeds the wire bound");
  const auto value = nativeParseJson(wire);
  NativeLeaseResourceProof proof;
  proof.binding = value.at("binding").get<std::string>();
  const auto& roles = value.at("roles");
  if (value.size() != 2 || proof.binding.size() != 71 || !roles.is_object() || roles.empty())
    throw std::invalid_argument("execution lease resource proof is incomplete");
  for (auto row = roles.begin(); row != roles.end(); ++row) {
    if (row.key().empty() || !row->is_array() || row->size() < 2 || row->size() > 5 ||
        !row->at(0).is_number_unsigned() || !row->at(1).is_number_unsigned())
      throw std::invalid_argument("execution lease role charge is invalid");
    const auto host = row->at(0).get<std::uint64_t>();
    const auto staging = row->at(1).get<std::uint64_t>();
    if (host == 0 || staging > host)
      throw std::invalid_argument("execution lease role charge is inconsistent");
    NativeLeaseResourceCharge charge{host, staging, {}};
    if (row->size() >= 3) {
      const auto& devices = row->at(2);
      if (!devices.is_object())
        throw std::invalid_argument("execution lease device charges are invalid");
      for (auto device = devices.begin(); device != devices.end(); ++device) {
        if (device.key().rfind("cuda:", 0) != 0 || !device->is_number_unsigned() ||
            device->get<std::uint64_t>() == 0)
          throw std::invalid_argument("execution lease device charge is invalid");
        charge.deviceMemoryMiB.emplace(device.key(), device->get<std::uint64_t>());
      }
    }
    if (row->size() >= 4) {
      const auto& cpu = row->at(3);
      if (!cpu.is_number_unsigned())
        throw std::invalid_argument("execution lease CPU charge is invalid");
      charge.cpuMillicores = cpu.get<std::uint64_t>();
    }
    if (row->size() == 5) {
      const auto& nic = row->at(4);
      if (!nic.is_number_unsigned())
        throw std::invalid_argument("execution lease NIC charge is invalid");
      charge.nicBytesPerSecond = nic.get<std::uint64_t>();
    }
    proof.charges.emplace(row.key(), std::move(charge));
  }
  if (proof.encode() != wire)
    throw std::invalid_argument("execution lease resource proof is not canonical");
  return proof;
}

NativeLeaseResourceCharge
NativeLeaseResourceProof::total() const
{
  NativeLeaseResourceCharge result;
  for (const auto& [role, charge] : charges) {
    if (charge.hostBytes > std::numeric_limits<std::uint64_t>::max() - result.hostBytes ||
        charge.stagingBytes > std::numeric_limits<std::uint64_t>::max() - result.stagingBytes ||
        charge.cpuMillicores > std::numeric_limits<std::uint64_t>::max() - result.cpuMillicores ||
        charge.nicBytesPerSecond >
          std::numeric_limits<std::uint64_t>::max() - result.nicBytesPerSecond)
      throw std::overflow_error("execution lease resource proof total exceeds uint64");
    result.hostBytes += charge.hostBytes;
    result.stagingBytes += charge.stagingBytes;
    result.cpuMillicores += charge.cpuMillicores;
    result.nicBytesPerSecond += charge.nicBytesPerSecond;
    for (const auto& [device, mib] : charge.deviceMemoryMiB) {
      auto& total = result.deviceMemoryMiB[device];
      if (mib > std::numeric_limits<std::uint64_t>::max() - total)
        throw std::overflow_error("execution lease device charge exceeds uint64");
      total += mib;
    }
  }
  return result;
}

std::string
nativeExecutionLeaseProof(const std::string& requester, const std::string& provider,
                          const std::string& service, const std::string& requestId,
                          const std::string& planDigest, const std::string& providerEpoch,
                          const std::vector<std::string>& roles)
{
  const auto canonicalName = [](const std::string& name) {
    return ndn::Name(name).toUri(ndn::name::UriFormat::CANONICAL);
  };
  return nativePlanningDigest(nativeCanonicalJson({
    {"schema", "ndnsf-di-selection-lease-v1"}, {"requester", canonicalName(requester)},
    {"provider", canonicalName(provider)}, {"service", canonicalName(service)},
    {"request_id", canonicalName(requestId)},
    {"plan_digest", planDigest}, {"provider_epoch", providerEpoch}, {"roles", roles}}));
}

namespace {

std::string
operationName(LeaseOperation operation)
{
  switch (operation) {
    case LeaseOperation::Prepare: return "PREPARE";
    case LeaseOperation::Commit: return "COMMIT";
    case LeaseOperation::Abort: return "ABORT";
    case LeaseOperation::Renew: return "RENEW";
    case LeaseOperation::Release: return "RELEASE";
    case LeaseOperation::Inspect: return "INSPECT";
  }
  throw std::invalid_argument("unknown lease operation");
}

LeaseOperation
parseOperation(const std::string& value)
{
  if (value == "PREPARE") return LeaseOperation::Prepare;
  if (value == "COMMIT") return LeaseOperation::Commit;
  if (value == "ABORT") return LeaseOperation::Abort;
  if (value == "RENEW") return LeaseOperation::Renew;
  if (value == "RELEASE") return LeaseOperation::Release;
  if (value == "INSPECT") return LeaseOperation::Inspect;
  throw std::invalid_argument("invalid lease operation");
}

std::string
escapeJson(const std::string& value)
{
  std::ostringstream output;
  for (unsigned char ch : value) {
    switch (ch) {
      case '"': output << "\\\""; break;
      case '\\': output << "\\\\"; break;
      case '\b': output << "\\b"; break;
      case '\f': output << "\\f"; break;
      case '\n': output << "\\n"; break;
      case '\r': output << "\\r"; break;
      case '\t': output << "\\t"; break;
      default:
        if (ch < 0x20) {
          static constexpr char hex[] = "0123456789abcdef";
          output << "\\u00" << hex[ch >> 4] << hex[ch & 0x0f];
        }
        else {
          output << static_cast<char>(ch);
        }
    }
  }
  return output.str();
}

std::string
quote(const std::string& value)
{
  return "\"" + escapeJson(value) + "\"";
}

std::string
encodeStringArray(const std::vector<std::string>& values)
{
  std::ostringstream output;
  output << '[';
  for (size_t i = 0; i < values.size(); ++i) {
    if (i != 0) output << ',';
    output << quote(values[i]);
  }
  output << ']';
  return output.str();
}

std::string
base64Encode(const ndn::Buffer& value)
{
  if (value.empty()) return {};
  std::string output(4 * ((value.size() + 2) / 3), '\0');
  const auto size = EVP_EncodeBlock(
    reinterpret_cast<unsigned char*>(&output[0]), value.data(),
    static_cast<int>(value.size()));
  output.resize(static_cast<size_t>(size));
  return output;
}

ndn::Buffer
base64Decode(const std::string& value)
{
  if (value.empty()) return {};
  if (value.size() % 4 != 0) {
    throw std::invalid_argument("invalid base64 lease binding");
  }
  ndn::Buffer output((value.size() / 4) * 3);
  const auto size = EVP_DecodeBlock(output.data(),
                                    reinterpret_cast<const unsigned char*>(value.data()),
                                    static_cast<int>(value.size()));
  if (size < 0) {
    throw std::invalid_argument("invalid base64 lease binding");
  }
  size_t adjusted = static_cast<size_t>(size);
  if (!value.empty() && value.back() == '=') --adjusted;
  if (value.size() > 1 && value[value.size() - 2] == '=') --adjusted;
  output.resize(adjusted);
  return output;
}

boost::property_tree::ptree
parseJson(const std::string& wire)
{
  boost::property_tree::ptree root;
  std::istringstream input(wire);
  try {
    boost::property_tree::read_json(input, root);
  }
  catch (const boost::property_tree::json_parser_error& error) {
    throw std::invalid_argument(std::string("malformed lease payload: ") + error.what());
  }
  if (root.get<std::string>("schema", "") != EXECUTION_LEASE_CODEC_SCHEMA) {
    throw std::invalid_argument("unsupported lease operation schema");
  }
  return root;
}

std::vector<std::string>
readStringArray(const boost::property_tree::ptree& root, const std::string& key)
{
  std::vector<std::string> output;
  const auto child = root.get_child_optional(key);
  if (!child) return output;
  for (const auto& item : *child) {
    output.push_back(item.second.get_value<std::string>());
  }
  return output;
}

} // namespace

std::string
encodeLeaseOperationRequest(const LeaseOperationRequest& request)
{
  std::ostringstream output;
  output << '{';
  bool hasField = false;
  auto append = [&] (const std::string& key, const std::string& value) {
    if (hasField) output << ',';
    output << quote(key) << ':' << value;
    hasField = true;
  };
  if (request.attempt != 0) {
    append("attempt", std::to_string(request.attempt));
  }
  if (!request.conflictPermit.empty()) {
    append("conflictPermit", quote(request.conflictPermit));
  }
  if (request.expiresAtMs != 0) {
    append("expiresAtMs", std::to_string(request.expiresAtMs));
  }
  append("idempotencyKey", quote(request.idempotencyKey));
  if (!request.leaseId.empty()) {
    append("leaseId", quote(request.leaseId));
  }
  append("operation", quote(operationName(request.operation)));
  append("planDigest", quote(request.planDigest));
  if (!request.providerEpoch.empty()) {
    append("providerEpoch", quote(request.providerEpoch));
  }
  append("requestId", quote(request.requestId));
  if (!request.resourceBindingProof.empty()) {
    append("resourceBindingProof", quote(base64Encode(request.resourceBindingProof)));
  }
  if (request.resourceBindingSchema != "ndnsf-di-binding-v1") {
    append("resourceBindingSchema", quote(request.resourceBindingSchema));
  }
  if (!request.roles.empty()) {
    append("roles", encodeStringArray(request.roles));
  }
  append("schema", quote(EXECUTION_LEASE_CODEC_SCHEMA));
  append("targetServiceName", quote(request.targetServiceName));
  output << '}';
  return output.str();
}

LeaseOperationRequest
decodeLeaseOperationRequest(const std::string& wire)
{
  const auto root = parseJson(wire);
  LeaseOperationRequest request;
  request.operation = parseOperation(root.get<std::string>("operation"));
  request.requestId = root.get<std::string>("requestId", "");
  request.planDigest = root.get<std::string>("planDigest", "");
  request.idempotencyKey = root.get<std::string>("idempotencyKey", "");
  request.targetServiceName = root.get<std::string>("targetServiceName", "");
  request.leaseId = root.get<std::string>("leaseId", "");
  request.providerEpoch = root.get<std::string>("providerEpoch", "");
  request.resourceBindingSchema = root.get<std::string>(
    "resourceBindingSchema", "ndnsf-di-binding-v1");
  request.resourceBindingProof = base64Decode(
    root.get<std::string>("resourceBindingProof", ""));
  request.roles = readStringArray(root, "roles");
  request.expiresAtMs = root.get<uint64_t>("expiresAtMs", 0);
  request.attempt = root.get<uint64_t>("attempt", 0);
  request.conflictPermit = root.get<std::string>("conflictPermit", "");
  if (request.requestId.empty() || request.planDigest.empty() ||
      request.idempotencyKey.empty() || request.targetServiceName.empty()) {
    throw std::invalid_argument("lease request is missing required binding fields");
  }
  return request;
}

std::string
encodeLeaseOperationResponse(const LeaseOperationResponse& response)
{
  std::ostringstream output;
  output << "{\"conflictKeys\":" << encodeStringArray(response.conflictKeys)
         << ",\"executionDeadlineMs\":" << response.executionDeadlineMs
         << ",\"expiresAtMs\":" << response.expiresAtMs
         << ",\"leaseId\":" << quote(response.leaseId)
         << ",\"operation\":" << quote(operationName(response.operation))
         << ",\"providerEpoch\":" << quote(response.providerEpoch)
         << ",\"reasonCode\":" << quote(response.reasonCode)
         << ",\"retryAfterMs\":" << response.retryAfterMs
         << ",\"schema\":" << quote(EXECUTION_LEASE_CODEC_SCHEMA)
         << ",\"state\":" << quote(response.state)
         << ",\"status\":" << (response.status ? "true" : "false") << '}';
  return output.str();
}

LeaseOperationResponse
decodeLeaseOperationResponse(const std::string& wire)
{
  const auto root = parseJson(wire);
  LeaseOperationResponse response;
  response.status = root.get<bool>("status", false);
  response.operation = parseOperation(root.get<std::string>("operation"));
  response.reasonCode = root.get<std::string>("reasonCode", "");
  response.leaseId = root.get<std::string>("leaseId", "");
  response.providerEpoch = root.get<std::string>("providerEpoch", "");
  response.state = root.get<std::string>("state", "");
  response.expiresAtMs = root.get<uint64_t>("expiresAtMs", 0);
  response.executionDeadlineMs = root.get<uint64_t>("executionDeadlineMs", 0);
  response.conflictKeys = readStringArray(root, "conflictKeys");
  response.retryAfterMs = root.get<uint64_t>("retryAfterMs", 0);
  return response;
}

SharedExecutionLeaseState::SharedExecutionLeaseState(std::string providerEpoch)
  : table(std::move(providerEpoch))
{
}

ExecutionLeaseService::ExecutionLeaseService(
  std::string providerName, std::string targetServiceName,
  ConflictKeyResolver conflictKeyResolver,
  std::string providerEpoch)
  : ExecutionLeaseService(std::move(providerName), std::move(targetServiceName),
                          std::move(conflictKeyResolver),
                          std::make_shared<SharedExecutionLeaseState>(
                            std::move(providerEpoch)))
{
}

ExecutionLeaseService::ExecutionLeaseService(
  std::string providerName, std::string targetServiceName,
  ConflictKeyResolver conflictKeyResolver,
  std::shared_ptr<SharedExecutionLeaseState> sharedState)
  : ExecutionLeaseService(std::move(providerName), std::move(targetServiceName),
                          std::move(conflictKeyResolver), std::move(sharedState), nullptr)
{
}

ExecutionLeaseService::ExecutionLeaseService(
  std::string providerName, std::string targetServiceName,
  ConflictKeyResolver conflictKeyResolver,
  std::shared_ptr<SharedExecutionLeaseState> sharedState,
  std::shared_ptr<const detail::ConflictLeasePolicy> conflictPolicy)
  : m_providerName(std::move(providerName))
  , m_targetServiceName(std::move(targetServiceName))
  , m_conflictKeyResolver(std::move(conflictKeyResolver))
  , m_sharedState(std::move(sharedState))
  , m_conflictPolicy(std::move(conflictPolicy))
{
  if (m_providerName.empty() || m_targetServiceName.empty() || !m_conflictKeyResolver ||
      !m_sharedState) {
    throw std::invalid_argument("execution lease service requires provider and resolver");
  }
  if (m_conflictPolicy && (!m_conflictPolicy->publicKey ||
      !m_conflictPolicy->authority.is_object() || m_conflictPolicy->resource.empty() ||
      m_conflictPolicy->quantity == 0)) {
    throw std::invalid_argument("invalid Provider conflict permit policy");
  }
}

std::string
ExecutionLeaseService::handle(const ExecutionLeaseRequestContext& context,
                              const std::string& payload, uint64_t nowMs)
{
  LeaseOperationRequest request;
  try {
    request = decodeLeaseOperationRequest(payload);
  }
  catch (const std::exception&) {
    LeaseOperationResponse response;
    response.reasonCode = "LEASE_INTERNAL_ERROR";
    return encodeLeaseOperationResponse(response);
  }
  if (context.requesterIdentity.empty() || context.providerName != m_providerName ||
      context.serviceName != EXECUTION_LEASE_SERVICE_NAME ||
      context.requestId.empty()) {
    LeaseOperationResponse response;
    response.operation = request.operation;
    response.reasonCode = "LEASE_BINDING_MISMATCH";
    return encodeLeaseOperationResponse(response);
  }
  if (request.targetServiceName != m_targetServiceName) {
    LeaseOperationResponse response;
    response.operation = request.operation;
    response.reasonCode = "LEASE_SERVICE_MISMATCH";
    return encodeLeaseOperationResponse(response);
  }

  if (request.operation == LeaseOperation::Inspect) {
    LeaseOperationResponse response;
    response.operation = request.operation;
    const auto existing = m_sharedState->table.find(request.leaseId);
    if (!existing || existing->providerEpoch != request.providerEpoch ||
        existing->requesterName != context.requesterIdentity ||
        existing->requestId != request.requestId || existing->planDigest != request.planDigest ||
        existing->serviceName != m_targetServiceName) {
      response.reasonCode = "LEASE_BINDING_MISMATCH";
    }
    else {
      response.status = true;
      response.reasonCode = "OK";
      response.leaseId = existing->leaseId;
      response.providerEpoch = existing->providerEpoch;
      response.state = ndn_service_framework::toString(existing->state);
    }
    return encodeLeaseOperationResponse(response);
  }

  if (request.operation != LeaseOperation::Prepare) {
    // Shared table: the non-Prepare wire ops carry only leaseId/epoch/
    // requester/idempotency, so an existing row must first be pinned to this
    // target. A cross-target row is refused here before Core sees it (a
    // replayed result of another service's lease must never be returned
    // through this route); an unknown lease keeps Core's missing/expired
    // handling and Core still owns requester/epoch/state/replay checks.
    const auto existing = m_sharedState->table.find(request.leaseId);
    if (existing && existing->serviceName != m_targetServiceName) {
      LeaseOperationResponse response;
      response.operation = request.operation;
      response.reasonCode = "LEASE_SERVICE_MISMATCH";
      return encodeLeaseOperationResponse(response);
    }
  }

  ndn_service_framework::ExecutionLeaseResult result;
  if (request.operation == LeaseOperation::Prepare) {
    if (!request.providerEpoch.empty() &&
        request.providerEpoch != m_sharedState->table.providerEpoch()) {
      LeaseOperationResponse response;
      response.operation = request.operation;
      response.reasonCode = ndn_service_framework::execution_lease_reason::STALE_EPOCH;
      return encodeLeaseOperationResponse(response);
    }
    ndn_service_framework::GenericExecutionLease lease;
    lease.providerName = m_providerName;
    lease.requesterName = context.requesterIdentity;
    lease.requestId = request.requestId;
    lease.serviceName = m_targetServiceName;
    lease.planDigest = request.planDigest;
    lease.resourceBindingSchema = request.resourceBindingSchema;
    lease.resourceBindingProof = request.resourceBindingProof;
    lease.expiresAtMs = request.expiresAtMs;
    lease.idempotencyKey = request.idempotencyKey;
    if (m_conflictPolicy || !request.conflictPermit.empty()) {
      try {
        if (!m_conflictPolicy || request.attempt == 0 || request.conflictPermit.size() > (64U << 10))
          throw std::invalid_argument("missing conflict permit context");
        const auto& policy = *m_conflictPolicy;
        const detail::ConflictPermitBinding binding{
          policy.authority, context.requesterIdentity, request.requestId, request.attempt,
          policy.resource, m_providerName, m_sharedState->table.providerEpoch()};
        const auto permit = detail::verifyNativeConflictPermit(
          nativeParseJson(request.conflictPermit, 8), *policy.publicKey, binding,
          request.planDigest, nowMs);
        if (permit.quantity != policy.quantity)
          throw std::invalid_argument("incorrect conflict permit quantity");
        lease.authorizationDeadlineMs = permit.expiresAt;
        lease.expiresAtMs = std::min(lease.expiresAtMs, permit.expiresAt);
        lease.idempotencyKey = "conflict-permit:" + permit.permitId;
      }
      catch (const std::exception&) {
        LeaseOperationResponse response;
        response.operation = request.operation;
        response.reasonCode = "DI_CONFLICT_PERMIT_REJECTED";
        return encodeLeaseOperationResponse(response);
      }
    }
    // Shared state serializes slot selection across services after admission.
    std::lock_guard<std::mutex> lock(m_sharedState->prepareMutex);
    result = m_sharedState->table.prepareWithLocalConflictKeys(
      std::move(lease), nowMs, request.roles, [&] {
        return m_conflictKeyResolver(request, context);
      });
  }
  else if (request.operation == LeaseOperation::Commit) {
    result = m_sharedState->table.commit(request.leaseId, request.providerEpoch,
                                         context.requesterIdentity,
                                         request.idempotencyKey, nowMs);
  }
  else if (request.operation == LeaseOperation::Abort) {
    result = m_sharedState->table.abort(request.leaseId, request.providerEpoch,
                                        context.requesterIdentity,
                                        request.idempotencyKey, nowMs);
  }
  else if (request.operation == LeaseOperation::Renew) {
    result = m_sharedState->table.renew(request.leaseId, request.providerEpoch,
                                        context.requesterIdentity,
                                        request.idempotencyKey, nowMs,
                                        request.expiresAtMs);
  }
  else {
    result = m_sharedState->table.releaseCommitted(
      request.leaseId, request.providerEpoch, context.requesterIdentity, request.idempotencyKey, nowMs);
  }
  return encodeLeaseOperationResponse(fromCore(request.operation, result));
}

ndn_service_framework::ProviderExecutionLeaseTable&
ExecutionLeaseService::table() noexcept
{
  return m_sharedState->table;
}

LeaseOperationResponse
ExecutionLeaseService::fromCore(
  LeaseOperation operation,
  const ndn_service_framework::ExecutionLeaseResult& result)
{
  LeaseOperationResponse response;
  response.status = result.status;
  response.operation = operation;
  response.reasonCode = result.reasonCode;
  // Neither a replay conflict nor a foreign ID authorizes reading the reservation.
  if (result.reasonCode == ndn_service_framework::execution_lease_reason::IDEMPOTENCY_CONFLICT ||
      result.reasonCode == ndn_service_framework::execution_lease_reason::REQUESTER_MISMATCH)
    return response;
  response.leaseId = result.lease.leaseId;
  response.providerEpoch = result.lease.providerEpoch;
  response.state = ndn_service_framework::toString(result.lease.state);
  response.expiresAtMs = result.lease.expiresAtMs;
  response.executionDeadlineMs = result.lease.executionDeadlineMs;
  response.conflictKeys = result.lease.conflictKeys;
  response.retryAfterMs = result.retryAfterMs;
  return response;
}

} // namespace ndnsf::di
