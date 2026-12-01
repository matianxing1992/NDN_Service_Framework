#include "ndnsf-distributed-repo/RepoClient.hpp"

#include "ndnsf-distributed-repo/repo-client-compat.hpp"

#include "ndnsf-distributed-repo/repo-store-api.hpp"

#include "ndnsf-distributed-repo/ArtifactRepositoryApi.hpp"
#include "ndnsf-distributed-repo/RepoNode.hpp"
#include "face-data-reference-fetcher.hpp"
#include "owned-manifest-query.hpp"
#include "owner-claim-query.hpp"

#include "ndn-service-framework/LocalServiceRegistry.hpp"
#include "ndn-service-framework/ProducerDataNaming.hpp"
#include "ndn-service-framework/TimelineTrace.hpp"
#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>

#include <ndn-cxx/data.hpp>
#include <ndn-cxx/encoding/block.hpp>
#include <ndn-cxx/face.hpp>
#include <ndn-cxx/util/segmenter.hpp>
#include <ndn-cxx/util/sha256.hpp>
#include <ndn-cxx/util/scope.hpp>

#include <boost/asio/post.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace ndnsf_distributed_repo {

namespace {

class TargetedReplyFailure : public std::runtime_error
{
public:
  TargetedReplyFailure(const std::string& message, bool deadlineExpired)
    : std::runtime_error(message)
    , deadlineExpired(deadlineExpired)
  {
  }

  const bool deadlineExpired;
};

/** Send one request to a known Provider and wait for its response.
 *
 * The packet-set publication and owner operations both use this path. */
std::vector<uint8_t>
requestTargetedReply(ndn_service_framework::ServiceUser& user,
                     const ndn::Name& providerIdentity,
                     const ndn::Name& serviceName,
                     const std::vector<uint8_t>& payload,
                     int timeoutMs,
                     const std::function<void()>& requireCurrent,
                     const char* timeoutError = nullptr,
                     const char* failurePrefix = "");

struct BoundUserFace
{
  ndn::Face* face = nullptr;
  std::shared_ptr<void> lease;
  std::shared_ptr<void> operationLifetime;
};

BoundUserFace
bindUserFace(ndn_service_framework::ServiceUser& user,
             std::chrono::steady_clock::time_point deadline,
             std::shared_ptr<ndn_service_framework::ServiceUser> owner = {},
             std::shared_ptr<void> operationLifetime = {},
             const std::function<void()>& requireCurrent = {})
{
  struct Binding
  {
    std::mutex mutex;
    std::condition_variable condition;
    ndn::Face* face = nullptr;
    std::shared_ptr<void> operationLifetime;
  };
  const auto binding = std::make_shared<Binding>();
  auto lease = user.postToIoWithFace(
    [binding, owner = std::move(owner), operationLifetime] (ndn::Face& face) {
    {
      std::lock_guard<std::mutex> lock(binding->mutex);
      binding->face = &face;
      binding->operationLifetime = operationLifetime;
    }
    binding->condition.notify_all();
  });
  std::unique_lock<std::mutex> lock(binding->mutex);
  while (binding->face == nullptr) {
    if (requireCurrent)
      requireCurrent();
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
      throw std::runtime_error("repo-original-packet-set-face-deadline");
    binding->condition.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(25)));
  }
  return {binding->face, std::move(lease), std::move(binding->operationLifetime)};
}

std::string
toLowerHex(std::string value)
{
  std::transform(value.begin(), value.end(), value.begin(), [] (unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

void
validateUserStorageClientTarget(const RepoArtifactTarget& target, int timeoutMs)
{
  if (timeoutMs <= 0) throw std::invalid_argument("repo-user-storage-invalid: timeout");
  for (const auto* value : {&target.repoNode, &target.providerIdentity, &target.servicePrefix}) {
    if (value->empty() || value->size() > 4096 || value->front() != '/')
      throw std::invalid_argument("repo-user-storage-invalid: target");
    const ndn::Name name(*value);
    if (name.empty() || name.toUri(ndn::name::UriFormat::ALTERNATE) != *value)
      throw std::invalid_argument("repo-user-storage-invalid: target");
  }
}

bool
sameUserStorageClaim(const RepoUserStorageClaim& a, const RepoUserStorageClaim& b)
{
  return a.repoNode == b.repoNode && a.ownerIdentity == b.ownerIdentity &&
    a.grantId == b.grantId && a.ownerEpoch == b.ownerEpoch &&
    a.object.objectName == b.object.objectName && a.object.wireSha256 == b.object.wireSha256 &&
    a.object.generation == b.object.generation &&
    a.object.payloadWireBytes == b.object.payloadWireBytes &&
    a.object.manifestBytes == b.object.manifestBytes && a.state == b.state &&
    a.cleanupId == b.cleanupId && a.committedAtMs == b.committedAtMs &&
    a.deletedAtMs == b.deletedAtMs;
}

void
requireCommittedOwnerClaim(const RepoUserStorageClaim& claim,
                          std::chrono::steady_clock::time_point deadline)
{
  if (claim.state != RepoUserStorageClaimState::COMMITTED ||
      claim.grantId.empty() || claim.ownerEpoch == 0 ||
      claim.object.manifestBytes == 0 || claim.object.payloadWireBytes == 0) {
    throw std::runtime_error("repo-user-storage-claim-not-currently-committed");
  }
  if (std::chrono::steady_clock::now() >= deadline) {
    throw std::runtime_error("repo-user-storage-claim-deadline");
  }
}

struct OwnerClaimManifest
{
  std::string digest;
  std::string header;
};

std::vector<uint8_t>
requestRepoProvider(ndn_service_framework::ServiceUser& user,
  const ndn::Name& providerIdentity, const ndn::Name& serviceName,
  const std::vector<uint8_t>& payload, int ackCollectionTimeMs, int timeoutMs,
  std::shared_ptr<std::atomic<bool>> requestMayHaveBeenEmitted,
  const std::function<void()>& requireCurrent, bool targeted);

std::optional<RepoUserStorageClaim>
findExactCurrentUserStorageClaim(ndn_service_framework::ServiceUser& owner,
  const RepoArtifactTarget& target, const std::string& objectName,
  const RepoUserStoragePacketSetFetchLimits& limits, int timeoutMs,
  std::chrono::steady_clock::time_point deadline, uint64_t& listingWireBytes,
  const std::function<void()>& requireCurrent, OwnerClaimManifest* manifest = nullptr)
{
  const auto service = makeRepoServiceName(ndn::Name(target.servicePrefix), "USER_STORAGE_LIST");
  const auto query = toBytes(detail::encodeExactOwnerClaimQuery(objectName, manifest != nullptr));
  std::vector<uint8_t> response;
  try {
    response = requestRepoProvider(owner, ndn::Name(target.providerIdentity), service,
      query, limits.ackCollectionTimeMs, timeoutMs, {}, requireCurrent,
      limits.targetedExactOwnerClaims);
  }
  catch (const std::runtime_error& error) {
    // Older Providers reject the two-field selector before executing a list.
    if (std::string_view(error.what()) == "artifact-json-invalid: object keys do not match schema") {
      return std::nullopt;
    }
    throw;
  }
  const auto wire = toString(response);
  const auto boundary = manifest ? wire.find('\n') : std::string::npos;
  const auto claimWire = wire.substr(0, boundary);
  if (claimWire.size() > limits.maxListingWireBytes - listingWireBytes) {
    throw std::runtime_error("repo-user-storage-list-byte-budget-exceeded");
  }
  listingWireBytes += claimWire.size();
  auto reply = RepoUserStorageListReply::fromJson(claimWire);
  const auto ownerName = owner.getName().toUri(ndn::name::UriFormat::ALTERNATE);
  if (reply.toJson() != claimWire || reply.repoNode != target.repoNode ||
      reply.ownerIdentity != ownerName || !reply.nextAfterObjectName.empty() ||
      reply.objects.size() > 1) {
    throw std::runtime_error("repo-user-storage-list-page-invalid");
  }
  if (reply.objects.empty()) {
    throw std::runtime_error("repo-user-storage-current-claim-not-found-within-bounds");
  }
  auto& claim = reply.objects.front();
  if (claim.object.objectName != objectName) {
    throw std::runtime_error("repo-user-storage-list-order-or-scope-invalid");
  }
  validateRepoUserStorageObject(claim.object);
  requireCommittedOwnerClaim(claim, deadline);
  if (manifest) {
    if (boundary == std::string::npos || wire.size() - boundary <= 66 ||
        wire[boundary + 65] != '\n' || wire.size() - boundary - 66 > limits.maxManifestWireBytes) {
      throw std::runtime_error("repo-user-storage-manifest-header-framing");
    }
    manifest->digest = wire.substr(boundary + 1, 64);
    manifest->header = wire.substr(boundary + 66);
  }
  return std::move(claim);
}

RepoUserStorageClaim
findCurrentUserStorageClaim(ndn_service_framework::ServiceUser& owner,
  const RepoArtifactTarget& target, const std::string& objectName,
  const RepoUserStoragePacketSetFetchLimits& limits,
  std::chrono::steady_clock::time_point deadline, uint64_t& listingWireBytes)
{
  const auto ownerIdentity = owner.getName().toUri(ndn::name::UriFormat::ALTERNATE);
  const auto provider = ndn::Name(target.providerIdentity);
  const auto listService = makeRepoServiceName(ndn::Name(target.servicePrefix), "USER_STORAGE_LIST");
  const auto remainingTimeoutMs = [&] {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now()).count();
    if (remaining <= limits.ackCollectionTimeMs)
      throw std::runtime_error("repo-user-storage-claim-deadline");
    return static_cast<int>(std::min<int64_t>(remaining, std::numeric_limits<int>::max()));
  };
  std::string cursor;
  uint64_t scannedObjects = 0;
  for (uint32_t pageIndex = 0; pageIndex < limits.maxListingPagesPerScan; ++pageIndex) {
    RepoUserStorageListRequest request;
    request.afterObjectName = cursor;
    request.limit = limits.listingPageSize;
    const auto response = RepoClientCompat::requestSelectedService(owner, provider, listService,
      toBytes(request.toJson()), limits.ackCollectionTimeMs,
      remainingTimeoutMs());
    if (response.size() > limits.maxListingWireBytes - listingWireBytes)
      throw std::runtime_error("repo-user-storage-list-byte-budget-exceeded");
    listingWireBytes += response.size();
    const auto responseText = toString(response);
    auto reply = RepoUserStorageListReply::fromJson(responseText);
    reply.validateExpected(target, ownerIdentity, request);
    if (reply.toJson() != responseText || reply.objects.size() > request.limit ||
        reply.objects.size() > limits.maxListedObjectsPerScan - scannedObjects) {
      throw std::runtime_error("repo-user-storage-list-page-invalid");
    }
    scannedObjects += reply.objects.size();

    std::string previousName = cursor;
    std::optional<RepoUserStorageClaim> match;
    bool passedTarget = false;
    for (const auto& claim : reply.objects) {
      validateRepoUserStorageObject(claim.object);
      if (claim.repoNode != target.repoNode || claim.ownerIdentity != ownerIdentity ||
          claim.object.objectName <= previousName) {
        throw std::runtime_error("repo-user-storage-list-order-or-scope-invalid");
      }
      previousName = claim.object.objectName;
      if (claim.object.objectName == objectName) match = claim;
      else if (claim.object.objectName > objectName) passedTarget = true;
    }
    if (match) {
      requireCommittedOwnerClaim(*match, deadline);
      return *match;
    }
    if (passedTarget) break;
    if (reply.nextAfterObjectName.empty()) break;
    if (reply.objects.empty() || reply.nextAfterObjectName != previousName ||
        reply.nextAfterObjectName <= cursor) {
      throw std::runtime_error("repo-user-storage-list-cursor-invalid");
    }
    cursor = reply.nextAfterObjectName;
  }
  throw std::runtime_error("repo-user-storage-current-claim-not-found-within-bounds");
}

template<typename Validator>
ndn_service_framework::ServiceUser::ResponseHandler
checkedUserStorageResponse(Validator validate,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return [validate = std::move(validate), onResponse = std::move(onResponse)](
    const ndn_service_framework::ResponseMessage& response) {
    if (!onResponse) return;
    if (!response.getStatus()) { onResponse(response); return; }
    std::optional<ndn_service_framework::ResponseMessage> invalid;
    try {
      const auto payload = response.getPayload();
      validate(std::string(payload.begin(), payload.end()));
    }
    catch (const std::exception& e) {
      invalid.emplace();
      invalid->setStatus(false);
      invalid->setErrorInfo(e.what());
      ndn::Buffer payload(reinterpret_cast<const uint8_t*>(e.what()), std::strlen(e.what()));
      invalid->setPayload(payload, payload.size());
    }
    // A user callback exception must not be treated as validation failure or
    // cause the callback to run a second time.
    onResponse(invalid ? *invalid : response);
  };
}
} // namespace

ndn::Name
RepoClientCompat::requestUserStorageGrant(ndn_service_framework::ServiceUser& user,
  const RepoArtifactTarget& target, const RepoUserStorageGrantRequest& request,
  int timeoutMs, ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  validateUserStorageClientTarget(target, timeoutMs);
  const auto payload = toBytes(request.toJson());
  const auto owner = user.getName().toUri(ndn::name::UriFormat::ALTERNATE);
  auto checked = checkedUserStorageResponse([target, owner, request](const std::string& wire) {
    RepoUserStorageGrantReply::fromJson(wire).validateExpected(target, owner, request);
  }, std::move(onResponse));
  return user.RequestService(std::vector<ndn::Name>{ndn::Name(target.providerIdentity)},
    makeRepoServiceName(ndn::Name(target.servicePrefix), "USER_STORAGE_GRANT"),
    RepoClientCompat::makeRequest(payload), timeoutMs, std::move(onTimeout), std::move(checked),
    ndn_service_framework::tlv::FirstResponding);
}

ndn::Name
RepoClientCompat::requestUserStorageList(ndn_service_framework::ServiceUser& user,
  const RepoArtifactTarget& target, const RepoUserStorageListRequest& request,
  int timeoutMs, ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  validateUserStorageClientTarget(target, timeoutMs);
  const auto payload = toBytes(request.toJson());
  const auto owner = user.getName().toUri(ndn::name::UriFormat::ALTERNATE);
  auto checked = checkedUserStorageResponse([target, owner, request](const std::string& wire) {
    RepoUserStorageListReply::fromJson(wire).validateExpected(target, owner, request);
  }, std::move(onResponse));
  return user.RequestService(std::vector<ndn::Name>{ndn::Name(target.providerIdentity)},
    makeRepoServiceName(ndn::Name(target.servicePrefix), "USER_STORAGE_LIST"),
    RepoClientCompat::makeRequest(payload), timeoutMs, std::move(onTimeout), std::move(checked),
    ndn_service_framework::tlv::FirstResponding);
}

ndn::Name
RepoClientCompat::requestUserStorageDelete(ndn_service_framework::ServiceUser& user,
  const RepoArtifactTarget& target, const RepoUserStorageDeleteRequest& request,
  int timeoutMs, ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  validateUserStorageClientTarget(target, timeoutMs);
  const auto payload = toBytes(request.toJson());
  const auto owner = user.getName().toUri(ndn::name::UriFormat::ALTERNATE);
  auto checked = checkedUserStorageResponse([target, owner, request](const std::string& wire) {
    RepoUserStorageDeleteReply::fromJson(wire).validateExpected(target, owner, request);
  }, std::move(onResponse));
  return user.RequestService(std::vector<ndn::Name>{ndn::Name(target.providerIdentity)},
    makeRepoServiceName(ndn::Name(target.servicePrefix), "USER_STORAGE_DELETE"),
    RepoClientCompat::makeRequest(payload), timeoutMs, std::move(onTimeout), std::move(checked),
    ndn_service_framework::tlv::FirstResponding);
}

ndn::Name
RepoClientCompat::requestUserStorageUsage(ndn_service_framework::ServiceUser& user,
  const RepoArtifactTarget& target, const RepoUserStorageUsageRequest& request,
  int timeoutMs, ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  validateUserStorageClientTarget(target, timeoutMs);
  const auto payload = toBytes(request.toJson());
  const auto owner = user.getName().toUri(ndn::name::UriFormat::ALTERNATE);
  auto checked = checkedUserStorageResponse([target, owner](const std::string& wire) {
    RepoUserStorageUsageReply::fromJson(wire).validateExpected(target, owner);
  }, std::move(onResponse));
  return user.RequestService(std::vector<ndn::Name>{ndn::Name(target.providerIdentity)},
    makeRepoServiceName(ndn::Name(target.servicePrefix), "USER_STORAGE_USAGE"),
    RepoClientCompat::makeRequest(payload), timeoutMs, std::move(onTimeout), std::move(checked),
    ndn_service_framework::tlv::FirstResponding);
}

std::vector<uint8_t>
RepoClientCompat::fetchOriginalDataPacket(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& dataName,
  const std::string& expectedWireSha256,
  const std::vector<OriginalDataReplica>& replicas,
  const std::function<bool(const ndn::Data&)>& verifyProducerSignature,
  int timeoutMs)
{
  if (dataName.empty() || expectedWireSha256.size() != 64 || replicas.empty() ||
      !verifyProducerSignature || timeoutMs <= 0) {
    throw std::invalid_argument("repo-original-data-request-invalid");
  }
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs);
  std::set<std::string> visitedProviders;
  std::string lastError = "no committed, current Repo location";
  for (size_t index = 0; index < replicas.size(); ++index) {
    const auto& replica = replicas[index];
    if (replica.repoNode.empty() || replica.providerIdentity.empty() ||
        replica.servicePrefix.empty() ||
        !visitedProviders.insert(replica.providerIdentity.toUri()).second) {
      continue;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now()).count();
    if (remaining < 3000) break;
    const auto candidateBudget = remaining / static_cast<int64_t>(replicas.size() - index);
    if (candidateBudget < 3000) break;
    const auto candidateDeadline = std::chrono::steady_clock::now() +
                                   std::chrono::milliseconds(candidateBudget);
    const RepoDataPacketQuery query{1, dataName.toUri(ndn::name::UriFormat::CANONICAL), expectedWireSha256};
    const auto request = toBytes(query.toJson());
    bool originalInterestExpressed = false;
    try {
      const int probeBudget = static_cast<int>(candidateBudget / 3);
      const int ackBudget = std::max(1, std::min(250, probeBudget / 4));
      const auto receiptWire = RepoClientCompat::requestSelectedService(
        user, replica.providerIdentity,
        makeRepoServiceName(replica.servicePrefix, "DATA_RECEIPT"),
        request, ackBudget, probeBudget);
      const auto receipt = RepoWriteReceipt::dataPacketFromJson(toString(receiptWire));
      if (receipt.objectName != query.dataName ||
          receipt.digest != query.expectedWireSha256 ||
          receipt.repoNode != replica.repoNode ||
          receipt.providerIdentity != replica.providerIdentity.toUri()) {
        throw std::runtime_error("repo-original-data-receipt-mismatch");
      }
      const auto locationWire = RepoClientCompat::requestSelectedService(
        user, replica.providerIdentity,
        makeRepoServiceName(replica.servicePrefix, "DATA_LOCATION"),
        request, ackBudget, probeBudget);
      const auto location = RepoDataPacketLocation::fromJson(toString(locationWire));
      const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
      if (location.receiptId != receipt.operationId ||
          location.repoNode != receipt.repoNode ||
          location.providerIdentity != receipt.providerIdentity ||
          location.dataName != query.dataName ||
          location.wireSha256 != query.expectedWireSha256 ||
          location.state != "PRESENT" ||
          location.forwardingHint != receipt.providerIdentity ||
          location.observedAtMs > static_cast<uint64_t>(nowMs + 5000) ||
          location.expiresAtMs <= static_cast<uint64_t>(nowMs)) {
        throw std::runtime_error("repo-original-data-location-not-current");
      }

      ndn::Face face;
      ndn::Interest interest(dataName);
      interest.setCanBePrefix(false);
      interest.setMustBeFresh(true);
      interest.setForwardingHint({replica.providerIdentity});
      const auto fetchRemaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        candidateDeadline - std::chrono::steady_clock::now()).count();
      if (fetchRemaining <= 0) throw std::runtime_error("repo-original-data-deadline");
      interest.setInterestLifetime(ndn::time::milliseconds(fetchRemaining));
      bool done = false;
      std::vector<uint8_t> wire;
      std::string fetchError;
      auto pending = face.expressInterest(
        interest,
        [&] (const ndn::Interest&, const ndn::Data& data) {
          if (data.getName() != dataName) {
            fetchError = "repo-original-data-name-mismatch";
          }
          else {
            const auto& block = data.wireEncode();
            wire.assign(block.begin(), block.end());
          }
          done = true;
        },
        [&] (const ndn::Interest&, const ndn::lp::Nack&) {
          fetchError = "repo-original-data-nack";
          done = true;
        },
        [&] (const ndn::Interest&) {
          fetchError = "repo-original-data-timeout";
          done = true;
        });
      originalInterestExpressed = true;
      while (!done && std::chrono::steady_clock::now() < candidateDeadline) {
        face.processEvents(ndn::time::milliseconds(25));
        face.getIoContext().restart();
      }
      if (!done || !fetchError.empty()) {
        throw std::runtime_error(fetchError.empty() ?
          "repo-original-data-deadline" : fetchError);
      }
      if (wire.size() != receipt.persistedBytes ||
          sha256Hex(wire) != expectedWireSha256) {
        throw std::runtime_error("repo-original-data-wire-mismatch");
      }
      ndn::Block block(ndn::span<const uint8_t>(wire.data(), wire.size()));
      block.parse();
      const ndn::Data data(block);
      if (data.getName() != dataName || !verifyProducerSignature(data)) {
        throw std::runtime_error("repo-original-data-producer-signature-invalid");
      }
      return wire;
    }
    catch (const std::exception& error) {
      lastError = error.what();
      if (originalInterestExpressed) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now()).count();
        if (remaining > 1500) {
          try {
            const int recheckBudget = static_cast<int>(std::min<int64_t>(3000, remaining / 3));
            (void)RepoDataPacketLocation::fromJson(toString(RepoClientCompat::requestSelectedService(
              user, replica.providerIdentity,
              makeRepoServiceName(replica.servicePrefix, "DATA_LOCATION"),
              request, std::min(250, recheckBudget / 4), recheckBudget)));
          }
          catch (const std::exception&) {
            // A failed recheck cannot make the old location usable; continue
            // with a distinct candidate under the original deadline.
          }
        }
      }
    }
  }
  throw std::runtime_error("repo-original-data-unavailable: " + lastError);
}

std::vector<uint8_t>
RepoClientCompat::fetchOriginalDataPacketFromUserStorage(
  ndn_service_framework::ServiceUser& user,
  const RepoArtifactTarget& target,
  const ndn::Name& dataName,
  uint64_t expectedWireBytes,
  const std::function<bool(const ndn::Data&)>& verifyProducerSignature,
  int timeoutMs)
{
  validateUserStorageClientTarget(target, timeoutMs);
  if (dataName.empty() || expectedWireBytes == 0 ||
      expectedWireBytes > ndn::MAX_NDN_PACKET_SIZE ||
      !verifyProducerSignature) {
    throw std::invalid_argument("repo-user-storage-packet-request-invalid");
  }
  if (user.isOnIoThread()) {
    throw std::logic_error(
      "repo-user-storage-packet-request-on-io-thread: blocking packet fetch cannot run on the Face I/O thread");
  }

  struct FetchState
  {
    std::mutex mutex;
    std::condition_variable condition;
    bool done = false;
    std::string error;
    std::vector<uint8_t> wire;
    std::optional<ndn::PendingInterestHandle> pending;
    std::shared_ptr<void> faceOperationLease;
  };

  const auto state = std::make_shared<FetchState>();
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs);
  ndn::Interest interest(dataName);
  interest.setCanBePrefix(false);
  interest.setMustBeFresh(true);
  interest.setForwardingHint({ndn::Name(target.providerIdentity)});
  interest.setInterestLifetime(ndn::time::milliseconds(timeoutMs));

  const auto finish = [state, deadline] (std::string error, std::vector<uint8_t> wire) {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->done) return;
      if (std::chrono::steady_clock::now() >= deadline) {
        error = "repo-user-storage-packet-deadline";
        wire.clear();
      }
      state->error = std::move(error);
      state->wire = std::move(wire);
      state->pending.reset();
      state->done = true;
    }
    state->condition.notify_all();
  };

  auto lease = user.postToIoWithFace(
    [state, interest = std::move(interest), dataName, expectedWireBytes, finish, deadline]
    (ndn::Face& face) mutable {
      std::unique_lock<std::mutex> lock(state->mutex);
      if (state->done) return;
      if (std::chrono::steady_clock::now() >= deadline) {
        lock.unlock();
        finish("repo-user-storage-packet-deadline", {});
        return;
      }
      try {
        state->pending.emplace(face.expressInterest(
          interest,
          [dataName, expectedWireBytes, finish] (const ndn::Interest&, const ndn::Data& data) {
            if (data.getName() != dataName) {
              finish("repo-user-storage-packet-name-mismatch", {});
              return;
            }
            const auto& block = data.wireEncode();
            if (block.size() != expectedWireBytes) {
              finish("repo-user-storage-packet-size-mismatch", {});
              return;
            }
            finish({}, std::vector<uint8_t>(block.begin(), block.end()));
          },
          [finish] (const ndn::Interest&, const ndn::lp::Nack&) {
            finish("repo-user-storage-packet-nack", {});
          },
          [finish] (const ndn::Interest&) {
            finish("repo-user-storage-packet-timeout", {});
          }));
      }
      catch (const std::exception& e) {
        lock.unlock();
        finish(std::string("repo-user-storage-packet-express-failed: ") + e.what(), {});
      }
      catch (...) {
        lock.unlock();
        finish("repo-user-storage-packet-express-failed", {});
      }
    });
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->faceOperationLease = std::move(lease);
  }

  std::vector<uint8_t> wire;
  std::string fetchError;
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    if (!state->condition.wait_until(lock, deadline, [&] { return state->done; })) {
      state->done = true;
      state->error = "repo-user-storage-packet-deadline";
      user.postToIo([state] {
        std::lock_guard<std::mutex> guard(state->mutex);
        if (state->pending) {
          state->pending->cancel();
          state->pending.reset();
        }
      });
    }
    fetchError = state->error;
    wire = std::move(state->wire);
  }
  if (!fetchError.empty()) {
    throw std::runtime_error(fetchError);
  }
  if (wire.size() != expectedWireBytes) {
    throw std::runtime_error("repo-user-storage-packet-size-mismatch");
  }

  ndn::Block block(ndn::span<const uint8_t>(wire.data(), wire.size()));
  block.parse();
  const ndn::Data data(block);
  if (data.getName() != dataName || !verifyProducerSignature(data)) {
    throw std::runtime_error("repo-user-storage-packet-producer-signature-invalid");
  }
  if (std::chrono::steady_clock::now() >= deadline)
    throw std::runtime_error("repo-user-storage-packet-deadline");
  return wire;
}

std::vector<std::vector<uint8_t>>
RepoClientCompat::fetchOriginalDataPacketSet(
  ndn_service_framework::ServiceUser& user, const RepoDataReference& reference,
  const std::function<bool(const ndn::Data&)>& verifyProducerSignature, int timeoutMs,
  RepoUserStoragePacketSetFetchLimits limits, const std::function<void()>& requireCurrent,
  const std::optional<ndn_service_framework::SegmentManifestScope>& segmentManifest,
  std::shared_ptr<const ndn_service_framework::SegmentManifestVerifier>* admittedProof)
{
  if (user.isOnIoThread())
    throw std::logic_error("repo-original-packet-set-on-io-thread");
  reference.validateExactPacketSet();
  const auto* metadata = reference.packetSetMetadata ? &*reference.packetSetMetadata : nullptr;
  if ((!segmentManifest && (!verifyProducerSignature || !metadata)) || timeoutMs <= 0 ||
      (limits.manifestFetchWindow != 0 && !segmentManifest) ||
      limits.manifestFetchWindow > detail::MAX_NAMED_PACKET_COUNT ||
      limits.maxPacketCount == 0 || limits.maxPacketCount > 65536 ||
      limits.maxPacketWireBytes == 0 || limits.maxPacketWireBytes > REPO_USER_STORAGE_OBJECT_MAX_BYTES ||
      reference.expectedSize > limits.maxPacketWireBytes ||
      (metadata && metadata->packetNames.size() > limits.maxPacketCount))
    throw std::invalid_argument("repo-original-packet-set-budget-invalid");
  if (metadata) {
    if (metadata->packetOffsets.size() != metadata->packetNames.size() + 1 ||
        metadata->packetOffsets.front() != 0 || metadata->packetOffsets.back() != reference.expectedSize)
      throw std::invalid_argument("repo-original-packet-set-offsets-invalid");
    for (size_t i = 0; i < metadata->packetNames.size(); ++i) {
      if (metadata->packetOffsets[i + 1] <= metadata->packetOffsets[i] ||
          metadata->packetOffsets[i + 1] - metadata->packetOffsets[i] > ndn::MAX_NDN_PACKET_SIZE)
        throw std::invalid_argument("repo-original-packet-set-offsets-invalid");
    }
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  const auto current = [requireCurrent, deadline] {
    if (requireCurrent) requireCurrent();
    if (std::chrono::steady_clock::now() >= deadline)
      throw std::runtime_error("repo-original-packet-set-deadline");
  };
  current();
  auto binding = bindUserFace(user, deadline, {}, {}, requireCurrent);
  current();
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
    deadline - std::chrono::steady_clock::now());
  if (remaining <= std::chrono::milliseconds::zero())
    throw std::runtime_error("repo-original-packet-set-deadline");
  detail::FaceDataReferenceFetcher fetcher(*binding.face, remaining, remaining,
                                           limits.manifestFetchWindow, std::move(binding.lease));
  std::shared_ptr<detail::DataReferencePacketSource> spool;
  std::shared_ptr<const ndn_service_framework::SegmentManifestVerifier> manifestProof;
  if (segmentManifest) {
    auto admitted = fetcher.fetchManifest(reference, *segmentManifest, deadline,
      [&user](const auto& wire, const auto& scope, auto expires) {
        return user.validateManifestRootUntil(wire, scope, expires);
      }, current, limits.maxPacketCount, {}, true);
    spool = std::move(admitted.packets);
    manifestProof = std::move(admitted.proof);
  }
  else {
    spool = fetcher(reference);
  }
  current();
  if ((metadata && spool->packetCount() != metadata->packetNames.size()) ||
      spool->totalWireBytes() != reference.expectedSize)
    throw std::runtime_error("repo-original-packet-set-size-mismatch");
  std::vector<std::vector<uint8_t>> wires;
  wires.reserve(spool->packetCount());
  ndn::util::Sha256 digest;
  for (size_t i = 0; i < spool->packetCount(); ++i) {
    current();
    auto wire = detail::takeFetchedPacket(*spool, i);
    if (metadata && wire.size() != metadata->packetOffsets[i + 1] - metadata->packetOffsets[i])
      throw std::runtime_error("repo-original-packet-set-packet-size-mismatch");
    digest.update(ndn::span<const uint8_t>(wire.data(), wire.size()));
    wires.push_back(std::move(wire));
  }
  if (toLowerHex(digest.toString()) != reference.expectedSha256)
    throw std::runtime_error("repo-original-packet-set-ordered-digest-mismatch");
  if (manifestProof && !manifestProof->isCurrent())
    throw std::runtime_error("repo-manifest-root-trust-expired");
  if (!segmentManifest) {
    // Certificate packets may appear last in the immutable wire order.
    for (const bool certificates : {true, false}) {
      for (const auto& wire : wires) {
        current();
        ndn::Block block(ndn::span<const uint8_t>(wire.data(), wire.size()));
        block.parse();
        const ndn::Data data(block);
        if (ndn::security::Certificate::isValidName(data.getName()) == certificates &&
            !verifyProducerSignature(data))
          throw std::runtime_error("repo-original-packet-set-producer-signature-invalid");
      }
    }
  }
  current();
  if (admittedProof) {
    *admittedProof = std::move(manifestProof);
  }
  return wires;
}

std::vector<std::vector<uint8_t>>
RepoClientCompat::fetchOriginalDataPackets(
  std::shared_ptr<ndn_service_framework::ServiceUser> user, const RepoArtifactTarget& target,
  const std::vector<ndn::Name>& names, uint64_t maxWireBytes,
  const std::function<bool(const ndn::Data&)>& verifyPacket, int timeoutMs,
  const std::function<void()>& requireCurrent, std::shared_ptr<void> operationLifetime)
{
  validateUserStorageClientTarget(target, timeoutMs);
  if (!user || !verifyPacket || names.empty() || names.size() > detail::MAX_NAMED_PACKET_COUNT ||
      maxWireBytes < names.size() || maxWireBytes > detail::MAX_NAMED_PACKET_WIRE_BYTES)
    throw std::invalid_argument("repo-original-named-packet-request-invalid");
  if (user->isOnIoThread())
    throw std::logic_error("repo-original-packet-fetch-on-face-thread");
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  const auto current = [&] {
    if (requireCurrent)
      requireCurrent();
    if (std::chrono::steady_clock::now() >= deadline)
      throw std::runtime_error("repo-original-packet-fetch-deadline");
  };
  current();
  auto binding = bindUserFace(*user, deadline, user, operationLifetime, requireCurrent);
  struct Lifetime
  {
    std::shared_ptr<ndn_service_framework::ServiceUser> user;
    std::shared_ptr<void> lease;
    std::shared_ptr<void> operationLifetime;
  };
  const auto lifetime = std::make_shared<Lifetime>(
    Lifetime{user, std::move(binding.lease), std::move(binding.operationLifetime)});
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
    deadline - std::chrono::steady_clock::now());
  current();
  detail::FaceDataReferenceFetcher fetcher(*binding.face, remaining, remaining, 0, lifetime);
  const auto spool = fetcher.fetchNamed(names, maxWireBytes, ndn::Name(target.providerIdentity),
    [requireCurrent, deadline] {
      if (requireCurrent)
        requireCurrent();
      if (std::chrono::steady_clock::now() >= deadline)
        throw std::runtime_error("repo-original-packet-fetch-deadline");
    });
  current();
  std::vector<std::vector<uint8_t>> wires;
  wires.reserve(names.size());
  for (std::size_t i = 0; i < names.size(); ++i) {
    current();
    auto wire = spool->readPacket(i);
    const ndn::Data packet{ndn::Block(ndn::span<const uint8_t>(wire))};
    if (packet.getName() != names[i] || !verifyPacket(packet))
      throw std::runtime_error("repo-original-packet-verification-failed");
    wires.push_back(std::move(wire));
  }
  current();
  return wires;
}

VerifiedRepoUserStoragePacketSetV1
RepoClient::fetchOriginalDataPacketSetFromUserStorage(
  ndn_service_framework::ServiceUser& owner,
  const RepoArtifactTarget& target,
  const std::string& objectName,
  const std::function<bool(const ndn::Data&)>& verifyProducerSignature,
  int timeoutMs,
  RepoUserStoragePacketSetFetchLimits limits,
  const std::function<void()>& requireCurrent,
  const std::optional<ndn_service_framework::SegmentManifestScope>& segmentManifest)
{
  validateUserStorageClientTarget(target, timeoutMs);
  if (owner.getName().empty() || objectName.empty() || objectName.size() > 4096 ||
      (!segmentManifest && !verifyProducerSignature) || limits.listingPageSize == 0 ||
      limits.listingPageSize > 100 || limits.maxListingPagesPerScan == 0 ||
      limits.maxListingPagesPerScan > 4096 || limits.maxListedObjectsPerScan == 0 ||
      limits.maxListedObjectsPerScan > 1000000 || limits.maxListingWireBytes == 0 ||
      limits.maxListingWireBytes > (64ULL << 20) || limits.maxPacketCount == 0 ||
      (limits.manifestFetchWindow != 0 && !segmentManifest) ||
      (limits.targetedExactOwnerClaims && !segmentManifest) ||
      limits.manifestFetchWindow > detail::MAX_NAMED_PACKET_COUNT ||
      limits.maxPacketCount > 65536 || limits.maxPacketWireBytes == 0 ||
      limits.maxPacketWireBytes > REPO_USER_STORAGE_OBJECT_MAX_BYTES ||
      limits.maxManifestWireBytes == 0 || limits.maxManifestWireBytes > (16ULL << 20) ||
      limits.ackCollectionTimeMs <= 0 || timeoutMs <= limits.ackCollectionTimeMs) {
    throw std::invalid_argument("repo-user-storage-packet-set-request-invalid");
  }
  if (owner.isOnIoThread()) {
    throw std::logic_error(
      "repo-user-storage-packet-set-on-io-thread: blocking packet-set fetch cannot run on the Face I/O thread");
  }
  const ndn::Name expectedObjectName(objectName);
  if (expectedObjectName.empty() ||
      expectedObjectName.toUri(ndn::name::UriFormat::ALTERNATE) != objectName) {
    throw std::invalid_argument("repo-user-storage-packet-set-object-name-invalid");
  }

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs);
  const auto current = [deadline, requireCurrent] {
    if (requireCurrent) requireCurrent();
    if (std::chrono::steady_clock::now() >= deadline)
      throw std::runtime_error("repo-user-storage-packet-set-deadline");
  };
  const auto remainingTimeoutMs = [&] {
    current();
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now()).count();
    if (remaining <= limits.ackCollectionTimeMs)
      throw std::runtime_error("repo-user-storage-packet-set-deadline");
    return static_cast<int>(std::min<int64_t>(remaining, std::numeric_limits<int>::max()));
  };
  const auto provider = ndn::Name(target.providerIdentity);
  const auto servicePrefix = ndn::Name(target.servicePrefix);
  const auto manifestService = makeRepoServiceName(servicePrefix, "MANIFEST");
  uint64_t listingWireBytes = 0;
  bool tryExactClaim = segmentManifest.has_value();

  const auto listClaim = [&] {
    current();
    if (tryExactClaim) {
      if (auto claim = findExactCurrentUserStorageClaim(owner, target, objectName, limits,
            remainingTimeoutMs(), deadline, listingWireBytes, current)) {
        return std::move(*claim);
      }
      tryExactClaim = false;
      current();
    }
    return findCurrentUserStorageClaim(owner, target, objectName, limits, deadline,
                                      listingWireBytes);
  };

  OwnerClaimManifest compact;
  std::optional<RepoUserStorageClaim> compactClaim;
  if (tryExactClaim) {
    compactClaim = findExactCurrentUserStorageClaim(owner, target, objectName, limits,
      remainingTimeoutMs(), deadline, listingWireBytes, current, &compact);
  }
  const auto initialClaim = compactClaim ? *compactClaim : listClaim();
  const bool rebuildIndex = compactClaim.has_value();
  std::string manifestText;
  if (rebuildIndex) {
    manifestText = std::move(compact.header);
    if (initialClaim.object.manifestBytes > limits.maxManifestWireBytes) {
      throw std::runtime_error("repo-user-storage-manifest-size-mismatch");
    }
  }
  else {
    const auto manifestResponse = RepoClientCompat::requestSelectedService(owner, provider,
      manifestService, toBytes(objectName), limits.ackCollectionTimeMs, remainingTimeoutMs());
    if (manifestResponse.empty() || manifestResponse.size() > limits.maxManifestWireBytes ||
        manifestResponse.size() != initialClaim.object.manifestBytes) {
      throw std::runtime_error("repo-user-storage-manifest-size-mismatch");
    }
    manifestText = toString(manifestResponse);
  }
  auto manifest = parseManifestJson(manifestText);
  const auto throwManifestClaimMismatch = [] (const char* field) {
    throw std::runtime_error(
      std::string("repo-user-storage-manifest-claim-mismatch:") + field);
  };
  if (manifest.toJson() != manifestText)
    throwManifestClaimMismatch("noncanonical-json");
  const ndn::Name manifestObjectName(manifest.objectName);
  if (manifestObjectName != expectedObjectName)
    throwManifestClaimMismatch("object-name");
  if (manifest.objectName != manifestObjectName.toUri(ndn::name::UriFormat::CANONICAL) &&
      manifest.objectName != manifestObjectName.toUri(ndn::name::UriFormat::ALTERNATE))
    throwManifestClaimMismatch("object-name-uri-format");
  if (manifest.objectType != "original-packet-set")
    throwManifestClaimMismatch("object-type");
  if (manifest.lifecycleState != "COMMITTED")
    throwManifestClaimMismatch("lifecycle-state");
  if (manifest.generation != initialClaim.object.generation)
    throwManifestClaimMismatch("generation");
  if (manifest.sha256 != initialClaim.object.wireSha256)
    throwManifestClaimMismatch("wire-digest");
  if (manifest.size != initialClaim.object.payloadWireBytes)
    throwManifestClaimMismatch("payload-size");
  if (manifest.size > limits.maxPacketWireBytes)
    throwManifestClaimMismatch("packet-wire-limit");
  if (rebuildIndex) {
    if (!manifest.packetNames.empty() || !manifest.packetOffsets.empty() ||
        manifest.segmentCount == 0 || manifest.segmentCount > limits.maxPacketCount ||
        ndn::Name(manifest.dataPrefix) != segmentManifest->objectPrefix) {
      throwManifestClaimMismatch("compact-index-header");
    }
  }
  else {
    if (manifest.packetNames.empty())
      throwManifestClaimMismatch("empty-packet-names");
    if (manifest.packetNames.size() > limits.maxPacketCount)
      throwManifestClaimMismatch("packet-count-limit");
    if (manifest.packetOffsets.size() != manifest.packetNames.size() + 1)
      throwManifestClaimMismatch("packet-offset-count");
    if (manifest.packetOffsets.front() != 0)
      throwManifestClaimMismatch("first-packet-offset");
    if (manifest.packetOffsets.back() != manifest.size)
      throwManifestClaimMismatch("final-packet-offset");
    if (ndn::Name(manifest.packetNames.front()) != expectedObjectName)
      throwManifestClaimMismatch("root-packet-name");

    std::set<ndn::Name> uniquePacketNames;
    for (const auto& packetNameText : manifest.packetNames) {
      const ndn::Name packetName(packetNameText);
      if (packetName.empty() ||
          (packetName.toUri(ndn::name::UriFormat::CANONICAL) != packetNameText &&
           packetName.toUri(ndn::name::UriFormat::ALTERNATE) != packetNameText) ||
          !uniquePacketNames.insert(packetName).second) {
        throw std::runtime_error("repo-user-storage-manifest-packet-name-invalid");
      }
    }
    for (std::size_t i = 0; i + 1 < manifest.packetOffsets.size(); ++i) {
      if (manifest.packetOffsets[i + 1] <= manifest.packetOffsets[i] ||
          manifest.packetOffsets[i + 1] - manifest.packetOffsets[i] > ndn::MAX_NDN_PACKET_SIZE) {
        throw std::runtime_error("repo-user-storage-manifest-packet-offset-invalid");
      }
    }
  }

  RepoDataReference original;
  original.objectName = objectName;
  original.dataPrefix = manifest.dataPrefix;
  original.expectedSize = manifest.size;
  original.expectedSha256 = manifest.sha256;
  original.forwardingHint = provider.toUri();
  if (!rebuildIndex) {
    original.packetSetMetadata = manifest;
  }
  std::shared_ptr<const ndn_service_framework::SegmentManifestVerifier> manifestProof;
  auto packetWires = RepoClientCompat::fetchOriginalDataPacketSet(owner, original,
    verifyProducerSignature, remainingTimeoutMs(), limits, current, segmentManifest, &manifestProof);

  if (rebuildIndex) {
    if (!manifestProof || packetWires.size() != manifest.segmentCount ||
        packetWires.size() != 1U + manifestProof->pageCount() + manifestProof->sourceCount()) {
      throwManifestClaimMismatch("compact-index-count");
    }
    manifest.packetNames.reserve(packetWires.size());
    manifest.packetOffsets.reserve(packetWires.size() + 1);
    manifest.packetOffsets.push_back(0);
    // fetchManifest has verified names and full wires in root/page/source order.
    // Use that geometry to rebuild the index without parsing the wires again.
    const auto append = [&](std::string name) {
      current();
      const auto wireBytes = packetWires[manifest.packetNames.size()].size();
      manifest.packetNames.push_back(std::move(name));
      manifest.packetOffsets.push_back(manifest.packetOffsets.back() + wireBytes);
    };
    constexpr auto canonical = ndn::name::UriFormat::CANONICAL;
    append(segmentManifest->rootName().toUri(canonical));
    for (uint32_t page = 0; page < manifestProof->pageCount(); ++page) {
      append(segmentManifest->pageName(page).toUri(canonical));
    }
    const auto sourcePrefix = segmentManifest->sourceName(0).getPrefix(-1).toUri(canonical) + '/';
    for (uint32_t segment = 0; segment < manifestProof->sourceCount(); ++segment) {
      if (manifestProof->preservesOriginalPackets()) {
        append(manifestProof->sourceFullName(segment).getPrefix(-1).toUri(canonical));
      }
      else {
        append(sourcePrefix + ndn::name::Component::fromSegment(segment).toUri(canonical));
      }
    }
    const auto reconstructed = manifest.toJson();
    if (reconstructed.size() != initialClaim.object.manifestBytes ||
        sha256Hex(toBytes(reconstructed)) != compact.digest) {
      throwManifestClaimMismatch("compact-index-digest");
    }
  }

  const auto currentClaim = listClaim();
  current();
  if (!sameUserStorageClaim(initialClaim, currentClaim))
    throw std::runtime_error("repo-user-storage-owner-claim-changed-during-fetch");
  if (manifestProof && !manifestProof->isCurrent())
    throw std::runtime_error("repo-manifest-root-trust-expired");

  return VerifiedRepoUserStoragePacketSetV1(target, initialClaim, manifest,
                                             std::move(packetWires));
}

RepoUserStorageClaim
RepoClientCompat::revalidateCurrentUserStorageClaim(
  ndn_service_framework::ServiceUser& owner,
  const RepoArtifactTarget& target,
  const RepoUserStorageClaim& expectedClaim,
  int timeoutMs,
  RepoUserStoragePacketSetFetchLimits limits)
{
  validateUserStorageClientTarget(target, timeoutMs);
  if (owner.getName().empty())
    throw std::invalid_argument("repo-user-storage-claim-revalidation-owner-invalid");
  if (owner.isOnIoThread())
    throw std::logic_error(
      "repo-user-storage-claim-revalidation-on-io-thread: blocking claim recheck cannot run on the Face I/O thread");
  if (limits.listingPageSize == 0 || limits.listingPageSize > 100 ||
      limits.maxListingPagesPerScan == 0 || limits.maxListingPagesPerScan > 4096 ||
      limits.maxListedObjectsPerScan == 0 || limits.maxListedObjectsPerScan > 1000000 ||
      limits.maxListingWireBytes == 0 || limits.maxListingWireBytes > (64ULL << 20) ||
      limits.ackCollectionTimeMs <= 0 || timeoutMs <= limits.ackCollectionTimeMs ||
      expectedClaim.state != RepoUserStorageClaimState::COMMITTED ||
      expectedClaim.repoNode != target.repoNode ||
      expectedClaim.ownerIdentity != owner.getName().toUri(ndn::name::UriFormat::ALTERNATE) ||
      expectedClaim.grantId.empty() || expectedClaim.ownerEpoch == 0 ||
      expectedClaim.object.objectName.empty() || expectedClaim.object.manifestBytes == 0 ||
      expectedClaim.object.payloadWireBytes == 0) {
    throw std::invalid_argument("repo-user-storage-claim-revalidation-request-invalid");
  }
  validateRepoUserStorageObject(expectedClaim.object);

  const auto expectedObjectName = ndn::Name(expectedClaim.object.objectName);
  if (expectedObjectName.empty() ||
      expectedObjectName.toUri(ndn::name::UriFormat::ALTERNATE) != expectedClaim.object.objectName) {
    throw std::invalid_argument("repo-user-storage-claim-revalidation-object-invalid");
  }
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs);
  uint64_t listingWireBytes = 0;
  const auto current = findCurrentUserStorageClaim(owner, target, expectedClaim.object.objectName,
    limits, deadline, listingWireBytes);
  if (!sameUserStorageClaim(expectedClaim, current))
    throw std::runtime_error("repo-user-storage-owner-claim-changed-after-semantic-validation");
  return current;
}

static RepoObjectManifest
commitOriginalPacketPublication(
  ndn_service_framework::ServiceUser& writer, const RepoArtifactTarget& target,
  const RepoUserStorageInsertRequest& request,
  const std::function<std::optional<std::vector<uint8_t>>()>& nextOriginalPacket,
  const std::function<bool(const ndn::Data&)>& verifyProducerSignature,
  int ackCollectionTimeMs, int timeoutMs, const std::function<void()>& requireCurrent,
  const ndn_service_framework::ManifestPublication* prepared,
  std::unique_ptr<ndn_service_framework::ManifestPublication>* preparedOwner = nullptr,
  const std::string* preparedDigest = nullptr,
  const std::shared_ptr<std::atomic<uint64_t>>& retainedWireBytes = {})
{
  validateUserStorageClientTarget(target, timeoutMs);
  if (writer.isOnIoThread())
    throw std::logic_error("repo-original-publication-on-face-thread");
  if ((!nextOriginalPacket && !prepared) ||
      (!request.segmentManifestBinding && !verifyProducerSignature) ||
      ackCollectionTimeMs <= 0 ||
      timeoutMs <= ackCollectionTimeMs || !request.reference.packetSetMetadata ||
      request.reference.expectedSize == 0 ||
      request.reference.expectedSize > REPO_USER_STORAGE_OBJECT_MAX_BYTES)
    throw std::invalid_argument("repo-original-publication-invalid");
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  const auto current = [&] {
    if (requireCurrent) requireCurrent();
    if (std::chrono::steady_clock::now() >= deadline)
      throw std::runtime_error("repo-original-publication-deadline");
  };
  const auto remaining = [&] {
    current();
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now()).count();
    if (milliseconds <= ackCollectionTimeMs)
      throw std::runtime_error("repo-original-publication-deadline");
    return static_cast<int>(milliseconds);
  };
  current();
  using Clock = std::chrono::steady_clock;
  auto stageStarted = Clock::now();
  const bool measurePreparation = [&]() noexcept {
    try {
      return request.segmentManifestBinding && ndn_service_framework::controlTimingEnvEnabled();
    }
    catch (...) {
      return false;
    }
  }();
  Clock::duration faceAdmission{}, rootValidation{}, packetLoop{}, filterInstall{};
  Clock::duration packetDecode{}, packetProof{}, spoolAppend{}, wireDigest{};
  size_t sampledPackets = 0;
  const auto stamp = [](bool enabled) {
    return enabled ? Clock::now() : Clock::time_point{};
  };
  const auto measure = [](Clock::time_point& previous, Clock::duration& elapsed) {
    if (previous != Clock::time_point{}) {
      const auto now = Clock::now();
      elapsed += now - previous;
      previous = now;
    }
  };
  std::size_t insertBytes = 0;
  const auto noteStage = [&](const char* stage) noexcept {
    try {
      if (!ndn_service_framework::controlTimingEnvEnabled()) return;
      const auto finished = std::chrono::steady_clock::now();
      const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        finished - stageStarted).count();
      stageStarted = finished;
      ndn_service_framework::logControlTiming("repo-client", "original-publication",
        ndn::Name(request.reference.objectName), {
          {"operation_id", request.operationId}, {"stage", stage},
          {"insert_request_bytes", std::to_string(insertBytes)},
          {"insert_schema", std::to_string(request.schemaVersion)},
          {"elapsed_ns", std::to_string(elapsed)}});
    }
    catch (...) {
      // Optional timing cannot change commit or cancellation behavior.
    }
  };
  const auto& names = request.reference.packetSetMetadata->packetNames;
  constexpr size_t MAX_PACKET_COUNT = 65536;
  constexpr size_t MAX_PACKET_INDEX_BYTES = 1U << 20;
  if (names.empty() || names.size() > MAX_PACKET_COUNT)
    throw std::invalid_argument("repo-original-publication-packet-budget");
  size_t nameBytes = 0;
  for (const auto& name : names) {
    if (name.empty() || name.size() > 4096 || name.size() > MAX_PACKET_INDEX_BYTES - nameBytes)
      throw std::invalid_argument("repo-original-publication-index-budget");
    nameBytes += name.size();
  }
  const auto encoded = encodeUserStorageInsertRequest(request);
  insertBytes = encoded.size();
  const auto producer = writer.getName();
  const ndn::Name prefix(request.reference.dataPrefix);
  if (producer.empty() || !producer.isPrefixOf(prefix))
    throw std::invalid_argument("repo-original-publication-producer-mismatch");

  const ndn_service_framework::SegmentManifestScope manifestScope{
    producer, prefix, request.segmentManifestBinding.value_or(std::array<uint8_t, 32>{})};

  if (prepared) {
    const auto& scope = prepared->scope();
    if (!request.segmentManifestBinding || scope.producer != producer ||
        scope.objectPrefix != prefix || scope.bindingDigest != *request.segmentManifestBinding ||
        names.size() != prepared->packets().size()) {
      throw std::invalid_argument("repo-original-publication-prepared-scope-or-count-mismatch");
    }
  }

  struct Publication
  {
    ~Publication()
    {
      if (retainedCharge != 0) {
        retained.reset();
        retainedWireBytes->fetch_sub(retainedCharge);
      }
      try {
        ndn_service_framework::logControlTiming("repo-producer", "reply-admission",
          prefix, {{"limit_bytes", std::to_string(replyBudgetBytes)},
                   {"peak_pending_bytes", std::to_string(peakPendingBytes.load())},
                   {"retained_wire_bytes", std::to_string(retainedCharge)},
                   {"drops", std::to_string(admissionDrops.load())}});
      }
      catch (...) {
        // The final reply lease must release even when observation fails.
      }
    }

    std::atomic<bool> stopped{false};
    std::atomic<size_t> pendingBytes{0};
    std::atomic<size_t> peakPendingBytes{0};
    std::atomic<size_t> admissionDrops{0};
    size_t replyBudgetBytes = 0;
    ndn::Name prefix;
    ndn::Name sourcePrefix;
    // One entry per proven source ordinal; root and pages are indexed by name.
    std::vector<size_t> sourcePacketSizes;
    std::unordered_map<ndn::Name, std::pair<size_t, size_t>> index;
    std::shared_ptr<detail::FaceDataReferencePacketSpool> spool;
    std::unique_ptr<ndn_service_framework::ManifestPublication> retained;
    std::shared_ptr<std::atomic<uint64_t>> retainedWireBytes;
    uint64_t retainedCharge = 0;
    std::optional<ndn_service_framework::SegmentManifestVerifier> proof;
    ndn::ScopedInterestFilterHandle filter;
    std::shared_ptr<void> faceLease;
    ndn::Face* face = nullptr;
  };
  struct PacketReplyLease
  {
    std::shared_ptr<Publication> owner;
    size_t bytes = 0;
    ~PacketReplyLease() { owner->pendingBytes.fetch_sub(bytes); }
  };
  auto publication = std::make_shared<Publication>();
  publication->prefix = prefix;
  publication->replyBudgetBytes = request.reference.expectedSize;
  if (request.segmentManifestBinding) {
    publication->sourcePrefix = manifestScope.sourceName(0).getPrefix(-1);
  }
  else {
    publication->index.reserve(names.size());
  }
  auto stop = ndn::make_scope_exit([&] {
    publication->stopped.store(true);
    if (!publication->faceLease) return;
    try {
      writer.postToIo([publication] { publication->filter.cancel(); });
    }
    catch (...) {
      // Scoped cancellation remains the final release path if posting fails.
    }
  });
  auto faceStarted = stamp(measurePreparation);
  auto admitted = std::make_shared<std::promise<void>>();
  auto admissionReady = admitted->get_future();
  publication->faceLease = writer.postToIoWithFace(
    [publication, admitted, deadline](ndn::Face& face) {
      try {
        if (publication->stopped.load() || std::chrono::steady_clock::now() >= deadline)
          throw std::runtime_error("repo-original-publication-admission-deadline");
        publication->face = &face;
        admitted->set_value();
      }
      catch (...) { admitted->set_exception(std::current_exception()); }
    });
  if (admissionReady.wait_until(deadline) != std::future_status::ready)
    throw std::runtime_error("repo-original-publication-admission-deadline");
  admissionReady.get();
  current();
  measure(faceStarted, faceAdmission);
  auto packetLoopStarted = stamp(measurePreparation);
  if (preparedOwner && retainedWireBytes) {
    constexpr uint64_t RETAINED_WIRE_LIMIT = 40ULL << 20;
    uint64_t charge = prepared->packets().capacity() * sizeof(ndn::Data);
    for (const auto& packet : prepared->packets()) {
      const auto capacity = packet.wireEncode().getBuffer()->capacity();
      if (charge > RETAINED_WIRE_LIMIT || capacity > RETAINED_WIRE_LIMIT - charge) {
        charge = RETAINED_WIRE_LIMIT + 1;
        break;
      }
      charge += capacity;
    }
    auto used = retainedWireBytes->load();
    while (charge <= RETAINED_WIRE_LIMIT - used) {
      if (retainedWireBytes->compare_exchange_weak(used, used + charge)) {
        publication->retainedWireBytes = retainedWireBytes;
        publication->retainedCharge = charge;
        break;
      }
    }
  }
  if (publication->retainedCharge == 0) {
    publication->spool = std::make_shared<detail::FaceDataReferencePacketSpool>(
      names.size(), request.reference.expectedSize);
  }
  std::optional<ndn::util::Sha256> digest;
  if (preparedDigest == nullptr) {
    digest.emplace();
  }
  std::vector<uint64_t> offsets{0};
  std::vector<std::string> canonicalNames;
  uint64_t contentBytes = 0;
  if (request.segmentManifestBinding) {
    canonicalNames.reserve(names.size());
  }
  for (size_t i = 0; i < names.size(); ++i) {
    // Sample source packets only. Root validation has its own boundary below.
    constexpr size_t SAMPLE_EVERY = 127;
    const bool sample = measurePreparation && i != 0 && i % SAMPLE_EVERY == 0;
    auto packetStarted = stamp(sample);
    sampledPackets += sample;
    current();
    std::optional<ndn::Data> decoded;
    ndn::Block originalBlock;
    if (!prepared) {
      auto bytes = nextOriginalPacket();
      current();
      if (!bytes || bytes->empty() || bytes->size() > ndn::MAX_NDN_PACKET_SIZE)
        throw std::invalid_argument("repo-original-publication-missing-or-oversized-packet");
      auto buffer = std::make_shared<ndn::Buffer>();
      buffer->swap(*bytes);
      const auto [parsed, block] = ndn::Block::fromBuffer(buffer);
      if (!parsed || block.size() != buffer->size())
        throw std::invalid_argument("repo-original-publication-packet-invalid");
      originalBlock = block;
      decoded.emplace(originalBlock);
    }
    const auto& data = prepared ? prepared->packets()[i] : *decoded;
    const auto& wire = prepared ? data.wireEncode() : originalBlock;
    if (wire.size() == 0 || wire.size() > ndn::MAX_NDN_PACKET_SIZE)
      throw std::invalid_argument("repo-original-publication-missing-or-oversized-packet");
    const ndn::span<const uint8_t> original(wire.data(), wire.size());
    const auto& name = data.getName();
    auto canonicalName = request.segmentManifestBinding
      ? name.toUri(ndn::name::UriFormat::CANONICAL) : std::string{};
    if ((!request.segmentManifestBinding || canonicalName != names[i]) &&
        name != ndn::Name(names[i]))
      throw std::invalid_argument("repo-original-publication-packet-invalid");
    if (!prefix.isPrefixOf(name) ||
        (!request.segmentManifestBinding && !verifyProducerSignature(data)))
      throw std::invalid_argument("repo-original-publication-packet-invalid");
    const bool isSource = publication->proof && i > publication->proof->pageCount();
    if ((!isSource || publication->proof->preservesOriginalPackets()) &&
        !publication->index.emplace(name.deepCopy(), std::make_pair(i, wire.size())).second)
      throw std::invalid_argument("repo-original-publication-packet-invalid");
    current();
    measure(packetStarted, packetDecode);
    if (request.segmentManifestBinding) {
      canonicalNames.push_back(std::move(canonicalName));
      contentBytes += data.getContent().value_size();
      if (i == 0) {
        auto rootStarted = stamp(measurePreparation);
        auto root = writer.validateManifestRootUntil(
          {original.begin(), original.end()}, manifestScope, deadline);
        measure(rootStarted, rootValidation);
        if (!root) {
          throw std::invalid_argument("repo-original-publication-root-proof-invalid");
        }
        publication->proof.emplace(std::move(*root), manifestScope,
          ndn_service_framework::SegmentManifestLimits{
            ndn_service_framework::SegmentManifestVerifier::MAX_SOURCE_PACKETS,
            request.reference.expectedSize, std::nullopt});
        if (1 + publication->proof->pageCount() + publication->proof->sourceCount() != names.size()) {
          throw std::invalid_argument("repo-original-publication-root-count-mismatch");
        }
        publication->sourcePacketSizes.reserve(publication->proof->sourceCount());
      }
      else {
        auto& proof = *publication->proof;
        if (i <= proof.pageCount()) {
          proof.acceptPage(static_cast<uint32_t>(i - 1), data);
        }
        else {
          if (!proof.matchesSource(static_cast<uint32_t>(i - 1 - proof.pageCount()), data))
            throw std::invalid_argument("repo-original-publication-source-proof-invalid");
          publication->sourcePacketSizes.push_back(wire.size());
        }
      }
    }
    measure(packetStarted, packetProof);
    if (publication->spool) {
      publication->spool->append(i, original);
    }
    else if (wire.size() > request.reference.expectedSize - offsets.back()) {
      throw std::runtime_error("repo-original-packet-spool-packet-invalid");
    }
    measure(packetStarted, spoolAppend);
    if (digest) {
      digest->update(original);
    }
    measure(packetStarted, wireDigest);
    offsets.push_back(offsets.back() + wire.size());
  }
  if (!prepared && nextOriginalPacket())
    throw std::invalid_argument("repo-original-publication-extra-packet");
  current();
  if (request.schemaVersion == 4 && !request.reference.packetSetMetadata->packetOffsets.empty() &&
      request.reference.packetSetMetadata->packetOffsets != offsets) {
    throw std::invalid_argument("repo-original-publication-packet-offsets-mismatch");
  }
  if (publication->spool) {
    publication->spool->finalize();
  }
  const auto stagedWireBytes = publication->spool
    ? publication->spool->totalWireBytes() : offsets.back();
  if (stagedWireBytes != request.reference.expectedSize ||
      (preparedDigest ? *preparedDigest : toLowerHex(digest->toString())) !=
        request.reference.expectedSha256)
    throw std::invalid_argument("repo-original-publication-digest-or-size-mismatch");

  const auto packetSource = preparedOwner ? "prepared-owned" : prepared ? "prepared" : "wire";
  if (publication->retainedCharge != 0) {
    publication->retained = std::move(*preparedOwner);
  }
  else if (preparedOwner) {
    preparedOwner->reset();
  }

  measure(packetLoopStarted, packetLoop);
  auto installStarted = stamp(measurePreparation);
  auto installed = std::make_shared<std::promise<void>>();
  auto ready = installed->get_future();
  writer.postToIo(
    [publication, installed, prefix, deadline] {
      try {
        if (publication->stopped.load() || std::chrono::steady_clock::now() >= deadline ||
            (publication->proof && !publication->proof->isCurrent()))
          throw std::runtime_error("repo-original-publication-install-deadline");
        auto& face = *publication->face;
        const std::weak_ptr<Publication> weak = publication;
        // The Producer already owns its route. This filter is local only.
        publication->filter = face.setInterestFilter(ndn::InterestFilter(prefix),
          [weak, &face, deadline](const ndn::InterestFilter&, const ndn::Interest& interest) {
            const auto state = weak.lock();
            if (!state || state->stopped.load() ||
                std::chrono::steady_clock::now() >= deadline ||
                (state->proof && !state->proof->isCurrent())) return;
            if (state->proof)
              detail::traceManifestSource(interest.getName(), "producer-receive-interest");
            // SDK bootstrap may set CanBePrefix; only an exact indexed Name is served.
            auto name = interest.getName();
            if (!name.empty() && name.at(-1).isImplicitSha256Digest()) {
              name = name.getPrefix(-1);
            }
            size_t packetIndex;
            size_t packetBytes;
            if (state->proof && !state->proof->preservesOriginalPackets() &&
                name.size() == state->sourcePrefix.size() + 1 &&
                state->sourcePrefix.isPrefixOf(name) && name[-1].isSegment()) {
              uint64_t segment;
              try {
                segment = name[-1].toSegment();
              }
              catch (const ndn::tlv::Error&) {
                return;
              }
              if (segment >= state->sourcePacketSizes.size() ||
                  name[-1] != ndn::name::Component::fromSegment(segment))
                return;
              packetIndex = 1 + state->proof->pageCount() + static_cast<size_t>(segment);
              packetBytes = state->sourcePacketSizes[static_cast<size_t>(segment)];
            }
            else {
              const auto found = state->index.find(name);
              if (found == state->index.end()) return;
              packetIndex = found->second.first;
              packetBytes = found->second.second;
            }
            auto bytes = state->pendingBytes.load();
            do {
              if (packetBytes > state->replyBudgetBytes ||
                  bytes > state->replyBudgetBytes - packetBytes) {
                ++state->admissionDrops;
                return;
              }
            } while (!state->pendingBytes.compare_exchange_weak(bytes, bytes + packetBytes));
            auto peak = state->peakPendingBytes.load();
            while (peak < bytes + packetBytes &&
                   !state->peakPendingBytes.compare_exchange_weak(peak, bytes + packetBytes)) {
            }
            std::shared_ptr<PacketReplyLease> reply;
            try {
              reply = std::make_shared<PacketReplyLease>();
              reply->owner = state;
              reply->bytes = packetBytes;
              std::optional<ndn::Data> spooled;
              if (state->spool) {
                auto wire = state->spool->readPacket(packetIndex);
                auto buffer = std::make_shared<ndn::Buffer>();
                buffer->swap(wire);
                spooled.emplace(ndn::Block(buffer));
              }
              if (state->stopped.load() || std::chrono::steady_clock::now() >= deadline) return;
              const auto& data = spooled ? *spooled : state->retained->packets().at(packetIndex);
              if (interest.matchesData(data)) {
                const bool sampled = state->proof &&
                  detail::traceManifestSource(name, "producer-submit-data");
                face.put(data);
                if (sampled) {
                  // This callback follows the queued put on the same I/O context.
                  boost::asio::post(face.getIoContext(), [reply, name = std::move(name)] {
                    detail::traceManifestSource(name, "producer-put-queue-marker");
                  });
                  return;
                }
              }
              // Retain the admission/spool through the queued put callback.
              boost::asio::post(face.getIoContext(), [reply] {});
            }
            catch (...) {
              if (!reply) state->pendingBytes.fetch_sub(packetBytes);
              // Timeout/retry exposes a failed read; never substitute another packet.
            }
          });
        installed->set_value();
      }
      catch (...) { installed->set_exception(std::current_exception()); }
    });
  if (ready.wait_until(deadline) != std::future_status::ready)
    throw std::runtime_error("repo-original-publication-install-deadline");
  ready.get();
  current();
  measure(installStarted, filterInstall);
  if (measurePreparation) {
    try {
      const auto nanoseconds = [](Clock::duration time) {
        return std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(time).count());
      };
      ndn_service_framework::logControlTiming("repo-client", "producer-preparation",
        ndn::Name(request.reference.objectName), {
          {"operation_id", request.operationId}, {"packet_source", packetSource},
          {"retained_wire_bytes", std::to_string(publication->retainedCharge)},
          {"total_packets", std::to_string(names.size())},
          {"sampled_packets", std::to_string(sampledPackets)},
          {"face_admission_ns", nanoseconds(faceAdmission)},
          {"root_validation_ns", nanoseconds(rootValidation)},
          {"packet_loop_ns", nanoseconds(packetLoop)},
          {"filter_install_ns", nanoseconds(filterInstall)},
          {"sample_decode_index_ns", nanoseconds(packetDecode)},
          {"sample_member_proof_ns", nanoseconds(packetProof)},
          {"sample_spool_append_ns", nanoseconds(spoolAppend)},
          {"sample_wire_digest_ns", nanoseconds(wireDigest)}});
    }
    catch (...) {
      // Optional timing cannot change commit or cancellation behavior.
    }
  }
  const auto provider = ndn::Name(target.providerIdentity);
  const auto servicePrefix = ndn::Name(target.servicePrefix);
  noteStage("prepare-producer");
  const auto sendInsert = [&] {
    return toString(requestTargetedReply(writer, provider,
      makeRepoServiceName(servicePrefix, "INSERT"), encoded, remaining(), current,
      "repo-original-publication-insert-timeout", "repo-original-publication-insert-not-confirmed: "));
  };
  const auto matchesInsert = [&](const RepoOperationStatus& status) {
    return status.operationId == request.operationId && status.operation == "INSERT" &&
           ndn::Name(status.objectName) == ndn::Name(request.reference.objectName);
  };
  auto insertStatus = sendInsert();
  auto status = parseOperationStatusJson(insertStatus);
  noteStage("insert");
  if (request.segmentManifestBinding && status.state == "FAILED" &&
      status.message == detail::OWNED_MANIFEST_VALIDATION_DEADLINE && matchesInsert(status)) {
    // A correlated failure can be replayed once using the still-live original
    // publication. Re-enter through INSERT so the Repo checks the grant and proof.
    if (!publication->proof || !publication->proof->isCurrent())
      throw std::runtime_error("repo-manifest-root-trust-expired");
    insertStatus = sendInsert();
    status = parseOperationStatusJson(insertStatus);
    noteStage("insert-retry");
  }
  const bool uncertainCommit = request.segmentManifestBinding && status.state == "UNKNOWN" &&
    status.message == detail::OWNED_MANIFEST_RECEIPT_NO_LONGER_CURRENT;
  if (!matchesInsert(status) || (status.state != "DONE" && !uncertainCommit))
    throw std::runtime_error("repo-original-publication-insert-not-confirmed: " + status.message);
  if (uncertainCommit && (!publication->proof || !publication->proof->isCurrent()))
    throw std::runtime_error("repo-manifest-root-trust-expired");

  detail::OwnedManifestQuery manifestQuery(request);
  std::optional<RepoObjectManifest> expectedManifest;
  const auto committedManifestOperationId = request.segmentManifestBinding && !uncertainCommit
    ? detail::extractCommittedManifestOperationId(insertStatus) : std::string{};
  if (!committedManifestOperationId.empty()) {
    expectedManifest = detail::makeOriginalPacketSetManifest(
      request.reference, std::move(canonicalNames), std::move(offsets),
      request.reference.expectedSha256, contentBytes, committedManifestOperationId,
      request.generation);
    manifestQuery.manifestSha256 = sha256Hex(toBytes(expectedManifest->toJson()));
  }
  const auto encodedManifestQuery = detail::encodeOwnedManifestQuery(manifestQuery);
  const auto readManifest = [&] {
    current();
    // Targeted, not selected: the manifest query grows with the packet count, and a large
    // query never gets an ACK back through the collaboration exchange.
    const auto wire = requestTargetedReply(writer, provider,
      makeRepoServiceName(servicePrefix, "MANIFEST"), encodedManifestQuery,
      remaining(), current);
    if (expectedManifest) {
      if (toString(wire) != manifestQuery.manifestSha256) {
        throw std::runtime_error("repo-original-publication-manifest-digest-mismatch");
      }
      return std::move(*expectedManifest);
    }
    if (wire.empty() || wire.size() > MAX_PACKET_INDEX_BYTES)
      throw std::runtime_error("repo-original-publication-manifest-budget");
    const auto manifest = parseManifestJson(toString(wire));
    if (manifest.toJson() != toString(wire) || manifest.objectType != "original-packet-set" ||
        manifest.lifecycleState != "COMMITTED" || manifest.operationId.empty() ||
        ndn::Name(manifest.objectName) != ndn::Name(request.reference.objectName) ||
        manifest.generation != request.generation || manifest.size != request.reference.expectedSize ||
        manifest.sha256 != request.reference.expectedSha256 || manifest.packetOffsets != offsets ||
        manifest.packetNames.size() != names.size())
      throw std::runtime_error("repo-original-publication-manifest-mismatch");
    for (size_t i = 0; i < names.size(); ++i) {
      if (ndn::Name(manifest.packetNames[i]) != ndn::Name(names[i]))
        throw std::runtime_error("repo-original-publication-packet-order-mismatch");
    }
    current();
    return manifest;
  };
  // Withdraw the temporary Producer before checking the current grant, claim
  // and physical manifest. An uncertain receipt can only proceed to this read.
  publication->stopped.store(true);
  auto withdrawn = std::make_shared<std::promise<void>>();
  auto withdrawalReady = withdrawn->get_future();
  writer.postToIo([publication, withdrawn] {
    try {
      publication->filter.cancel();
      withdrawn->set_value();
    }
    catch (...) {
      withdrawn->set_exception(std::current_exception());
    }
  });
  if (withdrawalReady.wait_until(deadline) != std::future_status::ready)
    throw std::runtime_error("repo-original-publication-withdrawal-deadline");
  withdrawalReady.get();
  current();
  noteStage("withdraw-producer");
  const auto manifest = readManifest();
  current();
  if (uncertainCommit) {
    if (!publication->proof->isCurrent())
      throw std::runtime_error("repo-manifest-root-trust-expired");
    noteStage("manifest-confirmation-uncertain");
    return manifest;
  }
  noteStage(expectedManifest ? "manifest-confirmation-digest" : "manifest-confirmation");
  return manifest;
}

RepoObjectManifest
RepoClientCompat::commitUserStorageOriginalPackets(
  ndn_service_framework::ServiceUser& writer, const RepoArtifactTarget& target,
  const RepoUserStorageInsertRequest& request,
  const std::function<std::optional<std::vector<uint8_t>>()>& nextOriginalPacket,
  const std::function<bool(const ndn::Data&)>& verifyProducerSignature,
  int ackCollectionTimeMs, int timeoutMs, const std::function<void()>& requireCurrent)
{
  return commitOriginalPacketPublication(writer, target, request, nextOriginalPacket,
    verifyProducerSignature, ackCollectionTimeMs, timeoutMs, requireCurrent, nullptr);
}

namespace {

struct SelectedRequestResult
{
  std::mutex mutex;
  std::condition_variable condition;
  bool done = false;
  std::string error;
  std::vector<uint8_t> payload;
};

struct SelectedRequestStart
{
  enum class DispatchState
  {
    QUEUED,
    WAITING_FOR_BOOTSTRAP,
    STARTED
  };

  enum class CommitState
  {
    Available,
    Claimed,
    Abandoned
  };

  std::atomic<bool> abandoned{false};
  std::atomic<CommitState> commitState{CommitState::Available};
  std::atomic<bool> cancellationIssued{false};
  std::atomic<DispatchState> dispatchState{DispatchState::QUEUED};
};

void
completeSelectedRequest(const std::shared_ptr<SelectedRequestResult>& result,
                        const std::string& error)
{
  {
    std::lock_guard<std::mutex> guard(result->mutex);
    if (result->done) return;
    result->error = error;
    result->done = true;
  }
  result->condition.notify_all();
}

class ExactRepoParticipantSelection final :
  public ndn_service_framework::ParticipantSelectionPolicy
{
public:
  ExactRepoParticipantSelection(ndn::Name provider, ndn::Name service)
    : m_provider(std::move(provider))
    , m_service(std::move(service))
  {
  }

  std::vector<ndn_service_framework::SelectedParticipant>
  select(const std::vector<ndn_service_framework::AckCandidate>& candidates,
         const std::vector<ndn_service_framework::CollaborationRoleSpec>& roles) const override
  {
    if (roles.size() != 1) return {};
    const auto found = std::find_if(candidates.begin(), candidates.end(), [&] (const auto& candidate) {
      return candidate.providerName == m_provider && candidate.serviceName == m_service &&
             candidate.ack.getStatus() &&
             candidate.authenticationEvidence.trustSchemaValidated &&
             candidate.authenticationEvidence.signerIdentity == m_provider.toUri();
    });
    if (found == candidates.end()) return {};
    ndn_service_framework::SelectedParticipant selected;
    selected.role = roles.front().role;
    selected.service = roles.front().service;
    selected.provider = found->providerName;
    selected.assignedArtifact = roles.front().requiredArtifact;
    selected.requiresProvisioning = roles.front().allowDynamicProvisioning;
    selected.provisioningTimeoutMs = roles.front().provisioningTimeoutMs;
    selected.assignmentPayload = roles.front().assignmentPayload;
    selected.ack = *found;
    return {std::move(selected)};
  }

private:
  ndn::Name m_provider;
  ndn::Name m_service;
};

std::vector<uint8_t>
localRequest(ndn_service_framework::LocalServiceRegistry& registry,
             const ndn::Name& repoServicePrefix,
             const std::string& operation,
             const std::vector<uint8_t>& payload)
{
  auto request = RepoClientCompat::makeRequest(payload);
  ndn_service_framework::ResponseMessage response;
  registry.localInvokeRawInto(
    makeRepoServiceName(repoServicePrefix, operation),
    request,
    response);
  if (!response.getStatus()) {
    throw std::runtime_error("local repo " + operation + " failed: " +
                             response.getErrorInfo());
  }
  const auto responsePayload = response.getPayload();
  return std::vector<uint8_t>(responsePayload.begin(), responsePayload.end());
}

std::string
segmentObjectName(const std::string& objectName, size_t segmentIndex)
{
  return objectName + "/seg/" + std::to_string(segmentIndex);
}

RepoObjectManifest
makeParentManifest(const std::string& objectName,
                   const std::vector<uint8_t>& payload,
                   const StoreOptions& options,
                   size_t segmentCount)
{
  RepoObjectManifest manifest;
  manifest.objectName = objectName;
  manifest.objectType = options.objectType;
  manifest.sha256 = sha256Hex(payload);
  manifest.size = payload.size();
  manifest.segmentCount = static_cast<uint32_t>(segmentCount);
  manifest.replicationFactor = options.replicationFactor;
  manifest.replicaNodes = options.replicaNodes;
  manifest.policyEpoch = options.policyEpoch;
  return manifest;
}

void
verifySegmentedPayload(const RepoObjectManifest& manifest,
                       const std::vector<uint8_t>& payload)
{
  if (payload.size() != manifest.size) {
    throw std::runtime_error("segmented repo object size mismatch: " +
                             manifest.objectName);
  }
  if (!manifest.sha256.empty() && sha256Hex(payload) != manifest.sha256) {
    throw std::runtime_error("segmented repo object sha256 mismatch: " +
                             manifest.objectName);
  }
}

} // namespace

RepoObjectManifest
RepoStoreApi::put(RepoNode& node,
                const std::string& objectName,
                const std::vector<uint8_t>& payload,
                StoreOptions options)
{
  return node.put(objectName,
                  payload,
                  options.objectType,
                  options.replicationFactor,
                  options.policyEpoch,
                  std::move(options.replicaNodes));
}

std::vector<uint8_t>
RepoStoreApi::get(const RepoNode& node, const std::string& objectName)
{
  return node.get(objectName);
}

void
RepoStoreApi::putRange(RepoNode& node,
                     const RepoObjectManifest& manifest,
                     RepoByteRange range,
                     const std::vector<uint8_t>& bytes)
{
  node.putRange(manifest, range, bytes);
}

RepoObjectManifest
RepoStoreApi::commitRanges(RepoNode& node, const RepoObjectManifest& manifest)
{
  return node.commitRanges(manifest);
}

void
RepoStoreApi::abortRanges(RepoNode& node, const std::string& objectName)
{
  node.abortRanges(objectName);
}

std::vector<uint8_t>
RepoStoreApi::getRange(const RepoNode& node,
                    const std::string& objectName,
                    RepoByteRange range)
{
  return node.getRange(objectName, range);
}

RepoObjectManifest
RepoStoreApi::getManifest(const RepoNode& node, const std::string& objectName)
{
  return node.getManifest(objectName);
}

std::vector<RepoObjectManifest>
RepoStoreApi::list(const RepoNode& node)
{
  return node.list();
}

bool
RepoStoreApi::remove(RepoNode& node, const std::string& objectName)
{
  return node.remove(objectName);
}

RepoObjectManifest
RepoStoreApi::putDataPacket(RepoNode& node, const std::vector<uint8_t>& wire)
{
  ndn::Block block(ndn::span<const uint8_t>(wire.data(), wire.size()));
  block.parse();
  const ndn::Data data(block);
  return node.putDataPacket(data.getName().toUri(ndn::name::UriFormat::CANONICAL), wire);
}

std::vector<uint8_t>
RepoStoreApi::getDataPacket(const RepoNode& node, const std::string& dataName)
{
  return node.getDataPacket(dataName);
}

std::vector<std::vector<uint8_t>>
RepoStoreApi::getDataPackets(const RepoNode& node,
                           const RepoObjectManifest& manifest)
{
  if (manifest.packetNames.empty()) {
    throw std::invalid_argument(
      "repo-packet-index-invalid: manifest has no packet names: " +
      manifest.objectName);
  }
  if (manifest.packetNames.size() != manifest.segmentCount) {
    throw std::invalid_argument(
      "repo-packet-index-invalid: packet count does not match segmentCount: " +
      manifest.objectName);
  }
  std::set<ndn::Name> uniqueNames;
  for (const auto& name : manifest.packetNames)
    uniqueNames.emplace(name);
  if (uniqueNames.size() != manifest.packetNames.size()) {
    throw std::invalid_argument(
      "repo-packet-index-invalid: manifest contains duplicate packet names: " +
      manifest.objectName);
  }

  std::vector<std::vector<uint8_t>> wires;
  wires.reserve(manifest.packetNames.size());
  for (const auto& expectedName : manifest.packetNames) {
    auto wire = RepoStoreApi::getDataPacket(node, expectedName);
    ndn::Block block(ndn::span<const uint8_t>(wire.data(), wire.size()));
    block.parse();
    const ndn::Data data(block);
    const auto actualName = data.getName().toUri(ndn::name::UriFormat::CANONICAL);
    if (data.getName() != ndn::Name(expectedName)) {
      throw std::runtime_error(
        "repo-data-name-mismatch: manifest=" + expectedName +
        " wire=" + actualName);
    }
    wires.push_back(std::move(wire));
  }
  return wires;
}

RepoOperationStatus
RepoStoreApi::insert(RepoNode& node,
                   const RepoDataReference& reference)
{
  return parseOperationStatusJson(toString(
    node.handleInsert(encodeDataReferenceRequest(reference))));
}

RepoOperationStatus
RepoStoreApi::insertPayload(RepoNode& node,
                          const std::string& objectName,
                          const std::vector<uint8_t>& payload,
                          ndn::KeyChain& keyChain,
                          const ndn::security::SigningInfo& signingInfo,
                          StoreOptions options,
                          size_t maxSegmentPayload)
{
  using SigningInfo = ndn::security::SigningInfo;
  ndn::Name producer;
  switch (signingInfo.getSignerType()) {
    case SigningInfo::SIGNER_TYPE_NULL: producer = keyChain.getPib().getDefaultIdentity().getName(); break;
    case SigningInfo::SIGNER_TYPE_ID: producer = signingInfo.getSignerName(); break;
    case SigningInfo::SIGNER_TYPE_KEY:
      producer = ndn::security::extractIdentityFromKeyName(signingInfo.getSignerName()); break;
    case SigningInfo::SIGNER_TYPE_CERT:
      producer = ndn::security::extractIdentityFromCertName(signingInfo.getSignerName()); break;
    default: throw std::invalid_argument("repo-publisher-identity-unresolved");
  }
  const ndn::Name prefix(objectName);
  if (!ndn_service_framework::parseProducerDataName(prefix, producer))
    throw std::invalid_argument("repo-publisher-prefix-mismatch");
  const auto identity = keyChain.getPib().getIdentity(producer);
  auto key = identity.getDefaultKey();
  if (signingInfo.getSignerType() == SigningInfo::SIGNER_TYPE_KEY)
    key = identity.getKey(signingInfo.getSignerName());
  else if (signingInfo.getSignerType() == SigningInfo::SIGNER_TYPE_CERT)
    key = identity.getKey(ndn::security::extractKeyNameFromCertName(signingInfo.getSignerName()));
  const size_t segmentBytes = std::max<size_t>(1, maxSegmentPayload);
  const size_t segmentCount = payload.empty() ? 1 : 1 + (payload.size() - 1) / segmentBytes;

  std::vector<std::vector<uint8_t>> wirePackets;
  wirePackets.reserve(segmentCount);
  std::vector<uint8_t> concatenated;
  for (size_t i = 0; i < segmentCount; ++i) {
    const auto offset = i * segmentBytes;
    const auto length = std::min(segmentBytes, payload.size() - offset);
    ndn::Data data(ndn::Name(prefix).appendSegment(i));
    data.setContent(length ? ndn::span<const uint8_t>(payload.data() + offset, length)
                           : ndn::span<const uint8_t>());
    data.setFreshnessPeriod(ndn::time::hours(1));
    data.setFinalBlock(ndn::name::Component::fromSegment(segmentCount - 1));
    if (node.hasDataPacket(data.getName().toUri())) {
      const auto existing = node.getDataPacket(data.getName().toUri());
      const ndn::Data saved(ndn::Block(ndn::span<const uint8_t>(existing.data(), existing.size())));
      if (saved.getContent() != data.getContent() || saved.getMetaInfo().wireEncode() != data.getMetaInfo().wireEncode() ||
          !ndn::security::verifySignature(saved, key.getPublicKey()))
        throw std::runtime_error("repo-data-wire-conflict");
      wirePackets.push_back(existing);
      concatenated.insert(concatenated.end(), existing.begin(), existing.end());
      continue;
    }
    keyChain.sign(data, signingInfo);
    const auto& wire = data.wireEncode();
    std::vector<uint8_t> wireBytes(wire.begin(), wire.end());
    concatenated.insert(concatenated.end(), wireBytes.begin(), wireBytes.end());
    wirePackets.push_back(std::move(wireBytes));
  }

  RepoDataReference reference;
  reference.objectName = ndn::Name(prefix).appendSegment(0).toUri(ndn::name::UriFormat::CANONICAL);
  reference.dataPrefix = prefix.toUri(ndn::name::UriFormat::CANONICAL);
  reference.firstSegment = 0;
  reference.hasFinalSegment = !wirePackets.empty();
  reference.finalSegment = wirePackets.empty() ? 0 : wirePackets.size() - 1;
  reference.expectedSize = concatenated.size();
  reference.expectedSha256 = sha256Hex(concatenated);
  reference.storeWirePackets = true;
  reference.objectType = options.objectType.empty() ? "ndn-segmented-data" : options.objectType;

  return node.insertWirePackets(reference, wirePackets);
}

RepoOperationStatus
RepoStoreApi::status(const RepoNode& node, const std::string& operationId)
{
  return parseOperationStatusJson(toString(node.handleStatus(encodeStatusRequest(operationId))));
}

RepoCatalogStatus
RepoStoreApi::catalogStatus(const RepoNode& node)
{
  return parseCatalogStatusJson(toString(node.handleCatalogStatus()));
}

RepoCacheStatus
RepoStoreApi::cacheStatus(const RepoNode& node)
{
  return parseCacheStatusJson(toString(node.handleCacheStatus()));
}

RepoCatalogDelta
RepoStoreApi::catalogSnapshot(const RepoNode& node)
{
  return parseCatalogDeltaJson(toString(node.handleCatalogSnapshot()));
}

RepoCatalogDelta
RepoStoreApi::catalogDelta(const RepoNode& node, uint64_t sinceEpoch)
{
  return parseCatalogDeltaJson(toString(
    node.handleCatalogDelta(encodeCatalogDeltaRequest(sinceEpoch))));
}

RepoCatalogEntry
RepoStoreApi::catalogLookup(const RepoNode& node,
                          const std::string& objectName)
{
  return parseCatalogEntryJson(toString(
    node.handleCatalogLookup(encodeCatalogLookupRequest(objectName))));
}

RepoObjectManifest
RepoStoreApi::putSegmented(RepoNode& node,
                         const std::string& objectName,
                         const std::vector<uint8_t>& payload,
                         StoreOptions options,
                         size_t maxSegmentPayload)
{
  maxSegmentPayload = std::max<size_t>(1, maxSegmentPayload);
  if (payload.size() <= maxSegmentPayload) {
    return RepoStoreApi::put(node, objectName, payload, std::move(options));
  }

  const size_t segmentCount =
    (payload.size() + maxSegmentPayload - 1) / maxSegmentPayload;
  StoreOptions segmentOptions = options;
  segmentOptions.objectType = options.objectType + ".segment";
  for (size_t i = 0; i < segmentCount; ++i) {
    const auto start = i * maxSegmentPayload;
    const auto end = std::min(payload.size(), start + maxSegmentPayload);
    const std::vector<uint8_t> segmentPayload(payload.begin() + start,
                                              payload.begin() + end);
    RepoStoreApi::put(node, segmentObjectName(objectName, i), segmentPayload, segmentOptions);
  }

  auto manifest = makeParentManifest(objectName, payload, options, segmentCount);
  return node.putManifest(manifest);
}

std::vector<uint8_t>
RepoStoreApi::getSegmented(const RepoNode& node, const RepoObjectManifest& manifest)
{
  if (manifest.segmentCount <= 1) {
    auto payload = RepoStoreApi::get(node, manifest.objectName);
    verifySegmentedPayload(manifest, payload);
    return payload;
  }

  std::vector<uint8_t> payload;
  payload.reserve(static_cast<size_t>(manifest.size));
  for (uint32_t i = 0; i < manifest.segmentCount; ++i) {
    auto segment = RepoStoreApi::get(node, segmentObjectName(manifest.objectName, i));
    payload.insert(payload.end(), segment.begin(), segment.end());
  }
  verifySegmentedPayload(manifest, payload);
  return payload;
}

std::vector<uint8_t>
RepoStoreApi::getObject(const RepoNode& node, const RepoObjectManifest& manifest)
{
  return RepoStoreApi::getSegmented(node, manifest);
}

RepoObjectManifest
RepoClientCompat::localPut(ndn_service_framework::LocalServiceRegistry& registry,
                     const ndn::Name& repoServicePrefix,
                     const std::string& objectName,
                     const std::vector<uint8_t>& payload,
                     StoreOptions options)
{
  auto manifest = RepoClientCompat::makeManifest(objectName,
                               options.objectType,
                               payload,
                               options.replicationFactor,
                               std::move(options.replicaNodes),
                               std::move(options.policyEpoch));
  return parseManifestJson(toString(localRequest(
    registry, repoServicePrefix, "STORE", encodeStoreRequest(manifest, payload))));
}

std::vector<uint8_t>
RepoClientCompat::localGet(ndn_service_framework::LocalServiceRegistry& registry,
                     const ndn::Name& repoServicePrefix,
                     const std::string& objectName)
{
  return localRequest(registry, repoServicePrefix, "FETCH", toBytes(objectName));
}

void
RepoClientCompat::localPutRange(ndn_service_framework::LocalServiceRegistry& registry,
                          const ndn::Name& repoServicePrefix,
                          const RepoObjectManifest& manifest,
                          RepoByteRange range,
                          const std::vector<uint8_t>& bytes)
{
  const auto response = localRequest(
    registry, repoServicePrefix, "STORE_RANGE",
    encodeRangeWriteRequest(manifest, range, bytes));
  if (toString(response) != "accepted") {
    throw std::runtime_error("local repo STORE_RANGE returned unexpected response");
  }
}

RepoObjectManifest
RepoClientCompat::localCommitRanges(ndn_service_framework::LocalServiceRegistry& registry,
                              const ndn::Name& repoServicePrefix,
                              const RepoObjectManifest& manifest)
{
  return parseManifestJson(toString(localRequest(
    registry, repoServicePrefix, "COMMIT_RANGES", encodeManifestRequest(manifest))));
}

void
RepoClientCompat::localAbortRanges(ndn_service_framework::LocalServiceRegistry& registry,
                             const ndn::Name& repoServicePrefix,
                             const std::string& objectName)
{
  const auto response = localRequest(
    registry, repoServicePrefix, "ABORT_RANGES",
    encodeRangeAbortRequest(objectName));
  if (toString(response) != "aborted") {
    throw std::runtime_error("local repo ABORT_RANGES returned unexpected response");
  }
}

std::vector<uint8_t>
RepoClientCompat::localGetRange(ndn_service_framework::LocalServiceRegistry& registry,
                          const ndn::Name& repoServicePrefix,
                          const std::string& objectName,
                          RepoByteRange range)
{
  return localRequest(registry, repoServicePrefix, "FETCH_RANGE",
                      encodeRangeReadRequest(objectName, range));
}

RepoObjectManifest
RepoClientCompat::localGetManifest(ndn_service_framework::LocalServiceRegistry& registry,
                             const ndn::Name& repoServicePrefix,
                             const std::string& objectName)
{
  return parseManifestJson(toString(localRequest(
    registry, repoServicePrefix, "MANIFEST", toBytes(objectName))));
}

std::vector<RepoObjectManifest>
RepoClientCompat::localList(ndn_service_framework::LocalServiceRegistry& registry,
                      const ndn::Name& repoServicePrefix)
{
  return parseInventoryJson(toString(localRequest(
    registry, repoServicePrefix, "INVENTORY", {})));
}

bool
RepoClientCompat::localRemove(ndn_service_framework::LocalServiceRegistry& registry,
                        const ndn::Name& repoServicePrefix,
                        const std::string& objectName)
{
  return toString(localRequest(registry, repoServicePrefix, "DELETE",
                               toBytes(objectName))) == "deleted";
}

RepoOperationStatus
RepoClientCompat::localInsert(ndn_service_framework::LocalServiceRegistry& registry,
                                       const ndn::Name& repoServicePrefix,
                                       const RepoDataReference& reference)
{
  return parseOperationStatusJson(toString(localRequest(
    registry, repoServicePrefix, "INSERT",
    encodeDataReferenceRequest(reference))));
}

RepoOperationStatus
RepoClientCompat::localStatus(ndn_service_framework::LocalServiceRegistry& registry,
                        const ndn::Name& repoServicePrefix,
                        const std::string& operationId)
{
  return parseOperationStatusJson(toString(localRequest(
    registry, repoServicePrefix, "STATUS", encodeStatusRequest(operationId))));
}

RepoCatalogStatus
RepoClientCompat::localCatalogStatus(ndn_service_framework::LocalServiceRegistry& registry,
                               const ndn::Name& repoServicePrefix)
{
  return parseCatalogStatusJson(toString(localRequest(
    registry, repoServicePrefix, "CATALOG_STATUS", {})));
}

RepoCacheStatus
RepoClientCompat::localCacheStatus(ndn_service_framework::LocalServiceRegistry& registry,
                             const ndn::Name& repoServicePrefix)
{
  return parseCacheStatusJson(toString(localRequest(
    registry, repoServicePrefix, "CACHE_STATUS", {})));
}

RepoCatalogDelta
RepoClientCompat::localCatalogSnapshot(ndn_service_framework::LocalServiceRegistry& registry,
                                 const ndn::Name& repoServicePrefix)
{
  return parseCatalogDeltaJson(toString(localRequest(
    registry, repoServicePrefix, "CATALOG_SNAPSHOT", {})));
}

RepoCatalogDelta
RepoClientCompat::localCatalogDelta(ndn_service_framework::LocalServiceRegistry& registry,
                              const ndn::Name& repoServicePrefix,
                              uint64_t sinceEpoch)
{
  return parseCatalogDeltaJson(toString(localRequest(
    registry, repoServicePrefix, "CATALOG_DELTA",
    encodeCatalogDeltaRequest(sinceEpoch))));
}

RepoCatalogEntry
RepoClientCompat::localCatalogLookup(ndn_service_framework::LocalServiceRegistry& registry,
                               const ndn::Name& repoServicePrefix,
                               const std::string& objectName)
{
  return parseCatalogEntryJson(toString(localRequest(
    registry, repoServicePrefix, "CATALOG_LOOKUP",
    encodeCatalogLookupRequest(objectName))));
}

RepoObjectManifest
RepoClientCompat::localPutSegmented(ndn_service_framework::LocalServiceRegistry& registry,
                              const ndn::Name& repoServicePrefix,
                              const std::string& objectName,
                              const std::vector<uint8_t>& payload,
                              StoreOptions options,
                              size_t maxSegmentPayload)
{
  maxSegmentPayload = std::max<size_t>(1, maxSegmentPayload);
  if (payload.size() <= maxSegmentPayload) {
    return RepoClientCompat::localPut(registry, repoServicePrefix, objectName, payload,
                    std::move(options));
  }

  const size_t segmentCount =
    (payload.size() + maxSegmentPayload - 1) / maxSegmentPayload;
  StoreOptions segmentOptions = options;
  segmentOptions.objectType = options.objectType + ".segment";
  for (size_t i = 0; i < segmentCount; ++i) {
    const auto start = i * maxSegmentPayload;
    const auto end = std::min(payload.size(), start + maxSegmentPayload);
    const std::vector<uint8_t> segmentPayload(payload.begin() + start,
                                              payload.begin() + end);
    RepoClientCompat::localPut(registry, repoServicePrefix, segmentObjectName(objectName, i),
             segmentPayload, segmentOptions);
  }

  auto manifest = makeParentManifest(objectName, payload, options, segmentCount);
  return parseManifestJson(toString(localRequest(
    registry, repoServicePrefix, "STORE_MANIFEST", encodeManifestRequest(manifest))));
}

std::vector<uint8_t>
RepoClientCompat::localGetSegmented(ndn_service_framework::LocalServiceRegistry& registry,
                              const ndn::Name& repoServicePrefix,
                              const RepoObjectManifest& manifest)
{
  if (manifest.segmentCount <= 1) {
    auto payload = RepoClientCompat::localGet(registry, repoServicePrefix, manifest.objectName);
    verifySegmentedPayload(manifest, payload);
    return payload;
  }

  std::vector<uint8_t> payload;
  payload.reserve(static_cast<size_t>(manifest.size));
  for (uint32_t i = 0; i < manifest.segmentCount; ++i) {
    auto segment = RepoClientCompat::localGet(registry, repoServicePrefix,
                            segmentObjectName(manifest.objectName, i));
    payload.insert(payload.end(), segment.begin(), segment.end());
  }
  verifySegmentedPayload(manifest, payload);
  return payload;
}

RepoObjectManifest
RepoClientCompat::makeManifest(std::string objectName,
                         std::string objectType,
                         const std::vector<uint8_t>& payload,
                         uint32_t replicationFactor,
                         std::vector<std::string> replicaNodes,
                         std::string policyEpoch)
{
  RepoObjectManifest manifest;
  manifest.objectName = std::move(objectName);
  manifest.objectType = std::move(objectType);
  manifest.sha256 = sha256Hex(payload);
  manifest.size = payload.size();
  manifest.segmentCount = 1;
  manifest.replicationFactor = replicationFactor;
  manifest.replicaNodes = std::move(replicaNodes);
  manifest.policyEpoch = std::move(policyEpoch);
  return manifest;
}

ndn_service_framework::RequestMessage
RepoClientCompat::makeRequest(const std::vector<uint8_t>& payload)
{
  ndn::Buffer buffer;
  if (!payload.empty()) {
    buffer = ndn::Buffer(payload.data(), payload.size());
  }
  ndn_service_framework::RequestMessage request;
  request.setPayload(buffer, buffer.size());
  return request;
}

ndn::Name
RepoClientCompat::requestCapability(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(makeRepoServiceName(repoServicePrefix, "CAPABILITY"),
                             RepoClientCompat::makeRequest({}),
                             timeoutMs,
                             std::move(onTimeout),
                             std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestCacheStatus(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(makeRepoServiceName(repoServicePrefix, "CACHE_STATUS"),
                             RepoClientCompat::makeRequest({}),
                             timeoutMs,
                             std::move(onTimeout),
                             std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestStore(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const RepoObjectManifest& manifest,
  const std::vector<uint8_t>& payload,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(makeRepoServiceName(repoServicePrefix, "STORE"),
                             RepoClientCompat::makeRequest(encodeStoreRequest(manifest, payload)),
                             timeoutMs,
                             std::move(onTimeout),
                             std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestStoreRange(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const RepoObjectManifest& manifest,
  RepoByteRange range,
  const std::vector<uint8_t>& bytes,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(
    makeRepoServiceName(repoServicePrefix, "STORE_RANGE"),
    RepoClientCompat::makeRequest(encodeRangeWriteRequest(manifest, range, bytes)),
    timeoutMs,
    std::move(onTimeout),
    std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestArtifactStoreRange(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const ArtifactRangeWriteRequest& request,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(
    makeRepoServiceName(repoServicePrefix, "STORE_RANGE"),
    RepoClientCompat::makeRequest(request.toWire()), timeoutMs,
    std::move(onTimeout), std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestArtifactStore(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const ArtifactStoreRequest& request,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(
    makeRepoServiceName(repoServicePrefix, "STORE"),
    RepoClientCompat::makeRequest(request.toWire()), timeoutMs,
    std::move(onTimeout), std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestCommitRanges(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const RepoObjectManifest& manifest,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(
    makeRepoServiceName(repoServicePrefix, "COMMIT_RANGES"),
    RepoClientCompat::makeRequest(encodeManifestRequest(manifest)),
    timeoutMs,
    std::move(onTimeout),
    std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestArtifactCommitRanges(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const ArtifactRangeCommitRequest& request,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(
    makeRepoServiceName(repoServicePrefix, "COMMIT_RANGES"),
    RepoClientCompat::makeRequest(request.toWire()), timeoutMs,
    std::move(onTimeout), std::move(onResponse));
}

std::vector<uint8_t>
RepoClientCompat::requestSelectedService(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& providerIdentity,
  const ndn::Name& serviceName,
  const std::vector<uint8_t>& payload,
  int ackCollectionTimeMs,
  int timeoutMs,
  std::shared_ptr<std::atomic<bool>> requestMayHaveBeenEmitted)
{
  return RepoClientCompat::requestSelectedService(user, providerIdentity, serviceName, payload,
    ackCollectionTimeMs, timeoutMs, std::move(requestMayHaveBeenEmitted), {});
}

std::vector<uint8_t>
RepoClientCompat::requestSelectedService(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& providerIdentity,
  const ndn::Name& serviceName,
  const std::vector<uint8_t>& payload,
  int ackCollectionTimeMs,
  int timeoutMs,
  std::shared_ptr<std::atomic<bool>> requestMayHaveBeenEmitted,
  const std::function<void()>& requireCurrent)
{
  return requestRepoProvider(user, providerIdentity, serviceName, payload, ackCollectionTimeMs,
    timeoutMs, std::move(requestMayHaveBeenEmitted), requireCurrent, false);
}

namespace {

std::vector<uint8_t>
requestRepoProvider(ndn_service_framework::ServiceUser& user,
  const ndn::Name& providerIdentity, const ndn::Name& serviceName,
  const std::vector<uint8_t>& payload, int ackCollectionTimeMs, int timeoutMs,
  std::shared_ptr<std::atomic<bool>> requestMayHaveBeenEmitted,
  const std::function<void()>& requireCurrent, bool targeted)
{
  if (providerIdentity.empty() || serviceName.empty() || ackCollectionTimeMs <= 0 ||
      timeoutMs <= ackCollectionTimeMs) {
    throw std::invalid_argument("repo-selected-request-invalid: Provider, service, or deadline is invalid");
  }
  if (user.isOnIoThread()) {
    throw std::logic_error(
      "repo-selected-request-on-io-thread: blocking selected requests cannot run on the Face I/O thread");
  }
  if (requireCurrent)
    requireCurrent();
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(timeoutMs);
  const std::string timeoutError =
    "repo-request-timeout: Provider request timed out provider=" +
    providerIdentity.toUri(ndn::name::UriFormat::CANONICAL) + " service=" +
    serviceName.toUri(ndn::name::UriFormat::CANONICAL) + " ackCollectionMs=" +
    std::to_string(ackCollectionTimeMs) + " timeoutMs=" + std::to_string(timeoutMs);
  auto result = std::make_shared<SelectedRequestResult>();
  auto startState = std::make_shared<SelectedRequestStart>();
  std::shared_ptr<const ndn::Buffer> requestPayload = payload.empty()
    ? std::make_shared<ndn::Buffer>()
    : std::make_shared<ndn::Buffer>(payload.data(), payload.size());
  const std::vector<ndn::Name> providers{providerIdentity};
  const auto cancelRequest = [&user, startState] (const ndn::Name& requestId) {
    if (!user.isOnIoThread() ||
        startState->cancellationIssued.exchange(true,
                                                 std::memory_order_acq_rel)) {
      return;
    }
    try {
      user.CancelCollaboration(requestId);
    }
    catch (...) {
      // Cancellation is best-effort after the caller's absolute deadline.
    }
  };
  auto startRequest = [&user, result, startState, providerIdentity, serviceName,
                       requestPayload, ackCollectionTimeMs, deadline,
                       timeoutError, requestMayHaveBeenEmitted,
                       providers, cancelRequest, targeted] {
    try {
      if (startState->abandoned.load(std::memory_order_acquire) ||
          std::chrono::steady_clock::now() >= deadline) {
        startState->abandoned.store(true, std::memory_order_release);
        completeSelectedRequest(result, timeoutError);
        return;
      }
      // Core readiness is Face-owned. A fresh User must receive its NAC
      // material, permissions and service ControllerVersion before Begin.
      // The caller's existing waiter owns bounded reprobes without emitting.
      if (!user.isRequestBootstrapReady(serviceName, providers)) {
        startState->dispatchState.store(
          SelectedRequestStart::DispatchState::WAITING_FOR_BOOTSTRAP,
          std::memory_order_release);
        return;
      }
      startState->dispatchState.store(SelectedRequestStart::DispatchState::STARTED,
                                      std::memory_order_release);
      const auto remainingTimeoutMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now()).count();
      if (remainingTimeoutMs <= ackCollectionTimeMs) {
        startState->abandoned.store(true, std::memory_order_release);
        completeSelectedRequest(result, timeoutError);
        return;
      }
      const auto invocationTimeoutMs = static_cast<int>(remainingTimeoutMs);
      auto onResponse = [result, startState, deadline, timeoutError]
      (const ndn_service_framework::ResponseMessage& response) {
        const auto responsePayload = response.getPayload();
        {
          std::lock_guard<std::mutex> guard(result->mutex);
          if (result->done) return;
          if (std::chrono::steady_clock::now() >= deadline) {
            startState->abandoned.store(true, std::memory_order_release);
            result->error = timeoutError;
          }
          else if (!response.getStatus()) {
            result->error = response.getErrorInfo();
          }
          else {
            result->payload.assign(responsePayload.begin(), responsePayload.end());
          }
          result->done = true;
        }
        result->condition.notify_all();
      };
      auto onTimeout = [result, startState, timeoutError] (const ndn::Name&) {
        startState->abandoned.store(true, std::memory_order_release);
        completeSelectedRequest(result, timeoutError);
      };
      const auto requestId = targeted
        ? user.RequestServiceTargeted(providerIdentity, serviceName,
            RepoClientCompat::makeRequest(*requestPayload), invocationTimeoutMs,
            std::move(onTimeout), std::move(onResponse))
        : user.BeginCollaborationWithProviders(
        serviceName, *requestPayload, ackCollectionTimeMs, invocationTimeoutMs,
        [&user, result, startState, providerIdentity, serviceName,
         ackCollectionTimeMs, invocationTimeoutMs, deadline, timeoutError,
         requestMayHaveBeenEmitted, cancelRequest]
        (const ndn_service_framework::CollaborationAckClosure& closure) {
          try {
            if (startState->abandoned.load(std::memory_order_acquire) ||
                std::chrono::steady_clock::now() >= deadline) {
              startState->abandoned.store(true, std::memory_order_release);
              cancelRequest(closure.requestId);
              completeSelectedRequest(result, timeoutError);
              return;
            }
            size_t matching = 0;
            for (const auto& candidate : closure.candidates) {
              if (candidate.providerName == providerIdentity &&
                  candidate.serviceName == serviceName && candidate.ack.getStatus() &&
                  candidate.authenticationEvidence.trustSchemaValidated &&
                  candidate.authenticationEvidence.signerIdentity ==
                    providerIdentity.toUri()) {
                ++matching;
              }
            }
            if (matching != 1) {
              throw std::runtime_error(
                std::string("repo-ack-authentication-failed: selected Provider ACK was absent, duplicated, or untrusted") +
                " (matching=" + std::to_string(matching) +
                ", observed=" + std::to_string(closure.candidates.size()) +
                ", service=" + serviceName.toUri() +
                ", provider=" + providerIdentity.toUri() +
                ", requestId=" + closure.requestId.toUri() + ")");
            }
            if (startState->abandoned.load(std::memory_order_acquire) ||
                std::chrono::steady_clock::now() >= deadline) {
              startState->abandoned.store(true, std::memory_order_release);
              cancelRequest(closure.requestId);
              completeSelectedRequest(result, timeoutError);
              return;
            }
            ndn_service_framework::CollaborationRoleSpec role;
            role.role = "artifact-repo-target";
            role.service = serviceName;
            role.minProviders = 1;
            role.maxProviders = 1;
            role.terminalResponseOwner = true;
            role.assignmentPayload = ndn::Buffer(1);
            role.assignmentPayload[0] = 1;
            ndn_service_framework::CollaborationPlan plan;
            plan.ackCollectionTimeMs = ackCollectionTimeMs;
            plan.timeoutMs = invocationTimeoutMs;
            plan.roles.push_back(std::move(role));
            plan.participantSelector = std::make_shared<ExactRepoParticipantSelection>(
              providerIdentity, serviceName);
            if (startState->abandoned.load(std::memory_order_acquire) ||
                std::chrono::steady_clock::now() >= deadline) {
              startState->abandoned.store(true, std::memory_order_release);
              cancelRequest(closure.requestId);
              completeSelectedRequest(result, timeoutError);
              return;
            }
            // CommitCollaborationPlan can publish a Selection before reporting
            // an error. This atomic claim races the caller's deadline so a
            // timed-out request cannot newly cross the emission boundary.
            auto expectedCommitState = SelectedRequestStart::CommitState::Available;
            if (!startState->commitState.compare_exchange_strong(
                  expectedCommitState, SelectedRequestStart::CommitState::Claimed,
                  std::memory_order_acq_rel)) {
              startState->abandoned.store(true, std::memory_order_release);
              cancelRequest(closure.requestId);
              completeSelectedRequest(result, timeoutError);
              return;
            }
            if (startState->abandoned.load(std::memory_order_acquire) ||
                std::chrono::steady_clock::now() >= deadline) {
              startState->abandoned.store(true, std::memory_order_release);
              startState->commitState.store(
                SelectedRequestStart::CommitState::Abandoned,
                std::memory_order_release);
              cancelRequest(closure.requestId);
              completeSelectedRequest(result, timeoutError);
              return;
            }
      if (requestMayHaveBeenEmitted) {
        requestMayHaveBeenEmitted->store(true, std::memory_order_release);
      }
      if (!user.CommitCollaborationPlan(closure.requestId, closure.digest,
                                        std::move(plan))) {
        throw std::runtime_error(
          "repo-selection-commit-failed: Core did not commit selected Provider");
      }
      if (startState->abandoned.load(std::memory_order_acquire) ||
          std::chrono::steady_clock::now() >= deadline) {
        startState->abandoned.store(true, std::memory_order_release);
        startState->commitState.store(
          SelectedRequestStart::CommitState::Abandoned,
          std::memory_order_release);
        cancelRequest(closure.requestId);
        completeSelectedRequest(result, timeoutError);
      }
          }
          catch (const std::exception& error) {
            cancelRequest(closure.requestId);
            if (startState->abandoned.load(std::memory_order_acquire) ||
                std::chrono::steady_clock::now() >= deadline) {
              startState->abandoned.store(true, std::memory_order_release);
              completeSelectedRequest(result, timeoutError);
            }
            else {
              completeSelectedRequest(result, error.what());
            }
          }
          catch (...) {
            cancelRequest(closure.requestId);
            if (startState->abandoned.load(std::memory_order_acquire) ||
                std::chrono::steady_clock::now() >= deadline) {
              startState->abandoned.store(true, std::memory_order_release);
              completeSelectedRequest(result, timeoutError);
            }
            else {
              completeSelectedRequest(
                result, "repo-selection-commit-failed: selected Provider request failed");
            }
          }
        },
        std::move(onResponse), std::move(onTimeout),
        ndn::Name(),
        [providerIdentity, serviceName] (
          const std::vector<ndn_service_framework::AckCandidate>& candidates) {
          // The fixed Provider set is covered by one authenticated ACK. Core
          // still freezes ACK_CLOSED; the callback above rechecks eligibility.
          return std::count_if(candidates.begin(), candidates.end(),
            [&providerIdentity, &serviceName] (const auto& candidate) {
              return candidate.providerName == providerIdentity &&
                     candidate.serviceName == serviceName && candidate.ack.getStatus() &&
                     candidate.authenticationEvidence.trustSchemaValidated &&
                     candidate.authenticationEvidence.signerIdentity ==
                       providerIdentity.toUri();
            }) == 1;
        }, ndn_service_framework::RequestCapabilities(),
        std::nullopt, {}, {}, {}, providers);
      // Begin can return an ID after local admission rejection; the lifecycle
      // check below handles that case. Otherwise the Request is admitted or
      // queued, and ACK-close runs after this Face-thread start returns, so an
      // empty ACK set leaves the provider outcome uncertain before Selection.
      if (!requestId.empty()) {
        const auto requestStatus = user.getRequestStatus(requestId);
        const bool admissionRejected = requestStatus &&
          requestStatus->state ==
            ndn_service_framework::ServiceUser::RequestLifecycleState::ADMISSION_REJECTED;
        if (admissionRejected) {
          completeSelectedRequest(
            result,
            "repo-request-admission-rejected: local admission queue rejected Provider request");
          return;
        }
        if (requestMayHaveBeenEmitted) {
          requestMayHaveBeenEmitted->store(true, std::memory_order_release);
        }
      }
      if (requestId.empty()) {
        if (startState->abandoned.load(std::memory_order_acquire) ||
            std::chrono::steady_clock::now() >= deadline) {
          startState->abandoned.store(true, std::memory_order_release);
          completeSelectedRequest(result, timeoutError);
        }
        else {
          completeSelectedRequest(
            result, "repo-request-start-failed: Core rejected selected Provider request");
        }
        return;
      }
      if (startState->abandoned.load(std::memory_order_acquire) ||
          std::chrono::steady_clock::now() >= deadline) {
        startState->abandoned.store(true, std::memory_order_release);
        cancelRequest(requestId);
        completeSelectedRequest(result, timeoutError);
      }
    }
    catch (const std::exception& error) {
      if (startState->abandoned.load(std::memory_order_acquire) ||
          std::chrono::steady_clock::now() >= deadline) {
        startState->abandoned.store(true, std::memory_order_release);
        completeSelectedRequest(result, timeoutError);
      }
      else {
        completeSelectedRequest(result, error.what());
      }
    }
    catch (...) {
      if (startState->abandoned.load(std::memory_order_acquire) ||
          std::chrono::steady_clock::now() >= deadline) {
        startState->abandoned.store(true, std::memory_order_release);
        completeSelectedRequest(result, timeoutError);
      }
      else {
        completeSelectedRequest(
          result, "repo-request-start-failed: selected Provider request could not start");
      }
    }
  };
  const auto postRequest = [&] {
    try {
      user.postToIo(startRequest);
    }
    catch (const std::exception& error) {
      startState->abandoned.store(true, std::memory_order_release);
      if (std::chrono::steady_clock::now() >= deadline) {
        completeSelectedRequest(result, timeoutError);
      }
      else {
        completeSelectedRequest(result, error.what());
      }
    }
    catch (...) {
      startState->abandoned.store(true, std::memory_order_release);
      if (std::chrono::steady_clock::now() >= deadline) {
        completeSelectedRequest(result, timeoutError);
      }
      else {
        completeSelectedRequest(
          result, "repo-request-start-failed: selected Provider request could not start");
      }
    }
  };
  postRequest();
  std::unique_lock<std::mutex> lock(result->mutex);
  std::exception_ptr interruption;
  bool completed = false;
  while (!result->done && std::chrono::steady_clock::now() < deadline) {
    if (requireCurrent) {
      lock.unlock();
      try { requireCurrent(); }
      catch (...) { interruption = std::current_exception(); }
      lock.lock();
      if (interruption)
        break;
    }
    auto expectedDispatch = SelectedRequestStart::DispatchState::WAITING_FOR_BOOTSTRAP;
    if (!result->done && startState->dispatchState.compare_exchange_strong(
          expectedDispatch, SelectedRequestStart::DispatchState::QUEUED,
          std::memory_order_acq_rel)) {
      lock.unlock();
      postRequest();
      lock.lock();
    }
    const auto wake = !requireCurrent && startState->dispatchState.load(
      std::memory_order_acquire) == SelectedRequestStart::DispatchState::STARTED
      ? deadline
      : std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(10));
    result->condition.wait_until(lock, wake, [&] { return result->done; });
  }
  completed = result->done && !interruption;
  if (!completed) {
    startState->abandoned.store(true, std::memory_order_release);
    auto expectedCommitState = SelectedRequestStart::CommitState::Available;
    if (!startState->commitState.compare_exchange_strong(
          expectedCommitState, SelectedRequestStart::CommitState::Abandoned,
          std::memory_order_acq_rel) &&
        expectedCommitState == SelectedRequestStart::CommitState::Claimed &&
        requestMayHaveBeenEmitted) {
      // The ACK callback claimed the Selection boundary just before timeout;
      // keep fallback logic from treating that in-flight publish as absent.
      requestMayHaveBeenEmitted->store(true, std::memory_order_release);
    }
    result->error = timeoutError;
    result->done = true;
  }
  auto error = std::move(result->error);
  auto responsePayload = std::move(result->payload);
  lock.unlock();
  if (!completed) {
    result->condition.notify_all();
  }
  if (interruption)
    std::rethrow_exception(interruption);
  if (!error.empty()) throw std::runtime_error(error);
  return responsePayload;
}

} // namespace

ndn::Name
RepoClientCompat::requestAbortRanges(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const std::string& objectName,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(
    makeRepoServiceName(repoServicePrefix, "ABORT_RANGES"),
    RepoClientCompat::makeRequest(encodeRangeAbortRequest(objectName)),
    timeoutMs,
    std::move(onTimeout),
    std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestInsert(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const RepoDataReference& reference,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(
    makeRepoServiceName(repoServicePrefix, "INSERT"),
    RepoClientCompat::makeRequest(encodeDataReferenceRequest(reference)),
    timeoutMs,
    std::move(onTimeout),
    std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestFetch(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const std::string& objectName,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(makeRepoServiceName(repoServicePrefix, "FETCH"),
                             RepoClientCompat::makeRequest(toBytes(objectName)),
                             timeoutMs,
                             std::move(onTimeout),
                             std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestReceipt(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& provider,
  const ndn::Name& repoServicePrefix,
  const RepoReceiptLookupRequest& request,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  const auto payload = toBytes(request.toJson());
  const char* traceSetting =
    std::getenv("NDNSF_SPEC192_SELECTED_REQUEST_TRACE");
  const bool traceEnabled = traceSetting != nullptr &&
                            traceSetting[0] == '1' && traceSetting[1] == '\0';
  if (!traceEnabled) {
    return user.RequestService(
      std::vector<ndn::Name>{provider},
      makeRepoServiceName(repoServicePrefix, "STATUS"), RepoClientCompat::makeRequest(payload),
      timeoutMs, std::move(onTimeout), std::move(onResponse),
      ndn_service_framework::tlv::FirstResponding);
  }
  const auto traceStage = [] (const char* stage) {
    std::fprintf(stderr, "Spec192 receipt request: stage=%s service=STATUS\n",
                 stage);
    std::fflush(stderr);
  };
  traceStage("request-service-begin");
  auto tracedOnTimeout = [traceStage, onTimeout = std::move(onTimeout)]
                         (const ndn::Name& timedOutRequest) mutable {
    traceStage("timeout-callback");
    if (onTimeout) onTimeout(timedOutRequest);
  };
  auto tracedOnResponse = [traceStage, onResponse = std::move(onResponse)]
                          (const ndn_service_framework::ResponseMessage& response)
                          mutable {
    traceStage("response-callback");
    if (onResponse) onResponse(response);
  };
  auto requestId = user.RequestService(
    std::vector<ndn::Name>{provider},
    makeRepoServiceName(repoServicePrefix, "STATUS"), RepoClientCompat::makeRequest(payload),
    timeoutMs, std::move(tracedOnTimeout), std::move(tracedOnResponse),
    ndn_service_framework::tlv::FirstResponding);
  traceStage("request-service-returned");
  return requestId;
}

ndn::Name
RepoClientCompat::requestAvailability(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& provider,
  const ndn::Name& repoServicePrefix,
  const RepoAvailabilityProbeRequest& request,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  const auto payload = toBytes(request.toJson());
  return user.RequestService(
    std::vector<ndn::Name>{provider},
    makeRepoServiceName(repoServicePrefix, "STATUS"), RepoClientCompat::makeRequest(payload),
    timeoutMs, std::move(onTimeout), std::move(onResponse),
    ndn_service_framework::tlv::FirstResponding);
}

ndn::Name
RepoClientCompat::requestFetchRange(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const std::string& objectName,
  RepoByteRange range,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(
    makeRepoServiceName(repoServicePrefix, "FETCH_RANGE"),
    RepoClientCompat::makeRequest(encodeRangeReadRequest(objectName, range)),
    timeoutMs,
    std::move(onTimeout),
    std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestManifest(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const std::string& objectName,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(makeRepoServiceName(repoServicePrefix, "MANIFEST"),
                             RepoClientCompat::makeRequest(toBytes(objectName)),
                             timeoutMs,
                             std::move(onTimeout),
                             std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestInventory(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(makeRepoServiceName(repoServicePrefix, "INVENTORY"),
                             RepoClientCompat::makeRequest({}),
                             timeoutMs,
                             std::move(onTimeout),
                             std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestDelete(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const std::string& objectName,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(makeRepoServiceName(repoServicePrefix, "DELETE"),
                             RepoClientCompat::makeRequest(toBytes(objectName)),
                             timeoutMs,
                             std::move(onTimeout),
                             std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestStatus(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& repoServicePrefix,
  const std::string& operationId,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(makeRepoServiceName(repoServicePrefix, "STATUS"),
                             RepoClientCompat::makeRequest(encodeStatusRequest(operationId)),
                             timeoutMs,
                             std::move(onTimeout),
                             std::move(onResponse));
}

ndn::Name
RepoClientCompat::requestLocation(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& provider,
  const ndn::Name& repoServicePrefix,
  const ArtifactLocationRequest& request,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  const auto wire = request.toJson();
  const auto payload = toBytes(wire);
  return user.RequestService(
    std::vector<ndn::Name>{provider},
    makeRepoServiceName(repoServicePrefix, "STATUS"), RepoClientCompat::makeRequest(payload),
    timeoutMs, std::move(onTimeout), std::move(onResponse),
    ndn_service_framework::tlv::FirstResponding);
}

ndn::Name
RepoClientCompat::requestFetchRange(
  ndn_service_framework::ServiceUser& user,
  const ndn::Name& provider,
  const ndn::Name& repoServicePrefix,
  const std::string& objectName,
  RepoByteRange range,
  int timeoutMs,
  ndn_service_framework::ServiceUser::TimeoutHandler onTimeout,
  ndn_service_framework::ServiceUser::ResponseHandler onResponse)
{
  return user.RequestService(
    std::vector<ndn::Name>{provider},
    makeRepoServiceName(repoServicePrefix, "FETCH_RANGE"),
    RepoClientCompat::makeRequest(encodeRangeReadRequest(objectName, range)), timeoutMs,
    std::move(onTimeout), std::move(onResponse),
    ndn_service_framework::tlv::FirstResponding);
}


/* ------------------------------------------------------------------------- */
/* Unified client facade (Spec 240 T001).                                    */
/*                                                                           */
/* The file and observation operations are already implemented by             */
/* ArtifactRepositoryApi; this layer projects typed facade inputs onto that    */
/* engine instead of reimplementing it. Operations that belong to later tasks  */
/* fail with a structured UNSUPPORTED error rather than pretending to work.   */
/* ------------------------------------------------------------------------- */

namespace {

/** A missing verifier is not an implicit approval: every original-packet path
 *  fails closed before it issues a request, pulls a source packet or registers a
 *  temporary Producer. A caller that truly trusts its source passes an explicit
 *  verifier that returns true. */
void
requireWireVerifier(
  const std::shared_ptr<const std::function<bool(const std::vector<uint8_t>&)>>& verifier,
  const char* phase)
{
  if (!verifier || !*verifier) {
    throw RepoClientError("VERIFIER_REQUIRED",
                          std::string(phase) + " requires a caller-owned wire verifier",
                          phase);
  }
}

RepoClientError
unsupported(const char* operation)
{
  return RepoClientError("UNSUPPORTED", std::string(operation) + " is not implemented yet",
                         operation);
}

int
remainingMs(std::chrono::steady_clock::time_point deadline)
{
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
    deadline - std::chrono::steady_clock::now()).count();
  return remaining <= 0 ? 0 : static_cast<int>(remaining);
}

/** Engine failures are part of this facade's contract, so they leave it as RepoClientError
 *  with a stable code and the phase. The engine's own code prefix is kept when the message
 *  starts with one, because it is more specific than a generic wrapper. */
[[noreturn]] void
rethrowAsClientError(const std::exception& failure, const char* phase)
{
  const std::string message = failure.what();
  std::string code = "FAILED";
  const auto colon = message.find(':');
  if (colon != std::string::npos && colon > 0 && colon < 64 &&
      std::all_of(message.begin(), message.begin() + colon, [] (unsigned char character) {
        return std::isalnum(character) != 0 || character == '-' || character == '_';
      })) {
    code = message.substr(0, colon);
  }
  throw RepoClientError(std::move(code), message, phase);
}

/** Runs an engine call and lets only this facade's own errors through untranslated. */
template <typename Fn>
auto
withEngineErrorTranslation(const char* phase, Fn&& call) -> decltype(call())
{
  try {
    return call();
  }
  catch (const RepoClientError&) {
    throw;
  }
  catch (const std::exception& failure) {
    rethrowAsClientError(failure, phase);
  }
}


/** The caller's deadline is the operation's whole budget. An expired deadline must be
 *  reported, never silently replaced by an engine default: passing 0 to the engine means
 *  "use the configured wait", which would grant a fresh budget after the caller gave up. */
void
requireLiveDeadline(std::chrono::steady_clock::time_point deadline, const char* phase)
{
  if (std::chrono::steady_clock::now() >= deadline) {
    throw RepoClientError("DEADLINE_EXPIRED",
                          std::string(phase) + " was called with an expired deadline", phase);
  }
}

ArtifactReference
toArtifactReference(const FileReference& input)
{
  ArtifactReference reference;
  reference.logicalName = input.logicalName;
  reference.digestAlgorithm = input.digestAlgorithm;
  reference.contentDigest = input.contentDigest;
  reference.sizeBytes = input.sizeBytes;
  reference.formatVersion = input.formatVersion;
  reference.rootManifestName = input.rootManifestName;
  reference.publisherIdentity = input.publisherIdentity;
  reference.policyEpoch = input.policyEpoch;
  return reference;
}

FileReference
toFileReference(const ArtifactReference& input)
{
  FileReference reference;
  reference.logicalName = input.logicalName;
  reference.digestAlgorithm = input.digestAlgorithm;
  reference.contentDigest = input.contentDigest;
  reference.sizeBytes = input.sizeBytes;
  reference.formatVersion = input.formatVersion;
  reference.rootManifestName = input.rootManifestName;
  reference.publisherIdentity = input.publisherIdentity;
  reference.policyEpoch = input.policyEpoch;
  return reference;
}

RepoHandle
toRepoHandle(const ArtifactHandle& input)
{
  RepoHandle handle;
  handle.schemaVersion = input.schemaVersion;
  handle.reference = toFileReference(input.reference);
  handle.commitReceiptIds = input.commitReceiptIds;
  for (const auto& target : input.selectedTargets) {
    RepoTarget typed;
    typed.repoNode = target.repoNode;
    typed.providerIdentity = target.providerIdentity.toUri();
    typed.servicePrefix = target.servicePrefix.toUri();
    handle.selectedTargets.push_back(std::move(typed));
  }
  for (const auto& commit : input.replicaCommits) {
    RepoReplicaCommit replica;
    replica.target.repoNode = commit.repoNode;
    replica.target.providerIdentity = commit.providerIdentity;
    replica.receiptId = commit.receiptId;
    replica.operationId = commit.operationId;
    replica.generation = commit.generation;
    replica.contentDigest = commit.contentDigest;
    replica.persistedBytes = commit.persistedBytes;
    replica.completedAtMs = commit.completedAtMs;
    replica.locationVersion = commit.locationVersion;
    replica.routeState = commit.routeState;
    replica.state = commit.state;
    replica.forwardingHint = commit.forwardingHint;
    replica.reference = toFileReference(commit.reference);
    replica.failureReason = commit.failureReason;
    handle.replicaCommits.push_back(std::move(replica));
  }
  handle.seedRepoId = input.seedRepoId;
  handle.writeConsistency = input.writeConsistency;
  handle.lifecycleMode = input.lifecycleMode;
  return handle;
}

ArtifactHandle
toArtifactHandle(const RepoHandle& input)
{
  ArtifactHandle handle;
  handle.schemaVersion = input.schemaVersion;
  if (const auto* file = std::get_if<FileReference>(&input.reference))
    handle.reference = toArtifactReference(*file);
  else
    throw std::invalid_argument("only file references can be projected onto the file engine");
  handle.commitReceiptIds = input.commitReceiptIds;
  for (const auto& target : input.selectedTargets) {
    SelectedRepoTarget projected;
    projected.repoNode = target.repoNode;
    projected.providerIdentity = ndn::Name(target.providerIdentity);
    projected.servicePrefix = ndn::Name(target.servicePrefix);
    handle.selectedTargets.push_back(std::move(projected));
  }
  // The engine validates that the receipt entries cover the selected targets, so dropping this
  // list while keeping selectedTargets makes a handle that its own fetch refuses.
  for (const auto& commit : input.replicaCommits) {
    handle.replicaCommits.emplace_back();
    auto& projected = handle.replicaCommits.back();
    projected.repoNode = commit.target.repoNode;
    projected.providerIdentity = commit.target.providerIdentity;
    projected.receiptId = commit.receiptId;
    projected.operationId = commit.operationId;
    projected.generation = commit.generation;
    projected.contentDigest = commit.contentDigest;
    projected.persistedBytes = commit.persistedBytes;
    projected.completedAtMs = commit.completedAtMs;
    projected.locationVersion = commit.locationVersion;
    projected.routeState = commit.routeState;
    projected.state = commit.state;
    projected.forwardingHint = commit.forwardingHint;
    projected.reference = toArtifactReference(commit.reference);
    projected.failureReason = commit.failureReason;
  }
  handle.seedRepoId = input.seedRepoId;
  handle.writeConsistency = input.writeConsistency;
  handle.lifecycleMode = input.lifecycleMode;
  return handle;
}

} // namespace

struct RepoClient::Impl
{
  ArtifactLimits persistentLimits;
  // A queued Face reply can retain its publication past the client operation.
  std::shared_ptr<std::atomic<uint64_t>> retainedWriterWireBytes =
    std::make_shared<std::atomic<uint64_t>>(0);
  /** Counts operations that are still running so close() can report the truth
   *  instead of claiming a drain it did not observe. */
  struct Ticket
  {
    Impl* owner;
    explicit Ticket(Impl* value, const char* phase)
      : owner(value)
    {
      // Registering against the closing flag and close() observing the count must be
      // one decision: otherwise a call can pass the check, close can read zero and
      // report a drain, and then the call registers and runs anyway.
      std::lock_guard<std::mutex> guard(owner->gate);
      if (owner->closing)
        throw RepoClientError("CLOSED", "RepoClient is closing", phase);
      ++owner->active;
    }
    ~Ticket()
    {
      std::lock_guard<std::mutex> guard(owner->gate);
      --owner->active;
    }
    Ticket(const Ticket&) = delete;
    Ticket& operator=(const Ticket&) = delete;
  };

  RepoArtifactTarget
  target(const RepoTarget& declared) const
  {
    RepoArtifactTarget resolved;
    resolved.providerIdentity = declared.providerIdentity;
    resolved.repoNode = declared.repoNode;
    resolved.servicePrefix = !declared.servicePrefix.empty()
      ? declared.servicePrefix
      : (servicePrefix.empty() ? std::string(DEFAULT_SERVICE_NAME) : servicePrefix);
    return resolved;
  }

  std::shared_ptr<ndn_service_framework::ServiceUser> user;
  std::optional<ArtifactRepositoryApi> file;
  std::string servicePrefix;
  bool dataOnly = false;
  std::mutex gate;
  int active = 0;
  bool closing = false;
};

RepoClient
RepoClient::makeInApp(InAppRepoConfig config)
{
  auto impl = std::make_unique<Impl>();
  impl->file = ArtifactRepositoryApi::makeInApp(std::move(config));
  return RepoClient(std::move(impl));
}

RepoClient
RepoClient::makePersistent(std::shared_ptr<ndn_service_framework::ServiceUser> user,
                           PersistentRepoClientConfig config)
{
  if (!user)
    throw std::invalid_argument("persistent RepoClient requires a ServiceUser");
  auto impl = std::make_unique<Impl>();
  impl->persistentLimits = config.limits;
  impl->servicePrefix = config.servicePrefix.toUri();
  const bool dataOnly = config.dataOnly;
  if (!dataOnly)
    impl->file = ArtifactRepositoryApi::makePersistent(*user, std::move(config));
  impl->dataOnly = dataOnly;
  impl->user = std::move(user);
  return RepoClient(std::move(impl));
}

RepoClient::RepoClient(std::unique_ptr<Impl> impl)
  : m_impl(std::move(impl))
{
}

RepoClient::RepoClient(RepoClient&&) noexcept = default;
RepoClient& RepoClient::operator=(RepoClient&&) noexcept = default;
RepoClient::~RepoClient() = default;

RepoPublicationLimits
RepoClient::publicationLimits() const
{
  RepoPublicationLimits limits;
  if (!m_impl)
    return limits;
  // The engine's chunk bound is the per-group wire bound it will accept; report it so a
  // scheduler built on this client cannot outrun the client itself.
  limits.maxGroupWireBytes = m_impl->persistentLimits.maxChunkBytes;
  return limits;
}

bool
RepoClient::close(std::chrono::steady_clock::time_point deadline)
{
  if (!m_impl)
    return true;
  // Refuse new work first, then report whether the in-flight ones actually drained.
  // Releasing the engine here would free state under a running call, so the release
  // stays with the destructor and the return value states the truth about draining.
  {
    std::lock_guard<std::mutex> guard(m_impl->gate);
    m_impl->closing = true;
  }
  while (true) {
    {
      std::lock_guard<std::mutex> guard(m_impl->gate);
      if (m_impl->active == 0)
        return true;
    }
    if (std::chrono::steady_clock::now() >= deadline)
      return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

RepoPublishResult
RepoClient::publishFile(const RepoFilePublication& input,
                        const RepoOperationOptions& options)
{
  Impl::Ticket ticket(m_impl.get(), __func__);
  if (!m_impl)
    throw RepoClientError("CLOSED", "RepoClient is closed", "publishFile");
  requireLiveDeadline(options.deadline, "publishFile");
  // The file publication entry points take no cancellation check, so a caller's cancellation
  // would be silently ignored - refuse it the way fetchFile does.
  if (options.requireCurrent)
    throw RepoClientError("UNSUPPORTED",
                          "publishFile cannot propagate a cancellation check: "
                          "the file publication entry points take no cancellation check",
                          "publishFile");
  if (!m_impl->file)
    throw RepoClientError("UNSUPPORTED",
                          "publishFile requires a file client; this client was opened data-only",
                          "publishFile");
  if (input.storedSource)
    throw RepoClientError(
      "UNSUPPORTED",
      "publishFile publishes from a path; registering an existing Repo handle is not supported",
      "publishFile");
  if (input.reference.logicalName.empty() || input.reference.contentDigest.empty())
    throw std::invalid_argument("publishFile requires a logical name and content digest");
  const auto reference = toArtifactReference(input.reference);
  SelectedRepoSet selected;
  for (const auto& target : input.selectedTargets) {
    if (target.repoNode.empty() || target.providerIdentity.empty() ||
        target.servicePrefix.empty())
      throw std::invalid_argument("a selected Repo target needs node, identity and prefix");
    SelectedRepoTarget converted;
    converted.repoNode = target.repoNode;
    converted.providerIdentity = ndn::Name(target.providerIdentity);
    converted.servicePrefix = ndn::Name(target.servicePrefix);
    selected.targets.push_back(std::move(converted));
  }
  selected.seedRepoId = !input.seedRepoId.empty()
    ? input.seedRepoId
    : (selected.targets.empty() ? std::string() : selected.targets.front().repoNode);
  if (!selected.targets.empty()) {
    std::string consistency = input.writeConsistency;
    std::transform(consistency.begin(), consistency.end(), consistency.begin(),
                   [] (unsigned char character) {
                     return static_cast<char>(std::toupper(character));
                   });
    // An unset consistency takes the engine's own default (ALL) instead of being an
    // error; only a word that means something else is rejected.
    selected.consistency = consistency.empty() || consistency == "ALL"
      ? RepoWriteConsistency::All
      : consistency == "ONE" ? RepoWriteConsistency::One
      : consistency == "QUORUM" ? RepoWriteConsistency::Quorum
      : throw std::invalid_argument("publishFile requires ONE, QUORUM or ALL consistency");
  }

  if (input.completion == RepoCompletion::ACCEPTED) {
    if (selected.targets.empty())
      throw std::invalid_argument("ACCEPTED publication requires an explicit selection");
    // The engine recovers an already accepted operation by its idempotency key; without
    // one a retry would create a second operation that cannot be reconciled.
    if (input.idempotencyKey.empty())
      throw std::invalid_argument(
        "ACCEPTED publication requires an idempotency key so a retry can recover");
    requireLiveDeadline(options.deadline, "publishFile");
    const auto operation = withEngineErrorTranslation("publishFile", [&] {
      return m_impl->file->beginPublishFile(
        input.sourcePath, reference, selected, input.idempotencyKey,
        std::max(1, remainingMs(options.deadline)));
    });
    RepoPublishResult result;
    result.state = RepoPublishState::ACCEPTED;
    result.operationReference = operation.operationId;
    return result;
  }

  ArtifactPublishResult published = [&] {
    try {
      return selected.targets.empty()
        ? m_impl->file->publishFileUntil(input.sourcePath, reference, options.deadline)
        : (requireLiveDeadline(options.deadline, "publishFile"),
           m_impl->file->publishFile(input.sourcePath, reference, selected,
                                     std::max(1, remainingMs(options.deadline))));
    }
    catch (const RepoClientError&) {
      throw;
    }
    catch (const std::exception& failure) {
      rethrowAsClientError(failure, "publishFile");
    }
  }();
  RepoPublishResult result;
  result.reference = toFileReference(published.reference);
  result.state = published.handle ? RepoPublishState::COMMITTED : RepoPublishState::ACCEPTED;
  if (published.handle)
    result.committedHandle = toRepoHandle(*published.handle);
  if (published.operationHandle && !published.operationHandle->operationId.empty())
    result.operationReference = published.operationHandle->operationId;
  result.deduplicated = published.deduplicated;
  result.resumed = published.resumed;
  if (published.receipt) {
    RepoCommitReceipt receipt;
    receipt.receiptId = published.receipt->receiptId;
    receipt.operationId = published.receipt->operationId;
    receipt.generation = published.receipt->generation;
    receipt.lifecycleMode = published.receipt->lifecycleMode;
    receipt.placementState = published.receipt->placementState;
    receipt.requestedReplicas = published.receipt->requestedReplicas;
    receipt.requiredAcks = published.receipt->requiredAcks;
    receipt.achievedReplicas = published.receipt->achievedReplicas;
    receipt.writeConsistency = published.receipt->writeConsistency;
    receipt.state = published.receipt->state;
    receipt.completedAtMs = published.receipt->completedAtMs;
    for (const auto& commit : published.receipt->replicaCommits) {
      RepoReplicaCommit mapped;
      mapped.target.repoNode = commit.repoNode;
      mapped.target.providerIdentity = commit.providerIdentity;
      mapped.receiptId = commit.receiptId;
      mapped.operationId = commit.operationId;
      mapped.generation = commit.generation;
      mapped.contentDigest = commit.contentDigest;
      mapped.persistedBytes = commit.persistedBytes;
      mapped.completedAtMs = commit.completedAtMs;
      mapped.locationVersion = commit.locationVersion;
      mapped.routeState = commit.routeState;
      receipt.replicaCommits.push_back(std::move(mapped));
    }
    result.receipt = std::move(receipt);
  }
  result.totalDurationMs = published.totalDurationMs;
  for (const auto& phase : published.phaseDurationsMs)
    result.phaseDurationsMs.emplace_back(phase.first, phase.second);
  for (const auto& replica : published.replicas) {
    RepoReplicaResult mapped;
    mapped.targetId = replica.repoNode;
    mapped.state = replica.state == "COMMITTED" ? RepoTargetState::COMMITTED
                                                 : RepoTargetState::FAILED;
    mapped.receiptId = replica.receiptId;
    mapped.message = replica.errorCode;
    // Collect the receipt before the copy is moved into the result.
    if (!mapped.receiptId.empty())
      result.receiptIds.push_back(mapped.receiptId);
    result.replicas.push_back(std::move(mapped));
  }
  return result;
}

RepoPublishResult
RepoClient::publishData(const RepoDataPublication& input,
                        const RepoOperationOptions& options)
{
  return publishDataImpl(input, nullptr, options);
}

RepoPreparedManifest::RepoPreparedManifest(
  ndn_service_framework::ManifestPublication&& publication)
  : m_publication(
      std::make_unique<ndn_service_framework::ManifestPublication>(std::move(publication)))
{
  if (m_publication->packets().empty()) {
    throw std::invalid_argument("prepared Repo manifest has no packets");
  }
  ndn::util::Sha256 digest;
  for (const auto& packet : m_publication->packets()) {
    const auto& wire = packet.wireEncode();
    digest.update({wire.data(), wire.size()});
  }
  m_wireSha256 = toLowerHex(digest.toString());
}

RepoPreparedManifest::RepoPreparedManifest(RepoPreparedManifest&&) noexcept = default;
RepoPreparedManifest::~RepoPreparedManifest() = default;

RepoPublishResult
RepoClient::publishPreparedManifest(
  const RepoDataPublication& input, const ndn_service_framework::ManifestPublication& prepared,
  const RepoOperationOptions& options)
{
  return publishDataImpl(input, &prepared, options);
}

RepoPublishResult
RepoClient::publishPreparedManifest(
  const RepoDataPublication& input, ndn_service_framework::ManifestPublication&& prepared,
  const RepoOperationOptions& options)
{
  auto owned = std::make_unique<ndn_service_framework::ManifestPublication>(std::move(prepared));
  return publishDataImpl(input, owned.get(), options, &owned);
}

RepoPublishResult
RepoClient::publishPreparedManifest(const RepoDataPublication& input, RepoPreparedManifest prepared,
                                    const RepoOperationOptions& options)
{
  if (!prepared.m_publication) {
    throw std::invalid_argument("prepared Repo manifest has no packets");
  }
  return publishDataImpl(input, prepared.m_publication.get(), options, &prepared.m_publication,
                         &prepared.m_wireSha256);
}

RepoPublishResult
RepoClient::publishProducerObject(const RepoDataPublication& input,
                                 const RepoOperationOptions& options)
{
  const auto& object = *input.object;
  if (!object.nextPayload || object.payloadBytes == 0 || object.payloadBytes > REPO_USER_STORAGE_OBJECT_MAX_BYTES ||
      object.prefix.empty()) {
    throw std::invalid_argument("publishData requires a bounded producer payload");
  }
  const ndn::Name producer(input.producerIdentity);
  const ndn::Name objectPrefix(object.prefix);
  // A Producer signs its own namespace, so the object must sit strictly below it and
  // the publishing User must be that Producer.
  if (producer.empty() || !producer.isPrefixOf(objectPrefix) || producer == objectPrefix)
    throw std::invalid_argument("publishData producer does not own the object prefix");
  if (m_impl->user->getName() != producer)
    throw std::invalid_argument("publishData publishes only this client's own namespace");

  // Read the payload once: the signed manifest carries exactly these bytes, so a
  // source drained twice would sign one set and send another.
  const auto maxSources =
    static_cast<std::size_t>(ndn_service_framework::SegmentManifestVerifier::MAX_SOURCE_PACKETS);
  std::vector<ndn::ConstBufferPtr> segments;
  std::uint64_t payloadBytes = 0;
  ndn::util::Sha256 payloadDigest;
  while (true) {
    requireLiveDeadline(options.deadline, "publishData");
    if (options.requireCurrent) options.requireCurrent();
    std::vector<uint8_t> chunk;
    if (!object.nextPayload(chunk))
      break;
    if (chunk.empty() || chunk.size() > ndn::MAX_NDN_PACKET_SIZE)
      throw std::invalid_argument("publishData payload chunk exceeds its bound");
    if (chunk.size() > object.payloadBytes - payloadBytes)
      throw std::invalid_argument("publishData payload size does not match its declaration");
    if (segments.size() == maxSources)
      throw std::invalid_argument("publishData payload needs one manifest-sized group");
    payloadBytes += chunk.size();
    payloadDigest.update(ndn::span<const uint8_t>(chunk.data(), chunk.size()));
    segments.push_back(std::make_shared<const ndn::Buffer>(chunk.begin(), chunk.end()));
  }
  requireLiveDeadline(options.deadline, "publishData");
  if (options.requireCurrent) options.requireCurrent();
  if (payloadBytes == 0 || payloadBytes != object.payloadBytes)
    throw std::invalid_argument("publishData payload size does not match its declaration");
  if (!object.payloadDigest.empty()) {
    const auto actual = toLowerHex(payloadDigest.toString());
    const auto declared = canonicalSha256Digest(object.payloadDigest);
    if (declared != "sha256:" + actual)
      throw std::invalid_argument("publishData payload does not match its declared digest");
  }
  if (segments.size() < 2)
    throw std::invalid_argument("publishData payload needs one manifest-sized group");

  ndn_service_framework::SegmentManifestScope scope{producer, objectPrefix};
  {
    // Same binding a caller-packed scope computes, so an internally prepared
    // publication and an explicit one describe one transport identity.
    const auto& encodedPrefix = scope.objectPrefix.wireEncode();
    ndn::util::Sha256 hasher;
    hasher.update(ndn::span<const uint8_t>(encodedPrefix.data(), encodedPrefix.size()));
    const auto digest = hasher.computeDigest();
    std::copy(digest->begin(), digest->end(), scope.bindingDigest.begin());
  }
  const auto sourceCount = static_cast<std::uint32_t>(segments.size());
  auto prepared = std::make_unique<ndn_service_framework::ManifestPublication>(
    m_impl->user->prepareManifestPublication(scope,
      {sourceCount, REPO_USER_STORAGE_OBJECT_MAX_BYTES, sourceCount}, segments, {},
      ndn::time::seconds(60)));
  const auto& publication = *prepared;

  // The grant authorizes the root this publication will produce. That root is a
  // function of the object prefix alone, so it is known before anything is signed:
  // a caller therefore never has to prepare first just to learn the name.
  const auto rootName = publication.scope().rootName().toUri(ndn::name::UriFormat::ALTERNATE);
  auto grant = input.grantId;
  auto ownerIdentity = input.ownerIdentity;
  auto ownerEpoch = input.ownerEpoch;
  if (grant.empty()) {
    RepoWriteAuthorization authorization;
    authorization.target = input.target;
    authorization.writerIdentity = producer.toUri(ndn::name::UriFormat::ALTERNATE);
    authorization.objectName = rootName;
    authorization.grantId = "publish-" + rootName;
    authorization.expiresAtMs = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()) +
      static_cast<std::uint64_t>(std::max(1, remainingMs(options.deadline)));
    const auto issued = authorizeWrite(authorization, options);
    grant = issued.grantId;
    ownerIdentity = issued.ownerIdentity;
    ownerEpoch = issued.ownerEpoch;
  }

  auto request = makeManifestInsertRequest(publication, producer,
    input.idempotencyKey.empty() ? "publish-" + rootName : input.idempotencyKey,
    input.generation == 0 ? 1 : input.generation,
    RepoUserStorageBinding{1, ownerIdentity, grant, ownerEpoch});
  request.schemaVersion = input.compactSegmentManifestInsert ? 4 : 3;
  if (publication.packets().size() != request.reference.packetSetMetadata->packetNames.size())
    throw std::logic_error("prepared manifest and its index disagree");

  constexpr int PUBLICATION_ACK_COLLECTION_MS = 1000;
  const auto target = m_impl->target(input.target);
  const auto manifest = commitOriginalPacketPublication(
    *m_impl->user, target, request, {}, {}, PUBLICATION_ACK_COLLECTION_MS,
    remainingMs(options.deadline), options.requireCurrent, prepared.get(), &prepared,
    nullptr, m_impl->retainedWriterWireBytes);
  RepoPublishResult result;
  RepoPacketSetResult committedSet;
  committedSet.objectName = manifest.objectName;
  committedSet.packetNames = manifest.packetNames;
  committedSet.wireBytes = manifest.size;
  committedSet.wireDigest = canonicalSha256Digest("sha256:" + manifest.sha256);
  committedSet.generation = manifest.generation;
  committedSet.operationId = manifest.operationId;
  committedSet.lifecycleState = manifest.lifecycleState;
  result.packetSet = std::move(committedSet);
  result.state = RepoPublishState::COMMITTED;
  return result;
}

RepoPublishResult
RepoClient::publishDataImpl(const RepoDataPublication& input,
                            const ndn_service_framework::ManifestPublication* prepared,
                            const RepoOperationOptions& options,
                            std::unique_ptr<ndn_service_framework::ManifestPublication>* owner,
                            const std::string* preparedDigest)
{
  Impl::Ticket ticket(m_impl.get(), __func__);
  if (!m_impl)
    throw RepoClientError("CLOSED", "RepoClient is closed", "publishData");
  requireLiveDeadline(options.deadline, "publishData");
  if (!m_impl->user)
    throw RepoClientError("UNSUPPORTED",
                          "original-Data publication requires a persistent client",
                          "publishData");
  if (input.producerIdentity.empty())
    throw std::invalid_argument("publishData requires the Producer namespace");
  // Ordinary publication: the Producer hands over its application payload and the
  // client prepares and signs the Segment Manifest that carries it. The grant must
  // name the root this preparation produces, so preparation happens before INSERT.
  if (input.object) {
    if (input.packets || prepared || input.segmentManifest || input.packetSetManifest)
      throw std::invalid_argument("publishData requires exactly one publication source");
    return publishProducerObject(input, options);
  }
  if (!input.segmentManifest)
    requireWireVerifier(input.verifyWire, "publishData");
  if (!input.packets || (!prepared && !input.packets->next))
    throw std::invalid_argument("publishData requires a packet source");
  if (prepared && (!input.segmentManifest || input.packets->next))
    throw std::invalid_argument("prepared publication requires a manifest scope and no wire source");
  const auto& source = *input.packets;
  if (source.packetNames.empty() ||
      source.packetOffsets.size() != source.packetNames.size() + 1 ||
      source.packetOffsets.front() != 0 ||
      source.packetOffsets.back() != source.expectedWireBytes)
    throw std::invalid_argument("publishData requires complete packet geometry");

  static const std::string digestPrefix = "sha256:";
  const auto& digest = source.expectedDigest;
  if (digest.size() <= digestPrefix.size() ||
      digest.compare(0, digestPrefix.size(), digestPrefix) != 0)
    throw std::invalid_argument("publishData requires a sha256 wire digest");

  RepoUserStorageInsertRequest request;
  // The Repo types operation ids as sha256 digests: STATUS and operation inspection reject
  // anything else, so an arbitrary idempotency key would publish successfully and then be
  // unrecoverable. Derive a digest when the caller's key is not already one.
  const auto isDigestForm = [] (const std::string& value) {
    return value.size() == 64 &&
      std::all_of(value.begin(), value.end(), [] (unsigned char character) {
        return std::isxdigit(character) != 0;
      });
  };
  if (isDigestForm(input.idempotencyKey)) {
    request.operationId = input.idempotencyKey;
  }
  else {
    const auto material = input.idempotencyKey.empty()
      ? "publish-" + source.packetNames.front() : input.idempotencyKey;
    const std::vector<uint8_t> bytes(material.begin(), material.end());
    ndn::util::Sha256 digest;
    digest.update(bytes);
    request.operationId = digest.toString();
    for (auto& character : request.operationId)
      character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
  }
  request.generation = input.generation;
  request.reference.objectName = source.packetNames.front();
  // The packet set belongs to the Producer namespace the caller declares. The
  // common parent of the first name is not a substitute: a certificate carried as
  // the final packet lives under the Producer key name, not under the payload's
  // parent, and a multi-object stream shares the Producer prefix, not a parent.
  request.reference.dataPrefix = input.producerIdentity;
  if (input.compactSegmentManifestInsert && !input.segmentManifest) {
    throw std::invalid_argument("compact INSERT requires a segment manifest");
  }
  if (input.segmentManifest) {
    const auto& scope = *input.segmentManifest;
    if (scope.producer != m_impl->user->getName() ||
        scope.producer != ndn::Name(input.producerIdentity) ||
        scope.rootName() != ndn::Name(request.reference.objectName) ||
        !scope.producer.isPrefixOf(scope.objectPrefix) ||
        scope.producer == scope.objectPrefix) {
      throw std::invalid_argument("publishData received a mismatched segment manifest scope");
    }
    request.schemaVersion = input.compactSegmentManifestInsert ? 4 : 3;
    request.segmentManifestBinding = scope.bindingDigest;
    request.reference.dataPrefix = scope.objectPrefix.toUri(ndn::name::UriFormat::CANONICAL);
    request.reference.forwardingHint = scope.producer.toUri(ndn::name::UriFormat::CANONICAL);
  }
  request.reference.expectedSize = source.expectedWireBytes;
  request.reference.expectedSha256 = canonicalSha256Digest(digest).substr(digestPrefix.size());
  request.reference.objectType = "original-packet-set";
  RepoObjectManifest packetSet;
  if (input.packetSetManifest) {
    // Preserve the caller's manifest: it carries protection, codec and root fields that
    // a geometry-only reconstruction would drop.
    packetSet = *input.packetSetManifest;
    if (packetSet.objectName != source.packetNames.front() ||
        packetSet.size != source.expectedWireBytes ||
        canonicalSha256Digest("sha256:" + packetSet.sha256) != canonicalSha256Digest(digest))
      throw std::invalid_argument(
        "publishData received a manifest that does not match the packet source");
    // The comparison above is canonical, but the Repo compares the manifest's digest as a
    // string, so send the canonical spelling rather than the caller's casing.
    packetSet.sha256 = canonicalSha256Digest("sha256:" + packetSet.sha256).substr(7);
  }
  else {
    packetSet.objectName = source.packetNames.front();
    packetSet.objectType = "original-packet-set";
    packetSet.sha256 = canonicalSha256Digest(digest).substr(digestPrefix.size());
    packetSet.size = source.expectedWireBytes;
    packetSet.segmentCount = static_cast<uint32_t>(source.packetNames.size());
    packetSet.packetNames = source.packetNames;
    packetSet.packetOffsets = source.packetOffsets;
    packetSet.generation = input.generation;
    packetSet.operationId = request.operationId;
    packetSet.lifecycleState = "COMMITTED";
    // Deliberately no dataPrefix here: the Repo reads a non-empty prefix on the metadata as
    // "the first packet's content is an encrypted envelope" and would try to decode it.
  }
  request.reference.packetSetMetadata = std::move(packetSet);
  request.storageBinding.ownerIdentity = input.ownerIdentity;
  request.storageBinding.grantId = input.grantId;
  request.storageBinding.ownerEpoch = input.ownerEpoch;

  const auto nextPacket = [next = source.next]() -> std::optional<std::vector<uint8_t>> {
    std::vector<uint8_t> wire;
    if (!next(wire))
      return std::nullopt;
    return wire;
  };
  const auto verifier = input.verifyWire;
  const auto verifySignature = [verifier](const ndn::Data& packet) {
    const auto& wire = packet.wireEncode();
    return verifier && (*verifier)(std::vector<uint8_t>(wire.begin(), wire.end()));
  };
  const auto target = m_impl->target(input.target);
  // Original-packet publication carries a large request payload and its ACK
  // travels through the SVS request path, so the collection window must cover
  // the sync latency rather than only the local round trip.
  constexpr int PUBLICATION_ACK_COLLECTION_MS = 1000;
  const auto manifest = commitOriginalPacketPublication(
    *m_impl->user, target, request, nextPacket, verifySignature,
    PUBLICATION_ACK_COLLECTION_MS, remainingMs(options.deadline), options.requireCurrent,
    prepared, owner, preparedDigest, m_impl->retainedWriterWireBytes);
  RepoPublishResult result;
  // Deliberately no operationReference: the Repo's status service does not resolve an insert
  // operation by id (`repo-publish-operation-not-found`), so handing the caller an id it
  // cannot inspect would be worse than reporting none.
  RepoPacketSetResult committedSet;
  committedSet.objectName = manifest.objectName;
  committedSet.packetNames = manifest.packetNames;
  committedSet.wireBytes = manifest.size;
  committedSet.wireDigest = canonicalSha256Digest("sha256:" + manifest.sha256);
  committedSet.generation = manifest.generation;
  committedSet.operationId = manifest.operationId;
  committedSet.lifecycleState = manifest.lifecycleState;
  result.packetSet = std::move(committedSet);
  result.state = RepoPublishState::COMMITTED;
  return result;
}

RepoFetchResult
RepoClient::fetchFile(const RepoFileFetch& input,
                      const RepoOperationOptions& options) const
{
  Impl::Ticket ticket(m_impl.get(), __func__);
  if (!m_impl)
    throw RepoClientError("CLOSED", "RepoClient is closed", "fetchFile");
  requireLiveDeadline(options.deadline, "fetchFile");
  if (options.requireCurrent)
    throw RepoClientError("UNSUPPORTED",
                          "fetchFile cannot propagate a cancellation check: "
                          "the file transfer entry point takes no cancellation check", "fetchFile");
  if (!m_impl->file)
    throw RepoClientError("UNSUPPORTED",
                          "fetchFile requires a file client; this client was opened data-only",
                          "fetchFile");
  if (input.targetPath.empty())
    throw std::invalid_argument("fetchFile requires a destination path");
  // A handle and a reference describe the same object from different states; accepting both or
  // neither would leave the target ambiguous.
  if (input.handle.has_value() == input.reference.has_value())
    throw std::invalid_argument(
      "fetchFile requires exactly one of a committed handle or a file reference");
  if (input.hasRange) {
    if (input.hasRange && input.rangeLengthBytes == 0)
      throw std::invalid_argument("fetchFile requires a non-zero range length");
    const auto* file = input.reference ? &*input.reference : nullptr;
    if (file == nullptr)
      throw std::invalid_argument("a ranged fetch requires a file reference");
    const auto bytes = m_impl->file->readCommittedFileRange(
      toArtifactReference(*file), input.rangeOffsetBytes, input.rangeLengthBytes,
      options.deadline);
    // Write through a temporary in the same directory so a failed range read cannot
    // leave a truncated file where the caller expects content.
    const std::filesystem::path destination(input.targetPath);
    const auto temporary = destination.string() + ".ndnsf-range.tmp";
    {
      std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
      if (!output)
        throw std::runtime_error("fetchFile cannot open the temporary destination");
      output.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
      output.close();
      if (!output)
        throw std::runtime_error("fetchFile cannot write the temporary destination");
    }
    std::error_code renameError;
    std::filesystem::rename(temporary, destination, renameError);
    if (renameError)
      throw std::runtime_error("fetchFile cannot install the range destination: " +
                               renameError.message());
    RepoFetchResult result;
    result.bytesWritten = bytes.size();
    // A range is not a whole-file check: never report a verified digest from it.
    result.digestVerified = false;
    result.contentDigest = file->contentDigest;
    result.digestAlgorithm = file->digestAlgorithm;
    return result;
  }
  std::error_code error;
  RepoFetchResult result;
  if (input.handle && !m_impl->user) {
    // The in-app engine exposes handle fetch as Persistent-only; the facade
    // keeps mode parity by resolving the handle's reference instead of
    // silently rejecting a call the caller made through the same entry.
    const auto* file = std::get_if<FileReference>(&input.handle->reference);
    if (!file)
      throw RepoClientError("UNSUPPORTED", "in-app fetch requires a file reference",
                            "fetchFile");
    withEngineErrorTranslation("fetchFile", [&] {
      m_impl->file->fetchFile(toArtifactReference(*file), input.targetPath);
    });
    result.contentDigest = file->contentDigest;
    result.digestAlgorithm = file->digestAlgorithm;
    std::error_code sizeError;
    result.bytesWritten = static_cast<uint64_t>(
      std::filesystem::file_size(input.targetPath, sizeError));
    if (sizeError)
      result.bytesWritten = 0;
    // The engine verified the committed payload before writing it, so those bytes are
    // verified even though the transport did not do a second copy check.
    result.bytesVerified = result.bytesWritten;
  }
  else if (input.handle) {
    const auto fetched = withEngineErrorTranslation("fetchFile", [&] {
      return m_impl->file->fetchFile(
        toArtifactHandle(*input.handle), input.targetPath,
        std::max(1, remainingMs(options.deadline)));
    });
    result.bytesWritten = fetched.bytesTransferred;
    result.bytesVerified = fetched.bytesVerified;
    result.totalElapsedMs = fetched.totalElapsedMs;
    for (const auto& attempt : fetched.attempts) {
      RepoFetchAttempt mapped;
      mapped.sourceId = attempt.repoNode;
      mapped.outcome = attempt.outcome;
      mapped.failureClass = attempt.failureClass;
      mapped.elapsedMs = attempt.elapsedMs;
      mapped.bytesTransferred = attempt.bytesTransferred;
      mapped.bytesVerified = attempt.bytesVerified;
      result.attemptedSources.push_back(attempt.repoNode);
      result.attempts.push_back(std::move(mapped));
    }
    result.contentDigest = fetched.reference.contentDigest;
    result.digestAlgorithm = fetched.reference.digestAlgorithm;
    result.digestVerified = fetched.bytesVerified == fetched.reference.sizeBytes;
  }
  else if (input.reference) {
    withEngineErrorTranslation("fetchFile", [&] {
      m_impl->file->fetchFile(toArtifactReference(*input.reference), input.targetPath);
    });
    result.contentDigest = input.reference->contentDigest;
    result.digestAlgorithm = input.reference->digestAlgorithm;
    result.bytesWritten = static_cast<uint64_t>(std::filesystem::file_size(
      input.targetPath, error));
    if (error)
      result.bytesWritten = 0;
  }
  else {
    throw std::invalid_argument("fetchFile requires a reference or a handle");
  }
  result.digestVerified = true;
  return result;
}

RepoDataFetchResult
RepoClient::fetchData(const RepoDataFetch& input,
                      const RepoOperationOptions& options) const
{
  Impl::Ticket ticket(m_impl.get(), __func__);
  if (!m_impl)
    throw RepoClientError("CLOSED", "RepoClient is closed", "fetchData");
  requireLiveDeadline(options.deadline, "fetchData");
  // Inputs this mode cannot honour are refused instead of being ignored: a caller that
  // asked for a range or a segmented object must not receive the whole set silently.
  if (input.hasRange)
    throw RepoClientError("UNSUPPORTED",
                          "original-Data retrieval has no ranged mode", "fetchData");
  if (input.object)
    throw RepoClientError("UNSUPPORTED",
                          "original-Data retrieval does not resolve segmented object references",
                          "fetchData");
  if (!m_impl->user)
    throw RepoClientError("UNSUPPORTED",
                          "original-Data retrieval requires a persistent client",
                          "fetchData");
  if (input.operationLifetime && (input.ownerClaim || input.manifestBound))
    throw RepoClientError("UNSUPPORTED", "owner lease requires a named packet read", "fetchData");
  // A caller that supplies the manifest scope asks the client to check the root,
  // pages and segments itself. Only the historical exact-packet paths still need a
  // caller-owned per-packet verifier.
  const bool scopedManifest = input.ownerClaim
    ? bool(input.ownerClaim->segmentManifest)
    : input.manifestBound && bool(input.manifestBound->segmentManifest);
  if (!scopedManifest)
    requireWireVerifier(input.verifyWire, "fetchData");
  requireLiveDeadline(options.deadline, "fetchData");
  if (input.ownerClaim) {
    // Owner-claim mode: RepoClient mints the proof only after matching the
    // manifest, every indexed packet and the ordered wire digest.
    const auto& claim = *input.ownerClaim;
    RepoUserStoragePacketSetFetchLimits limits;
    limits.ackCollectionTimeMs = claim.ackCollectionTimeMs;
    limits.maxPacketCount = claim.maxPacketCount;
    limits.maxPacketWireBytes = claim.maxPacketWireBytes;
    limits.maxManifestWireBytes = claim.maxManifestWireBytes;
    limits.manifestFetchWindow = claim.manifestFetchWindow;
    const auto verifier = input.verifyWire;
    const auto verifyPacket = [verifier](const ndn::Data& packet) {
      const auto& wire = packet.wireEncode();
      return verifier && (*verifier)(std::vector<uint8_t>(wire.begin(), wire.end()));
    };
    const auto scope = claim.segmentManifest ? std::optional(*claim.segmentManifest) : std::nullopt;
    auto verified = RepoClient::fetchOriginalDataPacketSetFromUserStorage(
      *m_impl->user, m_impl->target(claim.target), claim.objectName,
      verifyPacket, std::max(1, remainingMs(options.deadline)), limits,
      options.requireCurrent, scope);
    RepoDataFetchResult result;
    result.wireBytes = 0;
    for (const auto& wire : verified.packetWires())
      result.wireBytes += wire.size();
    result.packets = verified.packetWires();
    result.digestVerified = true;
    result.wireDigest = canonicalSha256Digest("sha256:" + verified.manifest().sha256);
    result.ownerPacketSet = std::shared_ptr<const VerifiedRepoUserStoragePacketSetV1>(
      new VerifiedRepoUserStoragePacketSetV1(std::move(verified)));
    return result;
  }

  if (input.manifestBound) {
    const auto& bound = *input.manifestBound;
    if (!bound.manifest)
      throw std::invalid_argument("manifestBound requires the committed manifest");
    // The caller owns the committed manifest; Repo only transfers those packets.
    RepoDataReference reference;
    reference.objectName = bound.objectName;
    reference.dataPrefix = bound.dataPrefix;
    reference.expectedSize = bound.expectedWireBytes;
    reference.expectedSha256 = bound.expectedSha256;
    reference.forwardingHint = bound.producerIdentity;
    reference.packetSetMetadata = *bound.manifest;
    RepoUserStoragePacketSetFetchLimits limits;
    limits.ackCollectionTimeMs = bound.ackCollectionTimeMs;
    limits.maxPacketCount = bound.maxPacketCount;
    limits.maxPacketWireBytes = bound.maxPacketWireBytes;
    limits.maxManifestWireBytes = bound.maxManifestWireBytes;
    const auto verifier = input.verifyWire;
    const auto verifyPacket = [verifier](const ndn::Data& packet) {
      const auto& wire = packet.wireEncode();
      return verifier && (*verifier)(std::vector<uint8_t>(wire.begin(), wire.end()));
    };
    // The scope the caller attached to the committed manifest decides the transport
    // path: a scoped read is verified from the Producer root, an unscoped historical
    // read keeps its per-packet verifier.
    const auto scope = bound.segmentManifest
      ? std::optional(*bound.segmentManifest) : std::nullopt;
    if (scope) {
      if (scope->producer != ndn::Name(bound.producerIdentity) ||
          scope->rootName() != ndn::Name(reference.objectName)) {
        throw std::invalid_argument(
          "manifestBound received a scope that does not match the committed manifest");
      }
    }
    auto wires = RepoClientCompat::fetchOriginalDataPacketSet(
      *m_impl->user, reference, verifyPacket, remainingMs(options.deadline), limits,
      options.requireCurrent, scope);
    RepoDataFetchResult result;
    // The caller's own manifest is a commitment, so report what was checked instead of
    // handing back bytes with no verdict: the ordered-wire digest and the declared size.
    ndn::util::Sha256 digest;
    for (auto& wire : wires) {
      digest.update(wire);
      result.wireBytes += wire.size();
      result.packets.push_back(std::move(wire));
    }
    result.wireDigest = canonicalSha256Digest("sha256:" + digest.toString());
    if (bound.expectedWireBytes != 0 && result.wireBytes != bound.expectedWireBytes)
      throw RepoClientError("SIZE_MISMATCH",
                            "fetched packet set does not have the declared wire size",
                            "fetchData");
    if (!bound.expectedSha256.empty()) {
      // The manifest carries a bare hex digest; wireDigest is prefixed, so compare the two
      // in the same spelling.
      result.digestVerified =
        result.wireDigest == canonicalSha256Digest("sha256:" + bound.expectedSha256);
      if (!result.digestVerified)
        throw RepoClientError("DIGEST_MISMATCH",
                              "fetched wires do not match the committed manifest digest",
                              "fetchData");
    }
    return result;
  }

  std::vector<std::string> orderedNames;
  uint64_t wireBudget = 0;
  std::string expectedDigest;
  if (input.packets) {
    orderedNames = input.packets->packetNames;
    wireBudget = input.packets->wireBytes;
    expectedDigest = input.packets->wireDigest;
  }
  else {
    orderedNames = input.packetNames;
    wireBudget = input.maxWireBytes;
  }
  if (orderedNames.empty() || wireBudget == 0)
    throw std::invalid_argument("fetchData requires names and a wire budget");
  std::vector<ndn::Name> names;
  names.reserve(orderedNames.size());
  for (const auto& name : orderedNames)
    names.emplace_back(name);
  const auto& reference = input.packets;

  const auto verifier = input.verifyWire;
  const auto verifyPacket = [verifier](const ndn::Data& packet) {
    const auto& wire = packet.wireEncode();
    return (*verifier)(std::vector<uint8_t>(wire.begin(), wire.end()));
  };
  const auto timeoutMs = remainingMs(options.deadline);
  if (timeoutMs == 0)
    throw RepoClientError("DEADLINE_EXPIRED", "named packet read deadline passed", "fetchData");
  // A cancellation guard can own borrowed transport state independently of the explicit lease.
  // Both must survive queued Face binding and fetch callbacks after the caller stops waiting.
  auto callbackLifetime = input.operationLifetime;
  if (options.requireCurrent) {
    callbackLifetime = std::make_shared<std::pair<std::function<void()>, std::shared_ptr<void>>>(
      options.requireCurrent, std::move(callbackLifetime));
  }
  std::vector<std::vector<uint8_t>> wires;
  try {
    wires = RepoClientCompat::fetchOriginalDataPackets(
      m_impl->user, m_impl->target(input.target), names, wireBudget,
      verifyPacket, timeoutMs, options.requireCurrent, std::move(callbackLifetime));
  }
  catch (const std::runtime_error& error) {
    const std::string message(error.what());
    if (message == "repo-original-packet-fetch-deadline" ||
        message == "repo-original-packet-set-face-deadline")
      throw RepoClientError("DEADLINE_EXPIRED", error.what(), "fetchData");
    throw;
  }
  RepoDataFetchResult result;
  result.wireBytes = 0;
  ndn::util::Sha256 digest;
  for (auto& wire : wires) {
    digest.update(wire);
    result.wireBytes += wire.size();
    result.packets.push_back(std::move(wire));
  }
  result.wireDigest = canonicalSha256Digest("sha256:" + digest.toString());
  if (reference && reference->wireBytes != 0 && result.wireBytes != reference->wireBytes)
    throw RepoClientError("SIZE_MISMATCH",
                          "retrieved wires do not have the exact declared size", "fetchData");
  if (reference && !reference->wireDigest.empty()) {
    // Hex case is a rendering detail, not a different digest: compare canonical
    // forms so a correct packet set with a lowercase commitment still verifies.
    result.digestVerified =
      result.wireDigest == canonicalSha256Digest(reference->wireDigest);
    if (!result.digestVerified)
      throw RepoClientError("DIGEST_MISMATCH",
                            "retrieved wires do not match the packet set digest",
                            "fetchData");
  }
  return result;
}

RepoWriteGrant
RepoClient::authorizeWrite(const RepoWriteAuthorization& input,
                           const RepoOperationOptions& options)
{
  Impl::Ticket ticket(m_impl.get(), __func__);
  if (!m_impl)
    throw RepoClientError("CLOSED", "RepoClient is closed", "authorizeWrite");
  requireLiveDeadline(options.deadline, "authorizeWrite");
  if (!m_impl->user)
    throw RepoClientError("UNSUPPORTED",
                          "write authorization requires a persistent client",
                          "authorizeWrite");
  if (input.objectName.empty() || input.writerIdentity.empty() ||
      input.target.providerIdentity.empty())
    throw std::invalid_argument("authorizeWrite requires target, writer and object");
  RepoUserStorageGrantRequest request;
  request.grantId = input.grantId.empty() ? ("grant-" + input.objectName) : input.grantId;
  request.writerIdentity = input.writerIdentity;
  request.objectName = input.objectName;
  request.expiresAtMs = input.expiresAtMs;
  const auto encoded = request.toJson();
  const auto target = m_impl->target(input.target);
  std::vector<uint8_t> wire;
  try {
    wire = requestTargetedReply(*m_impl->user, ndn::Name(target.providerIdentity),
      makeRepoServiceName(ndn::Name(target.servicePrefix), "USER_STORAGE_GRANT"),
      toBytes(encoded), std::max(1, remainingMs(options.deadline)), options.requireCurrent,
      "repo-request-timeout: grant response was not delivered");
  }
  catch (const TargetedReplyFailure& error) {
    if (error.deadlineExpired)
      throw RepoClientError("DEADLINE_EXPIRED", "write authorization deadline passed",
                            "authorizeWrite");
    throw RepoClientError("GRANT_FAILED", error.what(), "authorizeWrite");
  }
  const auto reply = RepoUserStorageGrantReply::fromJson(
    std::string(wire.begin(), wire.end()));
  reply.validateExpected(target,
                         m_impl->user->getName().toUri(ndn::name::UriFormat::ALTERNATE),
                         request);
  RepoWriteGrant grant;
  grant.ownerIdentity = reply.grant.ownerIdentity;
  grant.writerIdentity = reply.grant.writerIdentity;
  grant.objectName = reply.grant.objectName;
  grant.target = input.target;
  grant.grantId = reply.grant.grantId;
  grant.ownerEpoch = reply.grant.ownerEpoch;
  grant.expiresAtMs = reply.grant.expiresAtMs;
  return grant;
}

RepoInspection
RepoClient::inspect(const RepoInspectionRequest& input,
                    const RepoOperationOptions& options) const
{
  Impl::Ticket ticket(m_impl.get(), __func__);
  if (!m_impl)
    throw RepoClientError("CLOSED", "RepoClient is closed", "inspect");
  requireLiveDeadline(options.deadline, "inspect");
  if (options.requireCurrent)
    throw RepoClientError("UNSUPPORTED",
                          "inspect cannot propagate a cancellation check: "
                          "inspection takes no cancellation check", "inspect");
  if (!m_impl->file)
    throw RepoClientError("UNSUPPORTED",
                          "inspect requires a file client; this client was opened data-only",
                          "inspect");
  RepoInspection inspection;
  inspection.observedAt = std::chrono::system_clock::now();
  inspection.observedAtMs = static_cast<uint64_t>(std::chrono::duration_cast<
    std::chrono::milliseconds>(inspection.observedAt.time_since_epoch()).count());
  inspection.probeKind = "local-payload";
  inspection.observerId = m_impl->user ? m_impl->user->getName().toUri() : std::string("in-app");
  if (input.kind == RepoInspectionRequest::Kind::OBJECT && input.object && !m_impl->user) {
    const auto* file = std::get_if<FileReference>(&input.object->reference);
    if (!file)
      throw RepoClientError("UNSUPPORTED", "in-app inspection requires a file reference",
                            "inspect");
    // A local commit record is a catalog entry, not proof that the payload is still
    // there: probe one byte of the committed range to answer for the object.
    if (!m_impl->file->lookupLocalCommit(toArtifactReference(*file))) {
      inspection.availability = RepoInspection::Availability::UNAVAILABLE;
    }
    else {
      try {
        m_impl->file->readCommittedFileRange(toArtifactReference(*file), 0, 1,
                                             options.deadline);
        inspection.availability = RepoInspection::Availability::AVAILABLE;
      }
      catch (const std::exception&) {
        inspection.availability = RepoInspection::Availability::UNAVAILABLE;
      }
    }
    inspection.handle = input.object;
    inspection.storedBytes = file->sizeBytes;
    return inspection;
  }
  if (input.kind == RepoInspectionRequest::Kind::OBJECT && input.object) {
    const auto report = withEngineErrorTranslation("inspect", [&] {
      return m_impl->file->checkAvailability(
        toArtifactHandle(*input.object), "metadata",
        std::max(1, remainingMs(options.deadline)));
    });
    // Availability is a statement about the object, not about the node: a reachable
    // Repo that does not hold the object, or whose presence probe is unknown, must not
    // be reported as available. Integrity, when checked, decides against it.
    // Aggregate over every replica before deciding: stopping at the first location
    // makes the answer depend on the order the Repo listed them in.
    // Carry the engine's own freshness: a reachable answer that is already stale must not
    // look like a current one.
    if (!report.locations.empty()) {
      inspection.observedAtMs = report.locations.front().observedAtMs;
      inspection.validUntilMs = report.locations.front().validUntilMs;
      inspection.probeKind = report.locations.front().probeKind;
    }
    bool anyPresent = false;
    bool anyAbsent = false;
    bool anyFailed = false;
    for (const auto& location : report.locations) {
      if (location.integrity == "FAILED")
        anyFailed = true;
      if (location.objectPresence == "PRESENT")
        anyPresent = true;
      if (location.objectPresence == "ABSENT" || location.objectPresence == "PARTIAL")
        anyAbsent = true;
    }
    inspection.availability = RepoInspection::Availability::UNKNOWN;
    if (anyFailed)
      inspection.availability = RepoInspection::Availability::UNAVAILABLE;
    else if (anyPresent)
      inspection.availability = RepoInspection::Availability::AVAILABLE;
    else if (anyAbsent)
      inspection.availability = RepoInspection::Availability::UNAVAILABLE;
    inspection.handle = input.object;
    inspection.storedBytes = input.object->reference.index() == 0
      ? std::optional<uint64_t>(std::get<FileReference>(input.object->reference).sizeBytes)
      : std::nullopt;
    return inspection;
  }
  // Inspection options the facade cannot honour are refused rather than ignored: a caller
  // that asked for a liveness probe must not receive a metadata answer that looks live.
  if (!input.nodeId.empty() || input.probeLiveness || !input.probeMetadata)
    throw RepoClientError(
      "UNSUPPORTED",
      "inspection takes no node id, no liveness probe and always probes metadata",
      "inspect");
  if (input.kind == RepoInspectionRequest::Kind::OPERATION) {
    if (!m_impl->user)
      throw RepoClientError("UNSUPPORTED",
                            "operation inspection requires a persistent client", "inspect");
    if (input.operationReference.empty() || !input.operationSeed)
      throw std::invalid_argument(
        "operation inspection requires the operation id and its seed target");
    PublishOperationHandle handle;
    handle.operationId = input.operationReference;
    handle.seed = m_impl->target(*input.operationSeed);
    const auto status = withEngineErrorTranslation("inspect", [&] {
      return m_impl->file->getPublishStatus(handle,
                                            std::max(1, remainingMs(options.deadline)));
    });
    // A status answers how the operation is doing, not whether the object is available.
    inspection.availability = RepoInspection::Availability::UNKNOWN;
    inspection.lifecycleState = status.state;
    inspection.claimStillCurrent = false;
    return inspection;
  }
  if (input.kind == RepoInspectionRequest::Kind::RECEIPT) {
    if (!input.object) {
      // A receipt id alone cannot be bound to an object or a target, so the result is
      // a history record at best; do not claim the object is currently available.
      inspection.availability = RepoInspection::Availability::UNKNOWN;
      throw RepoClientError("UNSUPPORTED",
                            "receipt inspection requires the committed object handle",
                            "inspect");
    }
    const auto receipt = withEngineErrorTranslation("inspect", [&] {
      return m_impl->file->getReceipt(input.receiptId, toArtifactHandle(*input.object),
                                      std::max(1, remainingMs(options.deadline)));
    });
    // A receipt records that a commit happened; it does not prove the payload is still
    // there, so availability stays unknown and the claim is not reported current.
    inspection.availability = RepoInspection::Availability::UNKNOWN;
    inspection.lifecycleState = receipt.state;
    inspection.claimStillCurrent = false;
    inspection.handle = input.object;
    return inspection;
  }
  // Name the kind the caller asked for: "inspect(target)" does not tell an owner, node or
  // claim inspection apart, and those are three different future answers.
  const char* kindName = input.kind == RepoInspectionRequest::Kind::OWNER ? "owner"
    : input.kind == RepoInspectionRequest::Kind::NODE ? "node"
    : input.kind == RepoInspectionRequest::Kind::CLAIM ? "claim" : "object";
  // The phase stays "inspect(target)" so a caller matching on it keeps working; only the
  // message gained the kind.
  throw RepoClientError("UNSUPPORTED",
                        std::string("inspect cannot answer a ") + kindName + " inspection yet",
                        "inspect(target)");
}

namespace {

/** Send one request to a known Provider and wait for its response.
 *
 * The maintained Repo answers targeted requests; it does not run the ACK/Selection exchange
 * that requestSelectedService needs. Operations that talk to it directly use this. */
std::vector<uint8_t>
requestTargetedReply(ndn_service_framework::ServiceUser& user,
                     const ndn::Name& providerIdentity,
                     const ndn::Name& serviceName,
                     const std::vector<uint8_t>& payload,
                     int timeoutMs,
                     const std::function<void()>& requireCurrent,
                     const char* timeoutError, const char* failurePrefix)
{
  struct ReplyState
  {
    std::mutex mutex;
    std::condition_variable arrived;
    bool done = false;
    std::vector<uint8_t> payload;
    std::string failure;
    std::exception_ptr startFailure;
  };
  struct DispatchState
  {
    std::mutex mutex;
    bool abandoned = false;
    std::atomic<bool> needsDispatch{true};
  };
  if (user.isOnIoThread())
    throw std::logic_error("repo-request-on-io-thread: blocking request cannot run on the Face");
  // A caller that has already cancelled must not put a request on the wire.
  if (requireCurrent)
    requireCurrent();
  auto state = std::make_shared<ReplyState>();
  auto dispatch = std::make_shared<DispatchState>();
  const std::string timeoutMessage = timeoutError ? timeoutError :
    "repo-request-timeout: Provider request timed out provider=" +
    providerIdentity.toUri(ndn::name::UriFormat::CANONICAL) + " service=" +
    serviceName.toUri(ndn::name::UriFormat::CANONICAL);
  const auto deadline = std::chrono::steady_clock::now() +
    std::chrono::milliseconds(std::max(1, timeoutMs));
  // Drain an in-flight start before the caller can release its User. A queued
  // start that loses this race must not dereference the User or publish.
  auto abandon = ndn::make_scope_exit([&] {
    std::lock_guard<std::mutex> guard(dispatch->mutex);
    dispatch->abandoned = true;
  });
  const auto request = std::make_shared<const ndn_service_framework::RequestMessage>(
    RepoClientCompat::makeRequest(payload));
  const std::vector<ndn::Name> providers{providerIdentity};
  const auto startRequest = [userPtr = &user, state, dispatch, providers, serviceName,
                             request, deadline, timeoutMessage, failurePrefix] {
    std::lock_guard<std::mutex> startGuard(dispatch->mutex);
    const auto now = std::chrono::steady_clock::now();
    if (dispatch->abandoned || now >= deadline)
      return;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    try {
      // A cold User receives permission, signed service status and its DKEY
      // asynchronously. Recheck on the Face before submitting any Request.
      if (!userPtr->isRequestBootstrapReady(serviceName, providers)) {
        dispatch->needsDispatch.store(true);
        return;
      }
      const auto requestId = userPtr->RequestService(
        providers, serviceName, *request,
        std::max(1, static_cast<int>(remaining.count())),
        [state, timeoutMessage] (const ndn::Name&) {
          std::lock_guard<std::mutex> guard(state->mutex);
          state->failure = timeoutMessage;
          state->done = true;
          state->arrived.notify_all();
        },
        [state, failurePrefix] (const ndn_service_framework::ResponseMessage& response) {
          std::lock_guard<std::mutex> guard(state->mutex);
          if (response.getStatus()) {
            const auto& bytes = response.getPayload();
            state->payload.assign(bytes.begin(), bytes.end());
          }
          else {
            state->failure = failurePrefix + response.getErrorInfo();
          }
          state->done = true;
          state->arrived.notify_all();
        },
        ndn_service_framework::tlv::FirstResponding);
      if (requestId.empty()) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->failure = "repo-request-start-failed: Core rejected Provider request";
        state->done = true;
        state->arrived.notify_all();
      }
    }
    catch (...) {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->startFailure = std::current_exception();
      state->done = true;
      state->arrived.notify_all();
    }
  };
  std::unique_lock<std::mutex> lock(state->mutex);
  while (!state->done) {
    if (requireCurrent)
      requireCurrent();
    if (std::chrono::steady_clock::now() >= deadline)
      throw TargetedReplyFailure(timeoutMessage, true);
    if (dispatch->needsDispatch.exchange(false))
      user.postToIo(startRequest);
    state->arrived.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() +
      std::chrono::milliseconds(20)), [&] { return state->done; });
  }
  if (state->startFailure)
    std::rethrow_exception(state->startFailure);
  if (!state->failure.empty())
    throw TargetedReplyFailure(state->failure, false);
  return state->payload;
}

} // namespace

RepoPage
RepoClient::list(const RepoListRequest& input, const RepoOperationOptions& options) const
{
  Impl::Ticket ticket(m_impl.get(), __func__);
  if (!m_impl)
    throw RepoClientError("CLOSED", "RepoClient is closed", "list");
  requireLiveDeadline(options.deadline, "list");
  if (!m_impl->user)
    throw RepoClientError("UNSUPPORTED",
                          "owner listing requires a persistent client", "list");
  if (input.scope != RepoListScope::OWNER_OBJECTS)
    throw RepoClientError("UNSUPPORTED",
                          "Repo inventory listing is not implemented yet", "list");
  // A caller that pins a catalog revision is asking for a consistent page; the listing
  // path has no revision input, so the answer could silently come from a different one.
  if (!input.catalogRevision.empty())
    throw RepoClientError("UNSUPPORTED",
                          "list does not page by catalog revision", "list");
  if (input.target.providerIdentity.empty())
    throw std::invalid_argument("list requires a target");
  RepoUserStorageListRequest request;
  request.afterObjectName = input.cursor;
  request.limit = input.limit;
  const auto encoded = request.toJson();
  const auto target = m_impl->target(input.target);
  auto emitted = std::make_shared<std::atomic<bool>>(false);
  const auto wire = withEngineErrorTranslation("list", [&] {
    return requestTargetedReply(
      *m_impl->user, ndn::Name(target.providerIdentity),
      makeRepoServiceName(ndn::Name(target.servicePrefix), "USER_STORAGE_LIST"),
      std::vector<uint8_t>(encoded.begin(), encoded.end()),
      remainingMs(options.deadline), options.requireCurrent);
  });
  const auto reply = RepoUserStorageListReply::fromJson(
    std::string(wire.begin(), wire.end()));
  reply.validateExpected(target,
                         m_impl->user->getName().toUri(ndn::name::UriFormat::ALTERNATE),
                         request);
  RepoPage page;
  page.nextCursor = reply.nextAfterObjectName;
  for (const auto& claim : reply.objects) {
    RepoListItem item;
    item.claim.target = input.target;
    item.claim.ownerIdentity = claim.ownerIdentity;
    item.claim.objectName = claim.object.objectName;
    item.claim.ownerEpoch = claim.ownerEpoch;
    item.claim.generation = claim.object.generation;
    // The claim carries the wire identity; it is not a file reference and must not be
    // reported as one.
    item.storedBytes = claim.object.payloadWireBytes;
    item.generation = std::to_string(claim.object.generation);
    item.lifecycleState = claim.state == RepoUserStorageClaimState::COMMITTED
      ? "COMMITTED" : "UNKNOWN";
    page.items.push_back(std::move(item));
  }
  return page;
}

RepoDeleteResult
RepoClient::remove(const RepoDeleteRequest& input, const RepoOperationOptions& options)
{
  Impl::Ticket ticket(m_impl.get(), __func__);
  if (!m_impl)
    throw RepoClientError("CLOSED", "RepoClient is closed", "remove");
  requireLiveDeadline(options.deadline, "remove");
  // Shape errors are caller mistakes: report them before the mode check, otherwise an
  // in-app client would mask an invalid request as merely unsupported.
  if (input.targets.size() != 1 ||
      input.targets.front().providerIdentity.empty())
    throw std::invalid_argument("remove requires exactly one target");
  if (input.generation.empty())
    throw std::invalid_argument("remove requires an explicit cleanup id");
  if (!input.claim) {
    const auto* file = std::get_if<FileReference>(&input.reference);
    if (file == nullptr || file->logicalName.empty())
      throw std::invalid_argument("remove requires an Owner claim or a file reference");
  }
  if (!m_impl->user)
    throw RepoClientError("UNSUPPORTED",
                          "removal requires a persistent client", "remove");
  RepoUserStorageDeleteRequest request;
  request.cleanupId = input.generation;
  if (input.claim) {
    // A claim carries the owner epoch and generation the delete has to match; deriving
    // them from a reference or defaulting the epoch to zero would delete the wrong row.
    request.objectName = input.claim->objectName;
    request.ownerEpoch = input.claim->ownerEpoch;
  }
  else {
    const auto* file = std::get_if<FileReference>(&input.reference);
    if (file == nullptr)
      throw std::invalid_argument("remove requires an Owner claim or a file reference");
    request.objectName = file->logicalName;
    request.ownerEpoch = input.expectedEpoch.empty()
      ? 0 : static_cast<uint64_t>(std::stoull(input.expectedEpoch));
  }
  const auto encoded = request.toJson();
  const auto target = m_impl->target(input.targets.front());
  auto emitted = std::make_shared<std::atomic<bool>>(false);
  const auto wire = requestTargetedReply(
    *m_impl->user, ndn::Name(target.providerIdentity),
    makeRepoServiceName(ndn::Name(target.servicePrefix), "USER_STORAGE_DELETE"),
    std::vector<uint8_t>(encoded.begin(), encoded.end()),
    remainingMs(options.deadline), options.requireCurrent);
  const auto reply = RepoUserStorageDeleteReply::fromJson(
    std::string(wire.begin(), wire.end()));
  reply.validateExpected(target, m_impl->user->getName().toUri(ndn::name::UriFormat::ALTERNATE),
                         request);
  RepoDeleteResult result;
  result.replyWire = reply.toJson();
  result.releasedBytes = reply.releasedBytes;
  RepoReplicaResult replica;
  replica.targetId = target.repoNode;
  replica.state = reply.state == "DELETED" ? RepoTargetState::COMMITTED
                                           : RepoTargetState::UNKNOWN;
  replica.message = reply.state;
  result.targets.push_back(std::move(replica));
  result.confirmed = reply.state == "DELETED";
  result.removedCount = result.confirmed ? 1 : 0;
  return result;
}

RepoCandidateSet
RepoClient::discover(const RepoDiscoveryRequest& input,
                     const RepoOperationOptions& options) const
{
  Impl::Ticket ticket(m_impl.get(), __func__);
  if (!m_impl)
    throw RepoClientError("CLOSED", "RepoClient is closed", "discover");
  requireLiveDeadline(options.deadline, "discover");
  if (options.requireCurrent)
    throw RepoClientError("UNSUPPORTED",
                          "discover cannot propagate a cancellation check: "
                          "discovery takes no cancellation check", "discover");
  if (!m_impl->file)
    throw RepoClientError("UNSUPPORTED",
                          "discover requires a file client; this client was opened data-only",
                          "discover");
  ArtifactCapabilityRequirements requirements;
  for (const auto& capability : input.requiredCapabilities) {
    if (capability == "artifact-manifest-v2" || capability == "raw-file-v1")
      requirements.artifact.formatVersion = capability;
    else if (capability == "require-resume")
      requirements.requireResume = true;
    else if (capability == "require-replica-receipts")
      requirements.requireReplicaReceipts = true;
    else
      throw std::invalid_argument("discover received an unknown capability: " + capability);
  }
  // The engine's discovery has no ACK-window input. Reject a caller-supplied bound rather
  // than accepting a field that would never be honoured.
  if (input.ackCollectionMs != RepoDiscoveryRequest{}.ackCollectionMs)
    throw RepoClientError("UNSUPPORTED",
                          "discovery cannot honour a caller-supplied ACK window", "discover");
  if (requirements.artifact.formatVersion.empty())
    requirements.artifact.formatVersion = "artifact-manifest-v2";
  // A declared scope is a constraint, not a comment: a caller that names a Provider must
  // not be handed candidates from another one.
  auto candidates = withEngineErrorTranslation("discover", [&] {
    return m_impl->file->discoverRepoCandidates(
      requirements, std::max(1, remainingMs(options.deadline)));
  });
  if (input.providerScope.empty())
    return candidates;
  const auto scope = ndn::Name(input.providerScope);
  RepoCandidateSet scoped;
  for (auto& candidate : candidates.candidates) {
    if (candidate.providerIdentity == scope)
      scoped.candidates.push_back(std::move(candidate));
  }
  if (scoped.candidates.empty() && !candidates.candidates.empty())
    throw RepoClientError("NO_MATCHING_PROVIDER",
                          "discover found Repos, but none under the requested provider scope",
                          "discover");
  return scoped;
}

std::string
canonicalSha256Digest(std::string digest)
{
  static const std::string prefix = "sha256:";
  if (digest.size() != prefix.size() + 64 ||
      digest.compare(0, prefix.size(), prefix) != 0)
    return digest;
  for (auto index = prefix.size(); index < digest.size(); ++index) {
    const auto character = static_cast<unsigned char>(digest[index]);
    if (character >= 'A' && character <= 'F')
      digest[index] = static_cast<char>(character - 'A' + 'a');
  }
  return digest;
}

std::vector<uint8_t>
RepoClientCompat::requestTargeted(ndn_service_framework::ServiceUser& user,
                                  const ndn::Name& providerIdentity,
                                  const ndn::Name& serviceName,
                                  const std::vector<uint8_t>& payload,
                                  int timeoutMs)
{
  return requestTargetedReply(user, providerIdentity, serviceName, payload,
                                      timeoutMs, {});
}

} // namespace ndnsf_distributed_repo
