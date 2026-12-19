#ifndef NDNSF_DI_EXECUTION_LEASE_SERVICE_HPP
#define NDNSF_DI_EXECUTION_LEASE_SERVICE_HPP

#include "ndn-service-framework/ExecutionLease.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ndnsf::di {

inline constexpr char EXECUTION_LEASE_SERVICE_NAME[] = "/Inference/Control/Lease";
inline constexpr char EXECUTION_LEASE_CODEC_SCHEMA[] =
  "ndnsf-di-execution-lease-operation-v1";
inline constexpr char NATIVE_EXECUTION_LEASE_CAPABILITY[] = "execution-lease-transaction-v1";
inline constexpr char NATIVE_EXECUTION_RESOURCE_SCHEMA[] = "ndnsf-di-selection-resources-v1";

struct NativeSelectionRoleV3;
struct ProviderResourceSnapshot;
struct NativeDeviceResourceObservationV3;
namespace detail {
struct ConflictLeasePolicy;
} // namespace detail

struct NativeLeaseResourceCharge
{
  std::uint64_t hostBytes = 0;
  std::uint64_t stagingBytes = 0;
  std::map<std::string, std::uint64_t> deviceMemoryMiB;
  std::uint64_t cpuMillicores = 0;
  std::uint64_t nicBytesPerSecond = 0;

  /** Deduct this live commitment from a copy of a measured ACK sample. */
  void deductFrom(ProviderResourceSnapshot& available) const;
  void deductFrom(NativeDeviceResourceObservationV3& device) const;
};

struct NativeLeaseResourceProof
{
  std::string binding;
  std::map<std::string, NativeLeaseResourceCharge> charges;

  std::string encode() const;
  static NativeLeaseResourceProof decode(const std::string& wire);
  NativeLeaseResourceCharge total() const;
};

NativeLeaseResourceCharge
nativeLeaseResourceCharge(const NativeSelectionRoleV3& role, std::uint32_t onnxCpuThreads = 1);

// The role list is the sorted set of roles owned by this Provider in Selection.
std::string
nativeExecutionLeaseProof(const std::string& requester, const std::string& provider,
                          const std::string& service, const std::string& requestId,
                          const std::string& planDigest, const std::string& providerEpoch,
                          const std::vector<std::string>& roles);

enum class LeaseOperation
{
  Prepare,
  Commit,
  Abort,
  Renew,
  Release,
  Inspect,
};

struct LeaseOperationRequest
{
  LeaseOperation operation = LeaseOperation::Prepare;
  std::string requestId;
  std::string planDigest;
  std::string idempotencyKey;
  std::string targetServiceName;
  std::string leaseId;
  std::string providerEpoch;
  std::string resourceBindingSchema = "ndnsf-di-binding-v1";
  ndn::Buffer resourceBindingProof;
  std::vector<std::string> roles;
  uint64_t expiresAtMs = 0;
  uint64_t attempt = 0;
  std::string conflictPermit;
};

struct LeaseOperationResponse
{
  bool status = false;
  LeaseOperation operation = LeaseOperation::Prepare;
  std::string reasonCode;
  std::string leaseId;
  std::string providerEpoch;
  std::string state;
  uint64_t expiresAtMs = 0;
  uint64_t executionDeadlineMs = 0;
  std::vector<std::string> conflictKeys;
  uint64_t retryAfterMs = 0;
};

struct ExecutionLeaseRequestContext
{
  std::string requesterIdentity;
  std::string providerName;
  std::string serviceName;
  std::string requestId;
};

std::string
encodeLeaseOperationRequest(const LeaseOperationRequest& request);

LeaseOperationRequest
decodeLeaseOperationRequest(const std::string& wire);

std::string
encodeLeaseOperationResponse(const LeaseOperationResponse& response);

LeaseOperationResponse
decodeLeaseOperationResponse(const std::string& wire);

/// Per-host shared lease state: one Core table and one prepare mutex shared
/// by every target ExecutionLeaseService instance of the same provider host.
/// All targets serialize slot selection through the same mutex so one target
/// cannot bypass reservations made by another; the table epoch is the host
/// boot epoch and is not resettable per target.
class SharedExecutionLeaseState
{
public:
  explicit
  SharedExecutionLeaseState(std::string providerEpoch = {});

  ndn_service_framework::ProviderExecutionLeaseTable table;
  std::mutex prepareMutex;
};

class ExecutionLeaseService
{
public:
  using ConflictKeyResolver = std::function<std::vector<std::string>(
    const LeaseOperationRequest&, const ExecutionLeaseRequestContext&)>;

  /// Retained legacy constructor: owns a private shared state, so every
  /// instance keeps the exact single-target semantics of the pre-T009-B API.
  ExecutionLeaseService(std::string providerName,
                        std::string targetServiceName,
                        ConflictKeyResolver conflictKeyResolver,
                        std::string providerEpoch = {});

  /// Host constructor: routes this target through the host-wide shared
  /// state (table + prepare mutex) instead of a private one.
  ExecutionLeaseService(std::string providerName,
                        std::string targetServiceName,
                        ConflictKeyResolver conflictKeyResolver,
                        std::shared_ptr<SharedExecutionLeaseState> sharedState);

  ExecutionLeaseService(std::string providerName,
                        std::string targetServiceName,
                        ConflictKeyResolver conflictKeyResolver,
                        std::shared_ptr<SharedExecutionLeaseState> sharedState,
                        std::shared_ptr<const detail::ConflictLeasePolicy> conflictPolicy);

  std::string
  handle(const ExecutionLeaseRequestContext& context,
         const std::string& payload,
         uint64_t nowMs);

  ndn_service_framework::ProviderExecutionLeaseTable&
  table() noexcept;

private:
  static LeaseOperationResponse
  fromCore(LeaseOperation operation,
           const ndn_service_framework::ExecutionLeaseResult& result);

private:
  std::string m_providerName;
  std::string m_targetServiceName;
  ConflictKeyResolver m_conflictKeyResolver;
  std::shared_ptr<SharedExecutionLeaseState> m_sharedState;
  std::shared_ptr<const detail::ConflictLeasePolicy> m_conflictPolicy;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_EXECUTION_LEASE_SERVICE_HPP
