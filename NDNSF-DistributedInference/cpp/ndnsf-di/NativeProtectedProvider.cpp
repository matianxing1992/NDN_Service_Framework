#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedProvider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include <ndn-cxx/data.hpp>
#include <ndn-cxx/name.hpp>
#include <ndn-cxx/security/certificate.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <openssl/sha.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace ndnsf::di {
namespace {
std::runtime_error reject(const std::string& message)
{
  return std::runtime_error("DI_PROTECTED_GRANT_REJECTED: " + message);
}
std::uint64_t nowMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
}
std::string digest(const std::string& bytes)
{
  unsigned char hash[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), hash);
  std::string out = "sha256:";
  for (const auto c : hash) {
    out += "0123456789abcdef"[c >> 4]; out += "0123456789abcdef"[c & 15];
  }
  return out;
}

// Tensor protection for a training plan is ecdsa-manifest only: a group MAC can
// never authenticate a training update.
bool requiresManifestAuthentication(const NativeExecutionPlan& plan)
{
  if (!plan.training)
    return false;
  for (const auto& edge : plan.training->edges) {
    if (!edge.readers.empty() && edge.protection != "ecdsa-manifest")
      throw std::runtime_error("DI_TRAINING_TENSOR_AUTH_PROFILE_REQUIRED");
  }
  return true;
}

ndn::security::Certificate
resolveCertificate(ndn::KeyChain& keyChain, const ndn::Name& certificateName)
{
  return keyChain.getPib()
    .getIdentity(ndn::security::extractIdentityFromCertName(certificateName))
    .getKey(ndn::security::extractKeyNameFromCertName(certificateName))
    .getCertificate(certificateName);
}

/** One ECDSA receipt under the actual Producer's own prefix. The wire bytes of
 * the signed Data carry the signature, so the verifier checks the producer's
 * certificate rather than a group secret. */
ProviderGroupBytes
signGroupReceipt(ndn::KeyChain& keyChain, const ndn::security::Certificate& certificate,
                 const ndn::Name& producer, const std::string& category,
                 const ProviderGroupBytes& bytes)
{
  ndn::Data receipt(ndn::Name(producer).append(category)
    .append(digest(std::string(bytes.begin(), bytes.end()))));
  receipt.setContent(ndn::span<const std::uint8_t>(bytes.data(), bytes.size()));
  keyChain.sign(receipt, ndn::security::signingByCertificate(certificate));
  const auto& wire = receipt.wireEncode();
  return ProviderGroupBytes(wire.begin(), wire.end());
}

/** Resolve the signer certificate from the local KeyChain, never from the
 * wire, and require it to be one of the accepted producer identities whose
 * identity owns the receipt name. A signature from another member or from the
 * wrong producer therefore cannot pass. */
bool
verifyGroupReceipt(ndn::KeyChain& keyChain, const std::string& category,
                   const std::vector<ndn::Name>& acceptedProducers,
                   const ProviderGroupBytes& bytes, const ProviderGroupBytes& signature)
{
  try {
    const ndn::Data receipt{
      ndn::Block(ndn::span<const std::uint8_t>(signature.data(), signature.size()))};
    if (receipt.wireEncode().size() != signature.size() ||
        receipt.getSignatureType() != ndn::tlv::SignatureSha256WithEcdsa)
      return false;
    const auto& content = receipt.getContent();
    if (content.value_size() != bytes.size() ||
        std::memcmp(content.value(), bytes.data(), bytes.size()) != 0)
      return false;
    const auto& info = receipt.getSignatureInfo();
    if (!info.hasKeyLocator() || info.getKeyLocator().getType() != ndn::tlv::Name)
      return false;
    const auto certificate = resolveCertificate(keyChain, info.getKeyLocator().getName());
    const auto identity = certificate.getIdentity();
    if (std::find(acceptedProducers.begin(), acceptedProducers.end(), identity) ==
        acceptedProducers.end())
      return false;
    if (receipt.getName() != ndn::Name(identity).append(category)
          .append(digest(std::string(bytes.begin(), bytes.end()))))
      return false;
    return ndn::security::verifySignature(receipt, certificate);
  }
  catch (const std::exception&) {
    return false;
  }
}

void bindGroupMetadataFromSelection(
  ProtectedRuntimeBindingV1& binding,
  const NativeSelectionProjectionV3& projection,
  const std::map<std::string, std::string>& fields,
  const std::shared_ptr<ProviderGroupCoordinator>& group)
{
  if (group && group->hasCapability()) {
    const auto& capability = group->capability();
    binding.capabilityDigest = capability.capabilityDigest;
    binding.groupId = capability.groupId;
    binding.groupEpoch = capability.epoch;
    binding.epochKeyId = capability.epochKeyId;
    return;
  }

  // During the production overlap path the request-scoped coordinator is
  // still doing its local TPM unwrap.  The protected grant binding needs only
  // the immutable capability commitments at this point; the authenticated
  // coordinator is joined and compared before execution below.
  const auto field = fields.find("groupCapabilityV1");
  if (field == fields.end()) {
    return;
  }
  const auto decodedWire = ndn_service_framework::selectionGatedUnhex(field->second);
  auto capability = ProviderGroupCoordinator::decodeCapability(
    ProviderGroupBytes(decodedWire.begin(), decodedWire.end()));
  if (capability.requestId != projection.requestId ||
      capability.planDigest != projection.planDigest) {
    throw reject("group capability request/plan binding mismatch");
  }
  binding.capabilityDigest = capability.capabilityDigest;
  binding.groupId = capability.groupId;
  binding.groupEpoch = capability.epoch;
  binding.epochKeyId = capability.epochKeyId;
}
} // namespace

std::string nativeProtectedFencingToken(
  const NativeSelectionProjectionV3& projection, const std::string& providerBootId,
  const std::map<std::string, std::string>& fields)
{
  const auto leaseFence = nativeProviderFieldValue(fields,
    {"executionFencingToken", "fencingToken", "admissionFencingToken"});
  if (!leaseFence.empty()) return leaseFence;
  // Non-leased V3 requests have no lease token. Their local attempt fence is
  // bound to the authenticated Selection and this Provider incarnation.
  return digest("NDNSF-DI/protected-attempt-fence/v1\n" + providerBootId + "\n" +
    projection.provider + "\n" + projection.requestId + "\n" +
    std::to_string(projection.attempt) + "\n" + projection.planDigest);
}

void installNativeProviderGroupCoordinatorFactory(
  NativeProviderHandlerConfig& config, const std::string& localProvider,
  const std::string& providerCertificateName, ndn::KeyChain* keyChain,
  const std::string& manifestSignerCertificateName)
{
  const bool requiresGroupCapability = std::any_of(
    config.plan.dependencies.begin(), config.plan.dependencies.end(),
    [] (const NativeDependencySpec& dependency) {
      return dependency.useNdnsfDataV1;
    });
  const bool manifestAuthentication = requiresManifestAuthentication(config.plan);
  if (manifestAuthentication && (keyChain == nullptr || providerCertificateName.empty()))
    throw std::runtime_error("DI_TRAINING_MANIFEST_SIGNER_REQUIRED");
  config.groupCoordinatorFactory =
    [requiresGroupCapability, manifestAuthentication, localProvider,
     providerCertName = ndn::Name(providerCertificateName),
     manifestSignerCertName = ndn::Name(manifestSignerCertificateName.empty()
       ? providerCertificateName : manifestSignerCertificateName),
     expectedPlanDigest = config.planDigest, keyChain] (
        ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
        const std::map<std::string, std::string>& fields,
        const std::shared_ptr<NativeWorkStatistics>& statistics) {
      NativeWorkScope factoryWork(statistics, "group-factory-decode", NativeWorkKind::LOCAL);
      const auto field = fields.find("groupCapabilityV1");
      if (field == fields.end()) {
        if (requiresGroupCapability) {
          throw std::runtime_error(
            "NDNSF_DATA_V1 assignment is missing groupCapabilityV1");
        }
        return std::shared_ptr<ProviderGroupCoordinator>{};
      }
      const auto decodedWire =
        ndn_service_framework::selectionGatedUnhex(field->second);
      auto capability = ProviderGroupCoordinator::decodeCapability(
        ProviderGroupBytes(decodedWire.begin(), decodedWire.end()));
      const auto requestPlan = fields.find("executionPlanDigest");
      const auto authenticatedPlanDigest = requestPlan == fields.end()
        ? expectedPlanDigest : requestPlan->second;
      if (capability.requestId != ctx.sessionId() ||
          capability.planDigest != authenticatedPlanDigest) {
        throw std::runtime_error(
          "NDNSF_DATA_V1 capability request/plan binding mismatch");
      }
      const auto localMember = std::find_if(
        capability.orderedMembers.begin(), capability.orderedMembers.end(),
        [&localProvider] (const GroupMemberV1& member) {
          return member.provider == localProvider;
        });
      if (localMember == capability.orderedMembers.end() ||
          localMember->endpointPrefix.empty()) {
        throw std::runtime_error(
          "NDNSF_DATA_V1 capability omits the local Provider endpoint");
      }
      ProviderGroupCoordinatorOptions groupOptions;
      groupOptions.workStatistics = statistics;
      groupOptions.localProvider = localProvider;
      // A selection-provisioned Provider installs this factory with an empty
      // startup plan, so the sealed plan's manifest requirement is only visible
      // here. A capability that carries a sealer signature and no group MAC is
      // manifest-authenticated: the requester sealed it with its own ECDSA
      // receipt, which only the manifest verifier can check.
      const bool manifestAuth = manifestAuthentication ||
        (!capability.groupMac && !capability.sealerSignature.empty());
      if (manifestAuth) {
        // A manifest-authenticated capability never authenticates with a group
        // MAC, and this Provider must own an ECDSA signer for its own manifests.
        if (capability.groupMac)
          throw std::runtime_error("DI_TRAINING_GROUP_MAC_FORBIDDEN");
        if (keyChain == nullptr)
          throw std::runtime_error("DI_TRAINING_MANIFEST_SIGNER_REQUIRED");
        // Manifest receipts are signed with this Provider's own ECDSA signing
        // certificate; the RSA recipient certificate only unwraps epoch keys.
        const auto certificate = resolveCertificate(*keyChain, manifestSignerCertName);
        if (certificate.getIdentity() != ndn::Name(localProvider) ||
            ndn_service_framework::getCertificateKeyType(certificate) != ndn::KeyType::EC)
          throw std::runtime_error("DI_TRAINING_MANIFEST_SIGNER_REQUIRED");
        std::vector<ndn::Name> members;
        for (const auto& member : capability.orderedMembers)
          members.push_back(ndn::Name(member.provider));
        // Only the authenticated requester may seal this capability; a group
        // member signature cannot replace the sealer's.
        const std::vector<ndn::Name> sealer{ctx.requesterName()};
        groupOptions.signManifest =
          [keyChain, certificate, localProvider] (const ProviderGroupBytes& bytes) {
            return signGroupReceipt(*keyChain, certificate, ndn::Name(localProvider),
              "DI-TRAINING-MANIFEST", bytes);
          };
        groupOptions.verifyManifest =
          [keyChain, members] (const ProviderGroupBytes& bytes,
                               const ProviderGroupBytes& signature) {
            return verifyGroupReceipt(*keyChain, "DI-TRAINING-MANIFEST", members,
                                      bytes, signature);
          };
        groupOptions.signCapability =
          [keyChain, certificate, localProvider] (const ProviderGroupBytes& bytes) {
            return signGroupReceipt(*keyChain, certificate, ndn::Name(localProvider),
              "DI-TRAINING-CAPABILITY", bytes);
          };
        groupOptions.verifyCapability =
          [keyChain, sealer] (const ProviderGroupBytes& bytes,
                              const ProviderGroupBytes& signature) {
            return verifyGroupReceipt(*keyChain, "DI-TRAINING-CAPABILITY", sealer,
                                      bytes, signature);
          };
      }
      groupOptions.unwrapEpochKey =
        [keyChain, providerCertName, localProvider] (
            const std::string& providerName,
            const ProviderGroupBytes& wrapped) {
          if (providerName != localProvider) {
            throw std::runtime_error(
              "NDNSF_DATA_V1 wrapped key targets another Provider");
          }
          if (keyChain == nullptr) {
            throw std::runtime_error(
              "NDNSF_DATA_V1 Provider has no key chain for epoch key unwrap");
          }
          const auto plaintext =
            ndn_service_framework::unwrapSelectionGatedInputKey(
              ndn::Buffer(wrapped.data(), wrapped.size()),
              providerCertName, *keyChain);
          return ProviderGroupBytes(plaintext.begin(), plaintext.end());
        };
      auto coordinator = std::make_shared<ProviderGroupCoordinator>(
        std::move(groupOptions));
      // Empty plaintext key forces RSA unwrap of exactly the local Provider's
      // wrapped epoch key; the default inner authenticator is request-scoped.
      coordinator->installCapability(std::move(capability), {}, true);
      return coordinator;
    };
  // The coordinator's local key unwrap may overlap protected-grant acquisition.
  // NativeProviderHandler joins it before binding validation or execution.
  config.overlapGroupCoordinatorFactory = true;
}

std::shared_ptr<ProtectedRuntime>
detail::verifySelectedProviderGrant(const NativeSelectionProjectionV3& projection,
                                    const std::shared_ptr<ProviderGroupCoordinator>& group,
                                    const std::map<std::string, std::string>& fields,
                                    const std::string& boot,
                                    NativeProtectedGrantConfig keys,
                                    const NativeProviderHandlerConfig::ProtectedGrantFetcher& fetch,
                                    const std::shared_ptr<NativeWorkStatistics>& statistics)
{
  NativeWorkScope bindingWork(statistics, "protected-binding-build", NativeWorkKind::LOCAL);
  keys.modelManifestDigest = projection.selectedRoleContract().modelManifestDigest;
  if (keys.modelManifestDigest.empty())
    throw reject("sealed current grant lacks model commitment");
  ProtectedRuntimeBindingV1 binding;
  binding.provider = projection.provider;
  binding.role = projection.executionRole.roleId;
  binding.requestId = projection.requestId;
  binding.attempt = projection.attempt;
  binding.planCoreDigest = projection.planCoreDigest;
  binding.planDigest = projection.planDigest;
  if (projection.grantLeaseScope) {
    binding.grantRequestId = projection.grantLeaseScope->requestId;
    binding.grantAttempt = projection.grantLeaseScope->attempt;
    binding.grantPlanCoreDigest = projection.grantLeaseScope->planCoreDigest;
    binding.grantExpiresAtMs = projection.grantLeaseScope->expiresAtMs;
  }
  binding.securityPolicySnapshotDigest = projection.securityPolicySnapshotDigest;
  binding.protectionEpoch = projection.selectedRoleContract().protectionEpoch;
  binding.grantName = projection.grantName;
  binding.grantDigest = projection.grantDigest;
  binding.providerBootId = boot;
  binding.fencingToken = nativeProtectedFencingToken(projection, boot, fields);
  binding.expiresAtMs = projection.deadlineMs;
  if (projection.dataflow.endpointRange)
    binding.compactDataflow = projection.dataflow;
  for (const auto& endpoint : projection.dataflow.mayPublish) {
    binding.mayPublishEndpointDigests.insert(endpoint.endpointDigest);
    binding.mayPublishConsumerByEndpoint[endpoint.endpointDigest] = endpoint.consumerRole;
  }
  for (const auto& endpoint : projection.dataflow.mustFetch) {
    if (endpoint.sourceKind == "APPLICATION_INPUT" || endpoint.operation == "APPLICATION_INPUT") continue;
    binding.mustFetchEndpointDigests.insert(endpoint.endpointDigest);
    binding.mustFetchProducerByEndpoint[endpoint.endpointDigest] = endpoint.producerRole;
  }
  bindGroupMetadataFromSelection(binding, projection, fields, group);
  const auto now = nowMs();
  if (now >= projection.deadlineMs) throw reject("request expired before grant acquisition");
  keys.fetchGrant = [limit = static_cast<int>(std::min<std::uint64_t>(
                      30000, projection.deadlineMs - now)),
                     cancelled = keys.shouldCancel, fetch] (const std::string& name) {
    if (fetch) return fetch(name, limit, cancelled);
    return fetchNativeProtectedGrant(name, limit, cancelled);
  };
  auto runtime = std::make_shared<ProtectedRuntime>(binding, std::move(keys));
  bindingWork.finish();
  runtime->verifyGrant(binding, now, statistics);
  return runtime;
}

void installNativeProtectedGrantFactory(NativeProviderHandlerConfig& config)
{
  const auto boot = config.providerBootId;
  const auto modelFamily = nativeProtectedModelFamily(config.plan.modelName);
  const auto grantFetcher = config.protectedGrantFetcher;
  config.protectedRuntimeFactory = [boot, modelFamily, grantFetcher,
                                    selectionProvisioned = config.selectionProvisionedRoles] (
      ndn_service_framework::ServiceProvider::CollaborationContext& ctx,
      const NativeSelectionProjectionV3& projection,
      const std::shared_ptr<ProviderGroupCoordinator>& group,
      const std::shared_ptr<NativeWorkStatistics>& statistics) {
    auto keys = [&] {
      NativeWorkScope configWork(statistics, "protected-grant-config", NativeWorkKind::UNCLASSIFIED);
      const auto& epoch = projection.selectedRoleContract().protectionEpoch;
      const auto provider = ctx.localProvider().toUri();
      return selectionProvisioned
        ? loadNativeProtectedSelectionGrantConfig(provider, epoch)
        : loadNativeProtectedGrantConfig(provider, modelFamily, epoch);
    }();
    keys.publicationIdentity = ctx.requesterName().toUri(ndn::name::UriFormat::CANONICAL);
    keys.shouldCancel = [&ctx] { return ctx.isStreamed() && ctx.streamCancelled(); };
    const auto fields = parseNativeProviderAssignmentFields(
      ctx.assignment().assignmentPayload, projection.executionRole.roleId, &projection);
    return detail::verifySelectedProviderGrant(projection, group, fields, boot,
      std::move(keys), grantFetcher, statistics);
  };
}
} // namespace ndnsf::di
