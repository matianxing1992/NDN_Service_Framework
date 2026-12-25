#ifndef NDNSF_DI_NATIVE_REQUEST_OPTIONS_HPP
#define NDNSF_DI_NATIVE_REQUEST_OPTIONS_HPP

// Value types a maintained native request needs. They live in their own
// installed header so the public api.hpp umbrella does not have to include the
// internal NativeInferenceClient.hpp.
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeConversationContinuation.hpp"
#include "ndn-service-framework/InvocationStream.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di {

struct NativeTrainingRequestBinding;

struct NativeRequestOptions
{
  std::uint64_t timeoutMs = 30'000;
  std::uint64_t ackTimeoutMs = 5'000;
  std::string taskName;
  std::string outputMode = "FULL";
  // Optional Provider identities for a maintained native caller. At most 16
  // are accepted; observation-aware V4 requires at least two. An empty list
  // keeps Core's discovery selection; a non-empty list pins the request to
  // these candidates without moving protocol logic into the caller.
  std::vector<ndn::Name> providerNames;
  // Optional caller correlation only. The native owner still allocates the
  // authoritative Core requestId; this value is carried locally so a
  // maintained caller can prove its wire request maps to that owner.
  std::string applicationRequestId;
  std::optional<NativeGenerationExecutionContractV1> generation;
  std::optional<ndn_service_framework::StreamRequestOptions> stream;
  // A conversation turn is owned by the native coordinator. The caller only
  // supplies the authenticated parent continuation; request/attempt/epoch
  // identities are allocated and fenced by the requester. The current
  // requestContractDigest may be empty because it covers the owner-allocated
  // request ID; the requester fills it from the encoded envelope.
  std::optional<NativeConversationContinuation> conversation;
  // Runs after process-local acceptance on the request worker. An exception
  // fails the request without rolling back accepted tokens or replaying them.
  // This is distinct from the non-authoritative handle.observe() callback.
  std::function<void(const std::vector<std::uint8_t>&)> onGenerationEvent;
  std::shared_ptr<class NativeWorkStatistics> workStatistics;
  std::optional<std::size_t> maxInlineInputBytes;
  bool requireTensorSegmentManifests = false;
  std::map<std::string, std::string> preferredProvidersByRole;
  bool enableRemoteCancellation = false;
  std::shared_ptr<const NativeTrainingRequestBinding> training;
  /** Encoded training program material delivered with a training request. The
   *  Provider reconstructs the program from it and verifies every digest
   *  against the sealed role binding. Never part of a discovery payload. */
  std::optional<std::string> trainingProgramMaterial;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_NATIVE_REQUEST_OPTIONS_HPP
