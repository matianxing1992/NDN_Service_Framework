#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeGroupProjectionBuilder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include <algorithm>
#include <limits>
#include <optional>
#include <set>
#include <tuple>

namespace ndnsf::di {
namespace {
std::string hash(const NativeJson& value) { return nativePlanningDigest(nativeCanonicalJson(value)); }
// Tensor protection for a training plan is ecdsa-manifest only; no group MAC,
// no directional or shared member negotiation.
constexpr const char* TRAINING_TENSOR_AUTH_CAPABILITY = "tensor-ecdsa-manifest-v1";
// The initial round identifies its sealed dependency. Equal transfer contracts
// across producer ranks share one collective operation; different tensors do not.
std::string transferKey(const NativeTensorEndpointV3& e)
{
  return nativeCanonicalJson(NativeJson{e.round, e.operation, e.tensorId,
    e.tensorDigest, e.layoutDigest, e.targetLayoutDigest});
}
struct Operation {
  std::string kind, source, target;
  std::set<std::string> producers, consumers;
  std::uint64_t index = 0;
  std::optional<std::uint64_t> sealedIndex;
};
struct Group {
  std::vector<std::string> providers;
  std::map<std::string, std::uint64_t> rank;
  std::map<std::string, Operation> operations;
  std::string capabilityDigest;
  bool directionalMembers = false;
  bool sharedMembers = false;
  bool usesDirectionalMembers = false;
  bool groupMac = false;
};
}

std::map<std::string, NativeRoleProjectionInputs> NativeGroupProjectionBuilder::build(
  const NativeSealedPlan& sealed, const NativeSplitCandidate& candidate,
  const NativeGroupKeyAdmission& keys, NativeProjectionContext context, std::uint64_t maxBytes)
{
  sealed.validate();
  return buildFromValidatedSealed(sealed, candidate, keys, std::move(context), maxBytes);
}

std::map<std::string, NativeRoleProjectionInputs> NativeGroupProjectionBuilder::build(
  const NativeOwnedSealedPlan& sealed, const NativeSplitCandidate& candidate,
  const NativeGroupKeyAdmission& keys, NativeProjectionContext context, std::uint64_t maxBytes)
{
  return buildFromValidatedSealed(sealed.value(), candidate, keys, std::move(context), maxBytes);
}

std::map<std::string, NativeRoleProjectionInputs>
NativeGroupProjectionBuilder::buildFromValidatedSealed(
  const NativeSealedPlan& sealed, const NativeSplitCandidate& candidate,
  const NativeGroupKeyAdmission& keys, NativeProjectionContext context, std::uint64_t maxBytes)
{
  const auto& core = sealed.core;
  const bool training = core.executionPlan.training.has_value();
  if (!context.dependencies.empty() || !context.groupCapabilitiesByRole.empty() ||
      !maxBytes || maxBytes > (64ULL << 20) || !context.maxSegments || context.maxSegments > (1U << 20) ||
      !context.nowMs || context.nowMs >= core.expiresAtMs || !context.noProgressMs)
    throw std::invalid_argument("group projection bounds or caller authorization are invalid");
  context.noProgressMs = std::min(context.noProgressMs, core.expiresAtMs - context.nowMs);
  // A Provider may own more than one role.  Keep one admitted offer per
  // Provider because the projection builder treats offers as identity-keyed
  // observations; repeating the same offer for each role would be rejected as
  // a forged duplicate before group construction starts.
  std::vector<NativeAdmittedOfferV3> offers;
  std::set<std::string> admittedProviders;
  for (const auto& assignment : core.assignment.providerByRole) {
    if (ndn::Name(keys.endpoint(assignment.second)) != ndn::Name(assignment.second))
      throw std::invalid_argument("advertised tensor endpoint differs from the actual Producer");
    if (admittedProviders.insert(assignment.second).second)
      offers.push_back(keys.offer(assignment.second));
  }
  std::map<std::string, std::string> parent;
  const auto find = [&](std::string provider) {
    while (parent.at(provider) != provider) provider = parent.at(provider);
    return provider;
  };
  for (const auto& dependency : core.executionPlan.dependencies) {
    std::set<std::string> members;
    for (const auto& role : dependency.producers) members.insert(core.assignment.providerByRole.at(role));
    for (const auto& role : dependency.consumers) members.insert(core.assignment.providerByRole.at(role));
    if (members.empty())
      throw std::invalid_argument("group dependency has no assigned members");
    for (const auto& member : members) parent.emplace(member, member);
    for (const auto& member : members) {
      const auto left = find(*members.begin()), right = find(member);
      if (left != right) parent[std::max(left, right)] = std::min(left, right);
    }
  }
  std::map<std::string, std::vector<std::string>> components;
  for (const auto& entry : parent) components[find(entry.first)].push_back(entry.first);
  std::map<std::string, Group> groups;
  std::map<std::string, std::string> groupByProvider;
  std::size_t component = 0;
  for (const auto& entry : components) {
    const auto id = "group-" + hash(NativeJson{{"plan", sealed.planDigest},
      {"component", component++}, {"members", entry.second}}).substr(7, 32);
    auto& group = groups[id]; group.providers = entry.second;
    // A pinned certificate profile applies to both directions. Older peers
    // can still negotiate the existing signed or pair transport at planning.
    const NativeTensorAuthProfile* selected = nullptr;
    bool unanimous = true;
    bool directional = true;
    bool shared = true;
    for (const auto& provider : group.providers) {
      const auto& caps = keys.offer(provider).observation().capabilities;
      const auto supports = [&](const char* cap) {
        return std::find(caps.begin(), caps.end(), cap) != caps.end();
      };
      if (training) {
        // Training tensor Data is certificate-signed with a manifest. Any other
        // offered profile, or none at all, is refused before negotiation.
        for (const auto& policy : NATIVE_TENSOR_AUTH_PROFILES) {
          if (supports(policy.capability) &&
              std::string(policy.capability) != TRAINING_TENSOR_AUTH_CAPABILITY)
            throw std::invalid_argument("DI_TRAINING_TENSOR_AUTH_PROFILE_REQUIRED");
        }
        if (!supports(TRAINING_TENSOR_AUTH_CAPABILITY))
          throw std::invalid_argument("DI_TRAINING_TENSOR_AUTH_PROFILE_REQUIRED");
      }
      const NativeTensorAuthProfile* offered = nullptr;
      for (const auto& policy : NATIVE_TENSOR_AUTH_PROFILES) {
        if (!supports(policy.capability)) continue;
        if (offered || (selected && selected != &policy))
          throw std::invalid_argument("DI_TENSOR_AUTH_PROFILE_MISMATCH");
        offered = &policy;
      }
      if (offered) selected = offered;
      else unanimous = false;
      directional = directional && supports(NATIVE_DIRECTIONAL_TENSOR_V1);
      shared = shared && supports(NATIVE_SHARED_TP_MEMBERS_V1);
    }
    const bool pinned = selected && selected->signatureKeyType != ndn::KeyType::NONE;
    if (pinned && !unanimous)
      throw std::invalid_argument("DI_TENSOR_AUTH_PROFILE_MISMATCH");
    const bool allowMac = !context.requireTensorSegmentManifests && !pinned;
    group.groupMac = allowMac && selected && unanimous && group.providers.size() >= 2;
    const bool exact = allowMac && directional && core.generationContract.mode == "TOKEN_FINAL";
    group.directionalMembers = exact && group.providers.size() == 2;
    group.sharedMembers = exact && group.groupMac && shared && group.providers.size() > 2;
    if (training) {
      // A training capability never carries a group MAC or member negotiation.
      group.groupMac = false;
      group.directionalMembers = false;
      group.sharedMembers = false;
    }
    for (const auto& provider : group.providers) {
      group.rank.emplace(provider, group.rank.size()); groupByProvider.emplace(provider, id);
    }
  }
  // Legacy direction keys require one pair for the whole capability, including all
  // compact operation runs. A local sampler has no remote feedback Data.
  for (const auto& edge : core.executionPlan.dependencies) {
    if (edge.operationKind == "TOKEN_FEEDBACK" && edge.producers == edge.consumers) continue;
    const auto& from = core.assignment.providerByRole.at(edge.producers.at(0));
    auto& group = groups.at(groupByProvider.at(from));
    if (edge.producers.size() != 1 || edge.consumers.size() != 1 ||
        core.assignment.providerByRole.at(edge.consumers.front()) == from)
      group.directionalMembers = false;
  }
  // C6 makes the terminal response owner the only sampler, so only that role may feed itself
  // the next-epoch token; every other unit consumes the owner's token as a signed cross-role
  // edge. A self edge anywhere else would claim a token its role never sampled, which is
  // exactly the shape this refuses. A single-role plan has no other role to be the sampler,
  // so its own role is trivially the owner.
  const std::string samplerRole = [&] {
    if (core.executionPlan.roles.size() == 1)
      return core.executionPlan.roles.front();
    if (!candidate.resultEgressRole.empty()) {
      for (const auto& item : core.roleContracts())
        if (item.second.role == candidate.resultEgressRole && item.second.rank == 0)
          return item.first;
      return std::string{};
    }
    std::set<std::string> consumed;
    for (const auto& dependency : core.executionPlan.dependencies)
      for (const auto& consumer : dependency.consumers) consumed.insert(consumer);
    for (const auto& role : core.executionPlan.roles)
      if (consumed.count(role) == 0) return role;
    return std::string{};
  }();
  for (std::size_t i = 0; i < core.executionPlan.dependencies.size(); ++i) {
    const auto& dependency = core.executionPlan.dependencies[i];
    // Self feedback stays inside LocalDependencyIo. Cross-role feedback owns
    // signed tensor endpoints, while readiness excludes the epoch loop.
    const bool feedback = dependency.operationKind == "TOKEN_FEEDBACK";
    if (feedback && dependency.producers.size() == 1 &&
        dependency.producers == dependency.consumers) {
      if (!core.generationContract.enabled ||
          dependency.producers.front() != samplerRole)
        throw std::invalid_argument("self feedback requires the authenticated single-role local plan");
      continue;
    }
    auto& binding = context.dependencies[i];
    binding.groupId = groupByProvider.at(core.assignment.providerByRole.at(dependency.producers.at(0)));
    binding.groupEpoch = "1";
    const auto& group = groups.at(binding.groupId);
    binding.directionalMembers = group.directionalMembers;
    if (group.sharedMembers && isSharedTensorPartial(dependency)) {
      // Ranks identify Providers. Multiple roles on one receiver still
      // use the general manifest path.
      std::set<std::string> receivers;
      for (const auto& role : dependency.consumers)
        receivers.insert(core.assignment.providerByRole.at(role));
      binding.directionalMembers = receivers.size() == dependency.consumers.size();
    }
    binding.operationIndex = feedback ? dependency.collectiveOperationIndex : i;
    for (const auto& role : dependency.producers) {
      const auto& provider = core.assignment.providerByRole.at(role);
      binding.producerNamespaces.emplace(provider, keys.endpoint(provider));
    }
  }
  auto projections = NativePlanProjectionBuilder::buildFromValidatedSealed(sealed, candidate, offers, context);
  const auto endpointSlots = [&] (bool capacity) {
    std::uint64_t count = 0;
    for (const auto& projection : projections) {
      const auto& flow = projection.second.dataflow;
      count += capacity ? flow.mayPublish.capacity() + flow.mustFetch.capacity()
                        : flow.mayPublish.size() + flow.mustFetch.size();
    }
    return count;
  };
  const auto baseEndpointSlots = context.workStatistics ? endpointSlots(false) : 0;
  // A training edge owns one capability operation, indexed by its sealed dependency order.
  std::map<std::string, std::set<std::uint64_t>> trainingEdgeRounds;
  for (const auto& role : projections) for (const auto& endpoint : role.second.dataflow.mayPublish) {
    // Feedback's existing signed operation index is installed below.
    if (endpoint.operation == "TOKEN_FEEDBACK") continue;
    auto& group = groups.at(endpoint.groupId);
    if (!training) {
      for (const auto* geometry : {&endpoint.segmentManifest, &endpoint.continuationSegmentManifest,
                                   &endpoint.prefillTailSegmentManifest}) {
        if (*geometry && (*geometry)->memberBytes) group.usesDirectionalMembers = true;
      }
    }
    auto& operation = group.operations[transferKey(endpoint)];
    operation.kind = endpoint.operation; operation.source = endpoint.layoutDigest; operation.target = endpoint.targetLayoutDigest;
    operation.producers.insert(std::to_string(group.rank.at(core.assignment.providerByRole.at(endpoint.producerRole))));
    for (const auto& consumer : endpoint.consumerRoles)
      operation.consumers.insert(std::to_string(group.rank.at(core.assignment.providerByRole.at(consumer))));
    if (training) {
      // The endpoint round is the sealed dependency index, so the capability keeps
      // the sealed edge order instead of a re-sorted transport index.
      trainingEdgeRounds[endpoint.groupId].insert(endpoint.round);
      operation.sealedIndex = endpoint.round;
    }
  }
  for (const auto& dependency : core.executionPlan.dependencies) {
    if (dependency.operationKind != "TOKEN_FEEDBACK") continue;
    if (!core.generationContract.enabled || core.generationContract.tokenInputName.empty() ||
        !dependency.useNdnsfDataV1 ||
        dependency.producers.size() != 1 || dependency.consumers.size() != 1 ||
        dependency.tensors != std::vector<std::string>{core.generationContract.tokenInputName} ||
        dependency.collectiveOperationIndex >= core.generationContract.streamingOperationStride)
      throw std::invalid_argument("group feedback execution contract is incomplete");
    const auto& producer = core.assignment.providerByRole.at(dependency.producers.front());
    const auto& consumer = core.assignment.providerByRole.at(dependency.consumers.front());
    auto& group = groups.at(groupByProvider.at(producer));
    const auto producerRank = std::to_string(group.rank.at(producer));
    const auto feedbackLayout = hash(NativeJson{{"tensor", core.generationContract.tokenInputName},
      {"layout", "int64[1,1]"}, {"operation", "TOKEN_FEEDBACK"}});
    if (dependency.collectiveProducerRank != producerRank ||
        dependency.collectiveSourceLayoutDigest != feedbackLayout || dependency.collectiveTargetLayoutDigest != feedbackLayout ||
        dependency.collectiveTensorDigest !=
          hash(NativeJson::array({core.generationContract.tokenInputName})))
      throw std::invalid_argument("group feedback rank or tensor identity mismatch");
    auto& operation = group.operations["feedback:" + dependency.keyScope];
    if (operation.sealedIndex) throw std::invalid_argument("group feedback operation repeats a scope");
    operation.kind = "TOKEN_FEEDBACK";
    operation.source = dependency.collectiveSourceLayoutDigest;
    operation.target = dependency.collectiveTargetLayoutDigest;
    operation.producers.insert(producerRank);
    operation.consumers.insert(std::to_string(group.rank.at(consumer)));
    operation.sealedIndex = dependency.collectiveOperationIndex;
  }
  if (training) {
    // Every sealed training edge must own exactly one capability operation; two edges
    // collapsing into one key, or an edge with no operation at all, is refused here.
    std::size_t edges = 0;
    for (const auto& item : trainingEdgeRounds) {
      if (groups.at(item.first).operations.size() != item.second.size())
        throw std::invalid_argument("DI_TRAINING_EDGE_OPERATION_COLLISION");
      edges += item.second.size();
    }
    if (edges != core.executionPlan.dependencies.size())
      throw std::invalid_argument("DI_TRAINING_EDGE_OPERATION_MISSING");
  }
  for (auto& pair : groups) {
    auto& group = pair.second;
    std::vector<GroupOperationRunV1> operations;
    const auto& generation = core.generationContract;
    const auto stride = generation.streamingOperationStride;
    if (group.operations.empty() || (generation.enabled && (!stride || stride < group.operations.size() ||
        core.executionPlan.streamingOperationStride != stride || generation.maxGeneratedTokens > (1U << 20))))
      throw std::invalid_argument("group generation operation stride or count is invalid");
    const std::uint64_t epochs = generation.enabled ? generation.maxGeneratedTokens + 1 : 1;
    // The 8192-slot estimate bounds materialized generation endpoints only.
    // Compact generations carry a signed epoch range instead, so their real
    // logical and encoded bounds are enforced on the capability runs below.
    // The stride overflow guard protects both representations.
    if (generation.enabled) {
      if (!context.compactGenerationEndpoints &&
          group.operations.size() > ((1U << 20) / 128) / epochs)
        throw std::invalid_argument("group operation expansion exceeds wire bounds");
      if (epochs > 1 &&
          stride > (std::numeric_limits<std::uint64_t>::max() - group.operations.size()) /
                     (epochs - 1))
        throw std::invalid_argument("group operation expansion exceeds wire bounds");
    }
    std::uint64_t index = 0;
    std::set<std::uint64_t> reserved;
    for (const auto& item : group.operations)
      if (item.second.sealedIndex && !reserved.insert(*item.second.sealedIndex).second)
        throw std::invalid_argument("group feedback operation index collision");
    std::vector<Operation*> orderedOperations;
    orderedOperations.reserve(group.operations.size());
    for (auto& item : group.operations)
      orderedOperations.push_back(&item.second);
    const auto permission = [](const Operation& op) {
      return std::tie(op.kind, op.source, op.target, op.producers, op.consumers);
    };
    // Stateless transport indices are assigned here. Place equal permissions
    // together so the existing capability runs can represent consecutive indices.
    if (!generation.enabled) {
      std::stable_sort(orderedOperations.begin(), orderedOperations.end(),
        [&](const auto* left, const auto* right) { return permission(*left) < permission(*right); });
    }
    const Operation* previous = nullptr;
    for (auto* item : orderedOperations) {
      auto& op = *item;
      if (op.sealedIndex) op.index = *op.sealedIndex;
      else {
        while (reserved.count(index)) ++index;
        op.index = index++;
      }
      if (generation.enabled && op.index >= stride)
        throw std::invalid_argument("group operation exceeds generation stride");
      if (!generation.enabled && previous && permission(*previous) == permission(op)) {
        ++operations.back().count;
        operations.back().stride = 1;
      }
      else {
        operations.push_back({{op.index, op.kind,
          {op.producers.begin(), op.producers.end()}, {op.consumers.begin(), op.consumers.end()},
          hash(NativeJson{{"source", op.source}, {"target", op.target}}), maxBytes,
          context.maxSegments}, epochs, epochs > 1 ? stride : 0});
      }
      previous = item;
    }
    std::vector<GroupMemberV1> members;
    for (const auto& provider : group.providers)
      members.push_back({provider, group.rank.at(provider),
                         keys.offer(provider).observation().offerDigest, keys.endpoint(provider),
                         training ? false : (group.groupMac || group.usesDirectionalMembers)});
    auto options = keys.options(); options.maxSegments = context.maxSegments; options.maxInflightBytes = maxBytes;
    options.groupMac = group.groupMac;
    options.workStatistics = context.workStatistics;
    ProviderGroupCoordinator coordinator(options);
    const auto capability = coordinator.createCapabilityFromRuns(core.requestId, "attempt-" + std::to_string(core.attempt),
      sealed.planDigest, pair.first, 1, std::move(members), std::move(operations), maxBytes,
      context.noProgressMs, core.expiresAtMs - context.nowMs);
    group.capabilityDigest = "sha256:" + capability.capabilityDigest;
    for (auto& projection : projections) {
      const auto& provider = core.assignment.providerByRole.at(projection.first);
      if (!group.rank.count(provider)) continue;
      const auto wire = [&](const GroupCapabilityV1& projected) {
        if (context.workStatistics) {
          const auto futureRecords = [&](const GroupCapabilityV1& value) {
            const auto count = value.permittedOperations.size();
            return count > group.operations.size() ? count - group.operations.size() : 0;
          };
          const auto& owned = coordinator.capability();
          context.workStatistics->observeMaximum("peak.groupCapability.explicitFutureRecords",
            futureRecords(owned) + futureRecords(capability) + futureRecords(projected));
          context.workStatistics->observeMaximum("peak.groupCapability.explicitAllocatedSlots",
            owned.permittedOperations.capacity() + capability.permittedOperations.capacity() +
              projected.permittedOperations.capacity());
        }
        return ProviderGroupCoordinator::encodeCapability(projected);
      }(capability.projectForProvider(provider));
      if (wire.size() > (1U << 20)) throw std::invalid_argument("group capability exceeds Selection wire bound");
      projection.second.groupCapabilityV1 = ndn_service_framework::selectionGatedHex(wire);
    }
  }
  for (auto& projection : projections) {
    const auto remap = [&](NativeTensorEndpointV3& endpoint) {
      if (endpoint.sourceKind != "ROLE") return;
      const auto& group = groups.at(endpoint.groupId);
      std::string operationKey = transferKey(endpoint);
      if (endpoint.operation == "TOKEN_FEEDBACK") {
        const auto dependency = std::find_if(core.executionPlan.dependencies.begin(),
          core.executionPlan.dependencies.end(), [&](const auto& item) {
            return item.operationKind == "TOKEN_FEEDBACK" &&
              item.producers == std::vector<std::string>{endpoint.producerRole} &&
              item.consumers == endpoint.consumerRoles &&
              item.tensors == std::vector<std::string>{endpoint.tensorId};
          });
        if (dependency == core.executionPlan.dependencies.end())
          throw std::invalid_argument("feedback endpoint has no signed dependency");
        operationKey = "feedback:" + dependency->keyScope;
      }
      const auto& operation = group.operations.at(operationKey);
      endpoint.producerRank = group.rank.at(core.assignment.providerByRole.at(endpoint.producerRole));
      endpoint.round = operation.index;
      endpoint.namingCapabilityDigest = group.capabilityDigest;
      // Final certification below covers the remapped rank, round and
      // capability after expansion. Only the member capacity check needs
      // the remapped name now.
      if (group.usesDirectionalMembers) {
        std::optional<std::size_t> nameSize;
        for (const auto& shape : {endpoint.segmentManifest, endpoint.continuationSegmentManifest,
                                  endpoint.prefillTailSegmentManifest}) {
          if (!shape || !shape->memberBytes) continue;
          if (!nameSize) {
            NativePlanProjectionBuilder::certifyEndpoint(endpoint);
            nameSize = makeTensorSegmentDataName(makeTensorObjectName(endpoint),
                                                 endpoint.segmentCount - 1).wireEncode().size();
          }
          // Decimal round, operation and batch indices can grow in the sealed range.
          const auto limit = ProviderGroupCoordinator::memberCapacity(
            *nameSize + 3 * 19 + 2, false);
          if (std::min<std::uint64_t>(shape->segmentPayloadBytes, shape->memberBytes) > limit)
            throw std::invalid_argument("DI_TENSOR_MEMBER_TOO_LARGE");
        }
      }
    };
    for (auto& endpoint : projection.second.dataflow.mayPublish) remap(endpoint);
    for (auto& endpoint : projection.second.dataflow.mustFetch) remap(endpoint);
    if (core.generationContract.enabled) {
      const auto epochs = core.generationContract.maxGeneratedTokens + 1;
      const auto stride = core.generationContract.streamingOperationStride;
      if (context.compactGenerationEndpoints) {
        const auto hasRole = [](const auto& endpoints) {
          return std::any_of(endpoints.begin(), endpoints.end(), [](const auto& endpoint) {
            return endpoint.sourceKind == "ROLE";
          });
        };
        if (hasRole(projection.second.dataflow.mayPublish) ||
            hasRole(projection.second.dataflow.mustFetch)) {
          projection.second.dataflow.endpointRange =
            NativeGenerationEndpointRangeV1{epochs, stride};
        }
        continue;
      }
      const auto expand = [&](std::vector<NativeTensorEndpointV3>& endpoints) {
        // Bound allocation before materializing the exact signed endpoint set.
        // Every serialized endpoint occupies more than 128 bytes. This is an
        // allocation bound, not proof of the complete Selection wire size.
        if (endpoints.size() > ((1U << 20) / 128) / epochs)
          throw std::invalid_argument("generation endpoint expansion exceeds wire bounds");
        const auto base = endpoints;
        endpoints.clear();
        for (const auto& endpoint : base) {
          if (endpoint.sourceKind != "ROLE") {
            endpoints.push_back(endpoint);
            continue;
          }
          if (stride == 0 || endpoint.namingOperationStride != stride ||
              endpoint.round >= stride ||
              epochs - 1 > (std::numeric_limits<std::uint64_t>::max() - endpoint.round) / stride)
            throw std::invalid_argument("generation endpoint exceeds signed operation stride");
          for (std::uint64_t epoch = 0; epoch < epochs; ++epoch) {
            auto derived = endpoint;
            derived.round += epoch * stride;
            if (epoch != 0) {
              derived.prefetchBundleBytes = 0;
              derived.prefetchSegmentBytes = 0;
            }
            endpoints.push_back(std::move(derived));
          }
        }
        if (context.workStatistics) {
          context.workStatistics->observeMaximum("peak.projection.liveEndpointRecords",
            endpointSlots(false) + base.size());
          context.workStatistics->observeMaximum("peak.projection.liveEndpointSlots",
            endpointSlots(true) + base.capacity());
        }
      };
      expand(projection.second.dataflow.mayPublish);
      expand(projection.second.dataflow.mustFetch);
    }
  }
  // A bounded prefill partition is meaningful only when the group capability
  // also carries the compact epoch range that authorizes its derived slices.
  for (const auto& projection : projections) {
    if (projection.second.dataflow.endpointRange)
      continue;
    for (const auto* endpoints : {&projection.second.dataflow.mayPublish,
                                  &projection.second.dataflow.mustFetch}) {
      if (std::any_of(endpoints->begin(), endpoints->end(), [] (const auto& endpoint) {
            return endpoint.prefillTokenCount != 0;
          }))
        throw std::invalid_argument(
          "bounded prefill slices require a compact generation range");
    }
  }
  NativePlanProjectionBuilder::certify(projections, sealed, context.workStatistics);
  if (context.workStatistics) {
    context.workStatistics->observeMaximum("peak.projection.futureEndpointRecords",
      endpointSlots(false) - baseEndpointSlots);
    context.workStatistics->observeMaximum("peak.projection.allocatedEndpointSlots", endpointSlots(true));
  }
  return projections;
}
} // namespace ndnsf::di
