#ifndef NDN_SERVICE_FRAMEWORK_SERVICE_PROVIDER_HPP
#define NDN_SERVICE_FRAMEWORK_SERVICE_PROVIDER_HPP

#include "common.hpp"

#include "utils.hpp"
#include "ProducerDataNaming.hpp"

#include "ServiceAuthorizationTable.hpp"
#include "NDNSFMessages.hpp"
#include "PolicyStatus.hpp"
#include "InvocationStream.hpp"
#include "ConfigManager.hpp"
#include "HybridMessageCrypto.hpp"
#include "RequestConfidentiality.hpp"
#include "SecurityProfile.hpp"
#include "GenericSelectionTxnStore.hpp"
#include "NetworkTelemetry.hpp"
#include "TimelineTrace.hpp"
#include "Stream.hpp"
#include "StreamFacade.hpp"
#include "RevocationState.hpp"
#include "PolicyRefreshCoordinator.hpp"
#include "detail/exclusive-ack.hpp"
#include "detail/policy-status-fetch.hpp"
#include "RuntimeStatusStore.hpp"

#include <functional>
#include <future>
#include <exception>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>

#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <condition_variable>
#include <deque>
#include <list>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>



namespace ndnsf::di { class NdnsfCollaborationDependencyIo; }
namespace ndn_service_framework::test {
struct TensorOriginalOracle;
struct ExactPublicationOracle;
struct Spec226RecoveryOracle;
}

namespace ndn_service_framework{
    namespace detail { class SegmentManifestFetch; }
    class VerifiedExactDataFetchOperation;
    class VerifiedInputObject;
    class AdmittedInputSet;
    class InputAdmissionOperation;
    struct RetainedPackets;
    struct InputAdmissionResult;
    struct CollaborationInputSpec;
    struct DependencyPacketPlan;
    struct ProtectedBlobManifest;
    using InputSemanticValidator = std::function<void(const std::vector<VerifiedInputObject>&)>;
    using DependencyPlanResolver = std::function<DependencyPacketPlan(
        const CollaborationInputSpec&, const ndn::Data&)>;
    namespace detail {
        class CollaborationInputBudget;
        class NacConsumerTransport;
        class OriginalPacketFile;
    }

    struct LargeDataPublishResult;
    class ScopedProtectedObjectKeys;
    struct ServiceProviderTestAccess;

    using RequestPayload = ndn::Buffer;
    using ResponsePayload = ndn::Buffer;
    using ServiceName = ndn::Name;
    using CollaborationRole = std::string;
    using KeyScope = std::string;
    using Topic = ndn::Name;
    using SessionId = std::string;

    /**
     * Optional request-scoped binding used while discovering NDNSF_DATA_V1
     * segments.  The transport always checks the request id carried by the
     * CollaborationContext; callers that have a signed capability should
     * additionally bind the remaining capability fields before accepting a
     * catch-up publication from the shared SVS stream.
     */
    struct DataV1SegmentNameFilter
    {
        std::function<bool(const ndn::Name&)> predicate;
        /** Optional lifecycle observer invoked on the Face event loop after
         * the legacy SVS subscription is installed.  It does not affect
         * admission and exists so callers can coordinate a publisher without
         * timing sleeps. */
        std::function<void()> subscriptionReady;
    };

    struct LargeDataFetchResult
    {
        bool success = false;
        ndn::Buffer plaintext;
        std::string errorMessage;
    };

    /** Commitments to a signed descriptor supplied in the current User request. */
    struct ProtectedRequestInputReference
    {
        ndn::Name name;
        uint64_t plaintextSize = 0;
        std::string plaintextDigest;
        std::string manifestDigest;
        std::string protectionEpoch;
        std::string authorizationScope;
        bool requireSegmentManifests = false;
    };

    class ImmutableProtectedPublicationStore;

    struct ImmutableProtectedDataResult
    {
        bool success = false;
        ndn::Name dataName;
        std::string contentSha256;
        std::string errorMessage;
    };

    /** Request-owned observer for local work performed by Core callbacks. */
    struct CollaborationLocalWorkObserver
    {
        using Operation = void (*)(void*);
        using Observe = void (*)(const std::shared_ptr<void>& owner,
                                 std::string_view phase,
                                 Operation operation,
                                 void* operationContext);
        using AddCount = void (*)(const std::shared_ptr<void>& owner,
                                  std::string_view name,
                                  std::uint64_t value);

        std::shared_ptr<void> owner;
        Observe observe = nullptr;
        AddCount addCount = nullptr;
    };

    /** Native-only measurements for one collaboration object transfer. */
    struct CollaborationRecoveryMetric
    {
        std::string objectName;
        std::string groupName;
        std::string repairDataName;
        std::string repairWireSha256;
        std::string trigger;
        std::string terminalState;
        std::size_t missingPackets = 0;
        std::size_t originalRetriesBeforeRecovery = 0;
        bool recoveredBeforeOriginalRetry = false;
    };

    struct CollaborationTransferMetrics
    {
        /** SessionMac derives a key per name. DirectionMac takes a 32-byte
         * key already scoped to an admitted group or direction.
         * Both authenticate each packet's entire signed portion. */
        using MemberAuthMode = CollaborationMemberAuthMode;
        MemberAuthMode memberAuthMode = MemberAuthMode::AsymmetricSignature;
        /** Pin the certificate algorithm for exact Data or its manifest root.
         * NONE retains the default signer and normal trust-schema policy. */
        ndn::KeyType signatureKeyType = ndn::KeyType::NONE;
        std::shared_ptr<const std::vector<std::uint8_t>> sessionMacKey;
        /** Authenticate the manifest root with the selected MAC too. */
        bool rootUsesMemberMac = false;
        /** Prefetch every known exact name when the admitted wire budget permits. */
        bool prefetchWhole = false;

        bool
        usesMac() const
        {
          if (memberAuthMode == MemberAuthMode::AsymmetricSignature)
            return false;
          if (signatureKeyType != ndn::KeyType::NONE ||
              (memberAuthMode != MemberAuthMode::SessionMac &&
               memberAuthMode != MemberAuthMode::DirectionMac) ||
              !sessionMacKey || sessionMacKey->empty() ||
              (memberAuthMode == MemberAuthMode::DirectionMac && sessionMacKey->size() != 32))
            throw std::invalid_argument("missing or invalid collaboration MAC key");
          return true;
        }

        std::string actualDataName;
        std::optional<std::size_t> transportPayloadBytes;
        std::optional<std::size_t> metadataBytes;
        std::optional<std::size_t> wireBytes;
        std::optional<std::size_t> interestCount;
        std::optional<std::size_t> retryCount;
        std::optional<std::size_t> localCopyBytes;
        std::size_t receivedWireBytes = 0;
        std::size_t originalInterests = 0;
        std::size_t originalRetries = 0;
        std::size_t rootControlInterests = 0;
        std::size_t rootControlRetries = 0;
        std::size_t manifestCertificateSignatures = 0;
        std::size_t manifestCertificateValidations = 0;
        std::size_t manifestVerifiedMembers = 0;
        std::size_t manifestControlWireBytes = 0;
        /** Repair Interest expression attempts, including later canceled reads. */
        std::size_t repairInterests = 0;
        std::size_t repairRetries = 0;
        /** Legacy sidecar operation count; always zero for the in-band profile. */
        std::size_t repairFetches = 0;
        std::size_t repairWireBytes = 0;
        std::size_t repairPublishedWireBytes = 0;
        std::size_t fecRecoveryAttempts = 0;
        std::size_t fecRecoveredPackets = 0;
        std::size_t fecRejectedRepairs = 0;
        std::size_t arqFallbacks = 0;
        std::size_t validatedOriginalWireBytes = 0;
        std::size_t deadlineExpired = 0;
        std::size_t peakRetainedBytes = 0;
        std::string recoveryMode = "none";
        std::size_t recoveryGroupDataPackets = 0;
        std::vector<CollaborationRecoveryMetric> recovery;
        /** Optional request-owned observer supplied before an exact Data fetch. */
        CollaborationLocalWorkObserver localWorkObserver;
        double firstSegmentMs = 0;
        double deliveryMs = 0;
        std::size_t deliveryWindow = 0;
    };

    struct LargeDataResponsePublishResult
    {
        bool success = false;
        ndn::Name encryptedDataName;
        std::string objectId;
        std::string digest;
        std::string errorMessage;
    };

    struct LargeDataReferenceResponseResult
    {
        bool success = false;
        bool usedLargeDataReference = false;
        ndn_service_framework::ResponseMessage responseMessage;
        LargeDataResponsePublishResult largeData;
        std::string errorMessage;
    };

    class ServiceProvider
    {
        friend struct test::InvocationNamesOracle;
        friend struct test::TensorOriginalOracle;
        private:
            struct CollaborationInvocation;
            /** Internal Core adapter hook. Applications cannot provide
             * recovery policy or network fetch callbacks. */
            using ExactDataWireRecovery = std::function<std::optional<ndn::Buffer>(
                const ndn::Name&, const std::vector<ndn::Name>&,
                const std::vector<ndn::Buffer>&)>;
            // A Core-only availability check returns source and repair slot indices.
            using ExactDataRecoveryReady = std::function<
                std::optional<std::pair<std::size_t, std::size_t>>(
                std::size_t, const std::vector<ndn::Buffer>&,
                std::vector<std::size_t>&)>;
            struct ExactManifestRead
            {
                SegmentManifestScope scope;
                SegmentManifestLimits limits;
                std::chrono::steady_clock::time_point deadline;
                std::size_t pageCount;
                bool deferSourceAdmission = true;
                bool prefetchMembers = true;
            };
        public:
            enum class ExactDataFetchPhase { Published, AwaitPublication };
            struct ExactDataBatchResult
            {
                std::vector<ndn::Buffer> contents;
                CollaborationTransferMetrics metrics;
            };
            /** Move-only ownership of asynchronous exact reads. Destruction
             * cancels unfinished reads. Keep Provider/Face and callback
             * dependencies alive through get/cancel and Face draining. */
            class ExactDataFetchOperation
            {
              public:
                ExactDataFetchOperation(ExactDataFetchOperation&&) noexcept = default;
                ExactDataFetchOperation& operator=(ExactDataFetchOperation&&) noexcept;
                ~ExactDataFetchOperation();
                std::future_status wait_for(std::chrono::milliseconds duration) const;
                /** Poll on the sole waiting worker, assisting direction MAC checks.
                 *  Stop accepting checks at until and finish the last accepted check.
                 *  Face retains admission, progress and completion. */
                void pollMemberDataUntil(std::chrono::steady_clock::time_point until);
                std::optional<ExactDataBatchResult> get();
                CollaborationTransferMetrics metricsSnapshot() const;
                /** Notify once when a batch settles, or when a manifest read
                 * settles its root. Invoke inline if already ready. The
                 * continuation must only schedule work, never wait for Face. */
                void notifyWhenReadable(std::function<void()> continuation);
                /** Switch a content batch to published-Data retries after manifest admission. */
                void confirmPublication();
                /** Await the authenticated application's root Content on the handler worker. */
                std::optional<ndn::Buffer> getVerifiedManifest();
                /** Release proven member reads after the handler admits the root. */
                bool continueAfterManifest();
                /** Release members only when the root's actual source count matches. */
                bool continueAfterManifest(std::uint32_t expectedActualSources);
                void cancel();
              private:
                friend class ServiceProvider;
                struct Impl;
                explicit ExactDataFetchOperation(std::shared_ptr<Impl> impl)
                  : m_impl(std::move(impl)) {}
                std::shared_ptr<Impl> m_impl;
            };
            using ServiceKey = ndn::Name;

            struct AckDecision
            {
                bool status = false;
                bool suppressAck = false;
                std::string message;
                ndn::Buffer payload;
                // Opaque, DI-namespaced fields merged into the existing
                // ProviderCapabilityOffer TLV by Core. Generic capability
                // fields and the ACK payload remain independently owned.
                std::map<std::string, std::string> providerCapabilityFields;
                // Already-signed, progressively smaller DI field sets. Core
                // tries these in order and always adds the generic-only offer
                // as the final fallback when publishing an ACK.
                std::vector<std::map<std::string, std::string>>
                    providerCapabilityFieldFallbacks;
                std::optional<SelectionInputKeyOffer> selectionInputKeyOffer;
                std::optional<ReservationLease> reservationLease;
                // Provider-owned local retention horizon for pending
                // Request/Selection state. Zero keeps Core's bounded default.
                uint64_t pendingStateTtlMs = 0;
            };

            struct PeerNetworkMetric
            {
                ndn::Name srcPeer;
                ndn::Name dstPeer;
                double rttMs = 0.0;
                double bandwidthMbps = 0.0;
                double lossRate = 0.0;
                double jitterMs = 0.0;
                uint64_t observedAtMs = 0;
                double confidence = 1.0;
            };

            struct GenericProviderRuntimeHint
            {
                ndn::Name providerName;
                uint64_t queueLength = 0;
                uint64_t estimatedQueueWaitMs = 0;
                double cpuUtilization = 0.0;
                double gpuUtilization = 0.0;
                uint64_t freeMemoryMb = 0;
                uint64_t freeGpuMemoryMb = 0;
                std::vector<PeerNetworkMetric> peerMetrics;
            };

            struct PeerProbeCollection
            {
                std::vector<NetworkTelemetrySnapshot> observations;
                size_t requestedTargetCount = 0;
                size_t omittedTargetCount = 0;
                size_t requestedGoodputEdgeCount = 0;
                size_t omittedGoodputEdgeCount = 0;
            };

            using PeerProbeCollectionCallback =
                std::function<void(PeerProbeCollection)>;

            struct GenericAdmissionLease
            {
                std::string leaseId;
                ndn::Name providerName;
                ndn::Name requesterName;
                ndn::Name serviceName;
                uint64_t expiresAtMs = 0;
                ndn::Buffer resourceBindingProof;
                bool consumed = false;
            };

            struct GenericLeaseValidationResult
            {
                bool status = false;
                std::string reasonCode;
                std::string leaseId;
            };

            struct GenericAckMetadata
            {
                std::optional<GenericProviderRuntimeHint> runtimeHint;
                std::vector<GenericAdmissionLease> leaseOffers;
                std::string servicePayloadSchema;
                ndn::Buffer servicePayload;
            };

            struct DataProductReference
            {
                ndn::Name name;
                ndn::Name producerName;
                ndn::Name serviceName;
                std::string objectClass;
                std::string contentType = "application/octet-stream";
                std::string digest;
                uint64_t sizeBytes = 0;
                uint64_t segmentCount = 0;
                uint64_t freshnessMs = 0;
            };

            struct ServiceOperationStatus
            {
                std::string operationId;
                std::string operation;
                ndn::Name serviceName;
                ndn::Name providerName;
                ndn::Name requestId;
                std::string role;
                uint64_t attempt = 1;
                uint64_t epoch = 1;
                uint64_t sequence = 1;
                std::string state = "QUEUED";
                std::string reasonCode;
                std::string message;
                bool progressKnown = false;
                double progress = 0.0;
                std::optional<DataProductReference> resultReference;
                uint64_t retryAfterMs = 0;
                uint64_t createdAtMs = 0;
                uint64_t updatedAtMs = 0;
                uint64_t expiresAtMs = 0;
                std::string detailsSchema;
                ndn::Buffer detailsPayload;
            };

            struct ProviderCapabilityHint
            {
                ndn::Name providerName;
                ndn::Name serviceName;
                bool ready = true;
                std::string drainState = "ACTIVE";
                std::string reasonCode;
                std::string message;
                std::optional<GenericProviderRuntimeHint> runtimeHint;
                std::vector<GenericAdmissionLease> leaseOffers;
                std::optional<ServiceOperationStatus> operationStatus;
                std::string servicePayloadSchema;
                ndn::Buffer servicePayload;

                bool readyForNewRequest() const;
            };

            class ProviderAdmissionLeaseTable
            {
            public:
                void grant(GenericAdmissionLease lease);
                GenericLeaseValidationResult consume(
                    const std::string& leaseId,
                    const ndn::Name& requesterName,
                    const ndn::Name& providerName,
                    const ndn::Name& serviceName,
                    const ndn::Buffer& resourceBindingProof,
                    uint64_t nowMs);
                size_t size() const;

            private:
                mutable std::mutex m_mutex;
                std::map<std::string, GenericAdmissionLease> m_leases;
            };

            /** Per-object MAC key: HKDF-SHA256(sessionKey, objectName). */
            static std::vector<std::uint8_t>
            deriveCollaborationMacKey(const std::vector<std::uint8_t>& sessionKey,
                                      const ndn::Name& objectName);

            /** Sign one exact Data with its per-object HMAC-SHA256 tag. */
            static void
            signCollaborationDataWithSessionMac(ndn::Data& data,
                                                const std::vector<std::uint8_t>& sessionKey);

            /** Verify one exact Data's per-object HMAC-SHA256 tag. */
            static bool
            verifyCollaborationDataSessionMac(const ndn::Data& data,
                                              const std::vector<std::uint8_t>& sessionKey);

            static void
            signCollaborationDataWithMac(ndn::Data& data, const std::vector<std::uint8_t>& key,
                                         CollaborationMemberAuthMode mode);

            static bool
            verifyCollaborationDataMac(const ndn::Data& data, const std::vector<std::uint8_t>& key,
                                       CollaborationMemberAuthMode mode);

            static ndn::Buffer makeGenericAdmissionLeaseAckPayload(
                const GenericAdmissionLease& lease,
                const ndn::Buffer& servicePayload = ndn::Buffer());
            static ndn::Buffer makeGenericAckMetadataPayload(
                const GenericAckMetadata& metadata);
            static GenericAckMetadata parseGenericAckMetadataPayload(
                const ndn::Buffer& payload);
            static ndn::Buffer makePeerNetworkMetricPayload(
                const PeerNetworkMetric& metric);
            static std::optional<PeerNetworkMetric> parsePeerNetworkMetricPayload(
                const ndn::Buffer& payload);
            static ndn::Buffer makeDataProductReferencePayload(
                const DataProductReference& reference);
            static std::optional<DataProductReference> parseDataProductReferencePayload(
                const ndn::Buffer& payload);
            static ndn::Buffer makeServiceOperationStatusPayload(
                const ServiceOperationStatus& status);
            static std::optional<ServiceOperationStatus> parseServiceOperationStatusPayload(
                const ndn::Buffer& payload);
            static ndn::Buffer makeProviderCapabilityHintPayload(
                const ProviderCapabilityHint& hint);
            static std::optional<ProviderCapabilityHint> parseProviderCapabilityHintPayload(
                const ndn::Buffer& payload);

            struct GenericAdmissionLeaseValidationRequest
            {
                ndn::Name requesterName;
                ndn::Name providerName;
                ndn::Name serviceName;
                ndn::Name requestId;
                RequestMessage requestMessage;
                ServiceSelectionMessage selectionMessage;
                ndn::Buffer assignmentPayload;
            };

            using AckStrategyHandler =
                std::function<AckDecision(const RequestMessage&)>;

            struct AckRequestContext
            {
                ndn::Name requesterIdentity;
                ndn::Name serviceName;
                ndn::Name requestId;
                std::chrono::steady_clock::time_point deadline;
                uint64_t registrationGeneration = 0;
                std::shared_ptr<std::atomic<bool>> cancelled;

                bool isCancelled() const noexcept
                {
                    return !cancelled || cancelled->load(std::memory_order_relaxed);
                }
            };

            using AsyncAckCompletion = std::function<void(AckDecision)>;
            using AsyncAckStrategyHandler = std::function<void(
                const AckRequestContext&, const RequestMessage&,
                AsyncAckCompletion)>;

            using GenericAdmissionLeaseValidator =
                std::function<GenericLeaseValidationResult(
                    const GenericAdmissionLeaseValidationRequest&)>;

            using LegacyAckStrategyHandler =
                std::function<std::pair<bool, ndn::Block>(const RequestAckMessage&)>;

            using SimpleAckStrategyHandler =
                std::function<bool(const RequestMessage&)>;

            using RequestHandler =
                std::function<ResponseMessage(const ndn::Name& requesterIdentity,
                                              const ndn::Name& providerName,
                                              const ndn::Name& serviceName,
                                              const ndn::Name& requestId,
                                              const RequestMessage& requestMessage)>;

            using AsyncTargetedCompletion = std::function<void(ResponseMessage)>;
            /** A TargetedOnly handler that starts asynchronous work and
             * completes through Core's normal response finalizer. The
             * completion may be called from any thread and is one-shot. */
            using AsyncTargetedRequestHandler = std::function<void(
                const ndn::Name& requesterIdentity,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                const RequestMessage& requestMessage,
                AsyncTargetedCompletion completion)>;

            using StreamingHandler =
                std::function<void(const ndn::Name& requesterIdentity,
                                   const ndn::Name& providerName,
                                   const ndn::Name& serviceName,
                                   const ndn::Name& requestId,
                                   const RequestMessage& requestMessage,
                                   StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer)>;

            /** Application-owned model preparation hook for the generic
             * selection-gated deployment protocol. The Core invokes it only
             * after a valid Selection carrying DeploymentPlan. Returning a
             * ProviderReadyMessage does not authorize handler execution. */
            using DeploymentPrepareHandler = std::function<ProviderReadyMessage(
                const ndn::Name& requesterIdentity,
                const ndn::Name& providerIdentity,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                const RequestMessage& request,
                const DeploymentPlan& plan,
                const std::string& selectionDigest)>;
            using ProviderReadyPublisher = std::function<void(
                const ndn::Name& requesterIdentity,
                const ProviderReadyMessage& ready)>;
            /** Application-owned reservation transition. Core authenticates
             * and fences the exact-target decision before invoking it. */
            using R1SelectionDecisionHandler =
                std::function<SelectionDecisionReceipt(const SelectionDecision&)>;
            using R1ReservationTerminalHandler =
                std::function<void(const std::string& reservationId,
                                   const std::string& cause)>;

            void setDeploymentPrepareHandler(DeploymentPrepareHandler handler);
            void setProviderReadyPublisher(ProviderReadyPublisher publisher);
            void setR1SelectionDecisionHandler(
                const ndn::Name& serviceName,
                R1SelectionDecisionHandler handler);
            void setR1ReservationTerminalHandler(
                const ndn::Name& serviceName,
                R1ReservationTerminalHandler handler);
            void setGenericSelectionTxnStore(
                std::shared_ptr<GenericSelectionTxnStore> store);
            void registerOpaqueSelectionParticipant(
                const ndn::Name& serviceName,
                std::shared_ptr<OpaqueSelectionParticipant> participant);
            bool acceptExecutionActivate(const ExecutionActivateMessage& activation,
                                         std::string* rejectionReason = nullptr);

            using SimpleRequestHandler =
                std::function<ResponseMessage(const RequestMessage& requestMessage)>;

            enum class ServiceMode
            {
                Normal,
                // Targeted services accept Request->Response invocation from
                // a requester that already names this provider as the target.
                Targeted,
            };

            enum class ServiceInvocationMode
            {
                NormalOnly,
                TargetedOnly,
                NormalAndTargeted,
            };

            /**
             * How a scoped collaboration registration is authorized.
             *
             * The two modes answer different questions and must not be inferred
             * from each other. `ControllerRole` is the historical behaviour: the
             * Controller issues a synthetic `service/ROLE/<role>` permission, so a
             * deployment that changes which stage or rank a Provider executes must
             * also re-issue policy. `BaseService` authorizes on the plain service
             * grant alone, leaving the layout decision to an application that
             * validates the signed assignment; a Provider that lacks the service
             * permission is still refused, and a non-empty local role list is
             * still required to match before the handler runs.
             *
             * The mode is chosen in C++ at registration and bound to the same
             * registration generation. No request field, environment variable or
             * empty role list can switch it.
             */
            enum class CollaborationAuthorization
            {
                ControllerRole,
                BaseService,
            };

            enum class InputFetchDisposition
            {
                NOT_SCOPED,
                RETRIEVED,
                SHARED,
                MISSING
            };

            /** Runtime observations only; never part of a signed assignment. */
            struct CollaborationPreparationFetchReceipt
            {
                CollaborationPreparationFetchReceipt() = default;
                std::uint64_t assignmentBytes = 0;
                std::uint64_t assignmentObjects = 0;
                std::uint64_t scopeKeyBytes = 0;
                std::uint64_t scopeKeyObjects = 0;
                std::uint64_t artifactBytes = 0;
                std::uint64_t artifactObjects = 0;
                std::uint64_t inputBytes = 0;
                std::uint64_t inputObjects = 0;
                std::uint64_t inputPackets = 0;
                InputFetchDisposition inputDisposition = InputFetchDisposition::NOT_SCOPED;
                bool inputNestedInSelection = false;
                bool inputNestedInRequest = false;
                bool complete = false;
            };

            struct CollaborationAssignment
            {
                CollaborationRole role;
                ServiceName service;
                ndn::Name assignedArtifact;
                ndn::Name artifactDataName;
                bool requiresProvisioning = false;
                int provisioningTimeoutMs = 0;
                ndn::Buffer assignmentPayload;
                std::map<KeyScope, ndn::Buffer> scopeKeys;
                std::map<KeyScope, ndn::Name> scopeKeyDataNames;
                std::map<CollaborationRole, ndn::Name> roleProviders;
                ndn::Buffer artifactPayload;
                std::string selectionDigest;
                // Core sets this only after validating the Selection's event
                // key grant. It is runtime authority, never assignment wire.
                bool ownsStreamTerminal = false;
                // Runtime-only dispatch authority; never decoded from the
                // opaque assignment or serialized to the network.
                std::chrono::steady_clock::time_point workDeadline =
                    std::chrono::steady_clock::time_point::min();
                std::function<bool()> workCurrent;
                std::optional<CollaborationPreparationFetchReceipt> preparationFetchReceipt;
                std::string inputAdmissionProfile;
                DependencyTransportOptions dependencyTransport;
                std::map<CollaborationRole, std::vector<ndn::Name>> selectedRoleProviders;
                std::optional<CollaborationAdmissionLimits> admissionLimits;
                // Shared only by roles parsed from one local Selection dispatch.
                // This runtime evidence does not grant any role permission.
                std::shared_ptr<const std::vector<CollaborationRole>> localDispatchRoles;
                std::size_t localDispatchHandlerThreads = 0;
                uint64_t invocationAttempt = 0;
            };

            struct CollaborationData
            {
                SessionId sessionId;
                KeyScope keyScope;
                Topic topic;
                ndn::Name producer;
                CollaborationRole producerRole;
                uint64_t sequence = 0;
                ndn::Buffer payload;
            };

            class CollaborationContext
            {
            public:
                CollaborationContext(ServiceProvider& provider,
                                     ndn::Name requesterName,
                                     ndn::Name requestId,
                                     RequestMessage requestMessage,
                                     CollaborationAssignment assignment);

                SessionId sessionId() const;
                ndn::Name requesterName() const;
                CollaborationRole role() const;
                ndn::Name localProvider() const;
                const CollaborationAssignment& assignment() const;
                /** The handler may shorten its local deadline before dispatching worker tasks. */
                void limitWorkDeadline(std::chrono::steady_clock::time_point deadline);
                /**
                 * Fetch and admit the complete declared input set on this
                 * handler worker. The result retains the admitted packet owner;
                 * the handler must still check current authority before any
                 * later commit or publication. Do not call on Face or fetch
                 * workers, and keep Provider/Face alive until transfers drain.
                 */
                AdmittedInputSet requireInputs(
                    std::vector<CollaborationInputSpec> inputs,
                    InputSemanticValidator validate,
                    DependencyPlanResolver resolve = {});
                InputAdmissionOperation startInputAdmission(
                    std::vector<CollaborationInputSpec> inputs,
                    InputSemanticValidator validate,
                    DependencyPlanResolver resolve = {},
                    std::function<void(std::exception_ptr)> onFirstReadStarted = {},
                    std::function<bool()> onValidatedData = {});
                InputAdmissionResult admitResolvedInputs(
                    const std::vector<CollaborationInputSpec>& inputs,
                    std::vector<VerifiedInputObject> objects,
                    const InputSemanticValidator& validate);

                bool hasArtifact(const ndn::Name& artifactName) const;
                bool fetchArtifact(const ndn::Name& artifactName, int timeoutMs);
                std::optional<ndn::Buffer> getArtifact(const ndn::Name& artifactName) const;
                /** Fetch and decrypt a named object under this dispatch's service
                 * authority. Failure details stay available to native callers.
                 * Call from a worker, not the Face event loop. */
                LargeDataFetchResult fetchEncryptedLargeDataResult(
                    const ndn::Name& dataName,
                    const ndn::Name& serviceName = ndn::Name());
                /** Resolve the current User's canonical protected input under this dispatch. */
                LargeDataFetchResult fetchProtectedRequestInput(
                    const ProtectedRequestInputReference& reference,
                    std::chrono::steady_clock::time_point deadline =
                        std::chrono::steady_clock::time_point::max());
                std::optional<ndn::Buffer> fetchEncryptedLargeData(
                    const ndn::Name& dataName,
                    const ndn::Name& serviceName = ndn::Name());
                /** Fetch under this dispatch's original authority and deadline.
                 * Call from a worker, not the Face event loop. Missing runtime
                 * authority fails closed; no service override is accepted. */
                std::optional<ndn::Buffer> fetchEncryptedLargeDataCurrent(
                    const ndn::Name& dataName,
                    std::chrono::steady_clock::time_point deadline);
                /** Fetch a canonical protected manifest of the expected Producer. */
                std::optional<ndn::Buffer> fetchEncryptedLargeDataCurrent(
                    const ndn::Name& dataName, const ndn::Name& expectedProducer,
                    std::chrono::steady_clock::time_point deadline);
                /** Fetch a producer-owned immutable service-protected object.
                 * Exact typed-version name, all segment/key signer checks and
                 * the current-work fence are mandatory; no legacy fallback.
                 * Call only from a request-handler worker, never the Face loop.
                 */
                std::optional<ndn::Buffer> fetchImmutableProtectedDataCurrent(
                    const ndn::Name& exactName, const ndn::Name& expectedProducer,
                    std::chrono::steady_clock::time_point deadline);
                /** Fetch exact DigestSha256-signed segments for a root-authenticated
                 * encrypted object. The caller must validate the root/index descriptor,
                 * exact byte count and segment geometry before opening the object. */
                std::optional<ndn::Buffer> fetchDigestLargeDataCurrent(
                    const ndn::Name& dataPrefix, const ndn::Name& expectedProducer,
                    std::size_t expectedSegments, std::uint32_t segmentBytes,
                    std::uint64_t expectedBytes,
                    std::chrono::steady_clock::time_point deadline,
                    const ndn::Name& forwardingHint = {},
                    CollaborationTransferMetrics* metrics = nullptr);

                /** Capture a recent signed observation when admitting a retrieval lease. */
                std::string observedPeerBoot(const ndn::Name& peer) const;

                /** Call only after checking the object digest and opening its envelope. */
                void recordVerifiedFetch(const ndn::Name& source, const std::string& sourceBoot,
                                         size_t bytes, size_t firstBytes,
                                         const CollaborationTransferMetrics& metrics);

                /** Publish/reuse a static fact under the actual provider prefix.
                 * Core appends a typed version and retains original protected
                 * packets for the actor lifetime. Same-revision changed bytes
                 * fail; current service authorization/work authority are required.
                 * Worker-only: this synchronous API never blocks the Face loop.
                 */
                ImmutableProtectedDataResult publishImmutableProtectedData(
                    const ndn::Name& semanticPrefix, const ndn::Buffer& payload);
                /** Revoke this dispatch's current-work authority from any
                 * thread. Current-bound transfers and stream publication stop;
                 * this does not drain workers or send a terminal Response.
                 * Returns whether authority was newly revoked. A caller requiring
                 * a stream confirmation must also check streamCancelled(). */
                bool revokeCurrentWorkAuthority() noexcept;
                /** Track this Context's in-memory originals for explicit settlement.
                 * Call before handing the Context to a publishing worker. */
                void trackExactPacketRetention();
                /**
                 * End exact publication after the caller has verified that all
                 * consumers have finished. Returns true when the file reservation
                 * is released. A queued reader may require another check.
                 * Work and final Response authority remain active.
                 */
                bool tryReleaseExactPacketRetention();
                /** Query whether this dispatch still authorizes new work commits. */
                bool hasCurrentWorkAuthority() const noexcept;
                /** Unwrap one bounded application capsule on the KeyChain owner
                 * thread under this dispatch's current authority. Worker-only;
                 * consume borrows the secret synchronously on the calling worker
                 * and must not retain it. The application supplies exact AAD and
                 * validates its request/role/attempt binding before this call.
                 * This operation grants no additional execution permission. */
                bool consumeRecipientAssignmentCurrent(
                    const RecipientEncryptedAssignment& capsule,
                    const ndn::Name& expectedCertificate,
                    const std::string& expectedPublicKeyDigest,
                    const ndn::Buffer& associatedData,
                    std::chrono::steady_clock::time_point deadline,
                    const std::function<void(const ndn::Buffer&)>& consume);
                /** Admit one exact object key under this dispatch's current authority.
                 * The application first validates the table's model/role/context.
                 * Keys remain local to Context copies and never enter the shared
                 * receive-key cache. Worker-only; no execution permission is granted.
                 */
                bool installProtectedObjectKeyCurrent(
                    const LargeDataPublishResult& object,
                    const RecipientEncryptedAssignment& capsule,
                    const ndn::Name& recipientCertificate,
                    const std::string& publicKeyDigest, const ndn::Buffer& context,
                    std::chrono::steady_clock::time_point deadline);
                /** Sign one bounded application Data under this Provider's
                 * complete prefix. Worker-only; the actual KeyChain operation
                 * runs on Face under current dispatch authority. This does not
                 * publish Data. Failure preserves the caller's original Data. */
                bool signProducerPacketCurrent(ndn::Data& data,
                    std::chrono::steady_clock::time_point deadline);
                void fail(const std::string& reason);

                void publish(KeyScope keyScope,
                             Topic topic,
                             const ndn::Buffer& payload,
                             CollaborationLocalWorkObserver localWorkObserver = {});
                /**
                 * Publish one exact-name segmented object for collaboration.
                 *
                 * Use this family for large static or planned objects such as
                 * files, model artifacts, catalog snapshots, recordings, and
                 * DI tensor bundles. Consumers retrieve the returned name with
                 * fetchLarge(), which uses segmented Data / SegmentFetcher-style
                 * exact-name retrieval. Do not use StreamChunk for these objects
                 * unless an application explicitly needs a metadata-envelope
                 * experiment.
                 */
                ndn::Name publishLarge(KeyScope keyScope,
                                       Topic topic,
                                       const ndn::Buffer& payload,
                                       size_t maxSegmentSize = 7000,
                                       int freshnessMs = 60000);
                ndn::Name publishLarge(KeyScope keyScope,
                                       Topic topic,
                                       const ndn::Buffer& payload,
                                       size_t maxSegmentSize,
                                       int freshnessMs,
                                       CollaborationTransferMetrics* metrics);
                /**
                 * Publish one segmented object under a caller-chosen exact name.
                 *
                 * This is the preferred collaboration primitive when a plan or
                 * manifest already assigns the Data name, as in DI activation
                 * exchange. It is separate from the continuous stream substrate.
                 * Exact repeats retain original signed packets. Changed content,
                 * request/key binding, segmentation or freshness under the same
                 * name throws invalid_argument. Provider-lifetime retention is
                 * bounded to 8192 objects/128 MiB wire and 64 MiB plaintext per
                 * object; conservative packet reservation can reject smaller
                 * objects. Capacity or expired work returns an empty name.
                 */
                ndn::Name publishLargeNamed(KeyScope keyScope,
                                            const ndn::Name& dataName,
                                            const ndn::Buffer& payload,
                                            size_t maxSegmentSize = 7000,
                                            int freshnessMs = 60000);
                ndn::Name publishLargeNamed(KeyScope keyScope,
                                            const ndn::Name& dataName,
                                            const ndn::Buffer& payload,
                                            size_t maxSegmentSize,
                                            int freshnessMs,
                                            CollaborationTransferMetrics* metrics);
                /**
                 * Publish an object, then advertise its reference in the same collaboration.
                 * An empty result means that object publication or reference submission failed.
                 * Queued advertisements expire with the work that submitted them.
                 */
                ndn::Name publishLargeReference(
                    KeyScope keyScope, Topic dataTopic, const Topic& referenceTopic,
                    const ndn::Buffer& payload, LargeDataReference reference,
                    size_t maxSegmentSize = 7000, int freshnessMs = 60000);
                /** Reuse immutable ciphertext across authorized invocations.
                 * A private per-object key is granted only through this
                 * invocation's scope. Same-name content/protection changes fail.
                 * Retention shares the bounded exact-name publication owner.
                 */
                ndn::Name publishReusableLargeNamed(
                    KeyScope keyScope, const ndn::Name& dataName, const ndn::Buffer& payload,
                    size_t maxSegmentSize = 7000, int freshnessMs = 60000);
                /** Fetch an original using its current request/scope-bound key
                 * grant. Both transfers share one deadline, require the actual
                 * Producer signer and stop when work authority is revoked.
                 * The encoded transfer and decoded plaintext obey the supplied
                 * segment and plaintext bounds.
                 */
                std::optional<ndn::Buffer> fetchReusableLargeFromProducerCurrent(
                    const ndn::Name& dataName, KeyScope keyScope,
                    const ndn::Name& expectedProducer, int timeoutMs,
                    std::size_t maxPlaintextBytes = 64 * 1024 * 1024,
                    std::size_t maxSegments = 96 * 1024 * 1024 / ndn::MAX_NDN_PACKET_SIZE);
                /**
                 * Fetch one exact-name segmented collaboration object.
                 *
                 * This is the large-object counterpart to publishLarge() and
                 * publishLargeNamed(). It is intended for exact-name object
                 * retrieval, not continuous stream consumption.
                 */
                std::optional<ndn::Buffer> fetchLarge(const ndn::Name& dataName,
                                                      KeyScope keyScope,
                                                      int timeoutMs);
                std::optional<ndn::Buffer> fetchLarge(const ndn::Name& dataName,
                                                      KeyScope keyScope,
                                                      int timeoutMs,
                                                      std::size_t expectedSegments);
                std::optional<ndn::Buffer> fetchLarge(const ndn::Name& dataName,
                                                      KeyScope keyScope,
                                                      int timeoutMs,
                                                      std::size_t expectedSegments,
                                                      CollaborationTransferMetrics* metrics);
                /** Fetch a segmented collaboration object only when every
                 * validated Data segment is signed by the expected producer
                 * identity or one of its explicitly configured delegates. */
                std::optional<ndn::Buffer> fetchLargeFromProducer(
                    const ndn::Name& dataName,
                    KeyScope keyScope,
                    const ndn::Name& expectedProducer,
                    int timeoutMs,
                    std::size_t expectedSegments = 0,
                    CollaborationTransferMetrics* metrics = nullptr);
                /**
                 * Resolve a collaboration wire reference within the current work deadline.
                 * Pass the validated notification's Producer to bind the object to it.
                 */
                std::optional<ndn::Buffer> fetchLargeReference(
                    const ndn::Buffer& wire, KeyScope keyScope, int timeoutMs,
                    const ndn::Name& expectedProducer = {});
                /** Fetch under this dispatch's original authority and deadline.
                 * An authority change cancels the active segmented transfer. */
                std::optional<ndn::Buffer> fetchLargeFromProducerCurrent(
                    const ndn::Name& dataName,
                    KeyScope keyScope,
                    const ndn::Name& expectedProducer,
                    int timeoutMs);
                std::optional<ndn::Buffer> fetchLargeFromProducerCurrent(
                    const ndn::Name& dataName,
                    KeyScope keyScope,
                    const ndn::Name& expectedProducer,
                    std::chrono::steady_clock::time_point deadline,
                    std::function<bool()> additionalCurrent,
                    CollaborationTransferMetrics* metrics = nullptr);
                /**
                 * Publish request-scoped NDNSF_DATA_V1 segments through the
                 * SVSPubSub data path.  Each pair contains the complete
                 * segment Data name and the already-authenticated segment
                 * wire bytes; the transport must not wrap them in a second
                 * large-object envelope.
                 */
                bool publishDataV1Segments(
                    KeyScope keyScope,
                    const std::vector<std::pair<ndn::Name, ndn::Buffer>>& segments,
                    int freshnessMs = 60000);
                /**
                 * Fetch request-scoped NDNSF_DATA_V1 segment wires from a
                 * Provider's SVS publication stream.  The returned vector is
                 * ordered by segment number and contains no plaintext.
                 * ``expectedSegments == 0`` enables bounded in-subscription
                 * discovery: the caller-supplied decoder reads segment zero's
                 * authenticated manifest count, after which this same fetch
                 * waits for the exact complete segment set.
                 */
                std::optional<std::vector<ndn::Buffer>> fetchDataV1Segments(
                    KeyScope keyScope,
                    const ndn::Name& producerPrefix,
                    std::uint64_t operationIndex,
                    const std::string& producerRank,
                    const std::string& tensorDigest,
                    std::size_t expectedSegments,
                    std::size_t maxSegments,
                    int timeoutMs,
                    std::function<std::size_t(const ndn::Buffer&)>
                        segmentCountDecoder = {},
                    DataV1SegmentNameFilter nameFilter = {});
                /** Publish only the exact signed Data names authorized by a
                 * sealed V3 mayPublish contract. No SVS notification or
                 * process-local sequence is introduced. Current dispatch
                 * authority is required again at publication commit; rejection
                 * leaves originals, IMS and transfer metrics unchanged. */
                bool publishSignedExactData(
                    KeyScope keyScope,
                    const std::vector<std::pair<ndn::Name, ndn::Buffer>>& objects,
                    int freshnessMs = 60000);
                bool publishSignedExactData(
                    KeyScope keyScope,
                    const std::vector<std::pair<ndn::Name, ndn::Buffer>>& objects,
                    int freshnessMs,
                    CollaborationTransferMetrics* metrics);
                /** Express and, on timeout/Nack, re-express the same exact
                 * Interest name until the bounded deadline. The returned
                 * content is released only after trust-schema and expected
                 * producer-identity validation. */
                std::optional<ndn::Buffer> fetchSignedExactData(
                    KeyScope keyScope,
                    const ndn::Name& dataName,
                    const ndn::Name& expectedProducer,
                    int timeoutMs,
                    std::function<bool()> shouldCancel = {});
                std::optional<ndn::Buffer> fetchSignedExactData(
                    KeyScope keyScope,
                    const ndn::Name& dataName,
                    const ndn::Name& expectedProducer,
                    int timeoutMs,
                    std::function<bool()> shouldCancel,
                    CollaborationTransferMetrics* metrics);
                /** As above, and report whether the first exact read was
                 * issued. The callback receives an empty exception_ptr only
                 * after Face::expressInterest() returns; failures before that
                 * boundary receive the originating exception. */
                std::optional<ndn::Buffer> fetchSignedExactData(
                    KeyScope keyScope,
                    const ndn::Name& dataName,
                    const ndn::Name& expectedProducer,
                    int timeoutMs,
                    std::function<bool()> shouldCancel,
                    CollaborationTransferMetrics* metrics,
                    std::function<void(std::exception_ptr)> onFirstReadStarted);
                /** Retain a producer-readiness Interest until the remaining
                 * fetch deadline, renewing it at the normal recovery cadence.
                 * Published preserves the existing exact-pull behavior. */
                std::optional<ndn::Buffer> fetchSignedExactData(
                    KeyScope keyScope,
                    const ndn::Name& dataName,
                    const ndn::Name& expectedProducer,
                    int timeoutMs,
                    std::function<bool()> shouldCancel,
                    CollaborationTransferMetrics* metrics,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    ExactDataFetchPhase phase);
                /** Fetch exact names concurrently on the Face owner without
                 * one worker per packet. Results retain input order. Any
                 * failure aborts the batch; the first-read callback covers
                 * dispatch of all original Interests. */
                std::optional<std::vector<ndn::Buffer>> fetchSignedExactDataBatch(
                    KeyScope keyScope,
                    const std::vector<ndn::Name>& dataNames,
                    const ndn::Name& expectedProducer,
                    int timeoutMs,
                    std::function<bool()> shouldCancel,
                    CollaborationTransferMetrics* metrics,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    ExactDataFetchPhase phase);
                /** As above, notifying progress on the Face owner after each
                 * exact producer/signature validation. Returning false or
                 * throwing aborts the batch. Call off the Face owner thread. */
                std::optional<std::vector<ndn::Buffer>> fetchSignedExactDataBatch(
                    KeyScope keyScope,
                    const std::vector<ndn::Name>& dataNames,
                    const ndn::Name& expectedProducer,
                    int timeoutMs,
                    std::function<bool()> shouldCancel,
                    CollaborationTransferMetrics* metrics,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    ExactDataFetchPhase phase,
                    std::function<bool()> onValidatedData);
                /** Queue a batch and return immediately; handlers own network
                 * progress. No packet or readiness waiting thread is started. */
                ExactDataFetchOperation startSignedExactDataBatch(
                    KeyScope keyScope,
                    const std::vector<ndn::Name>& dataNames,
                    const ndn::Name& expectedProducer,
                    int timeoutMs,
                    std::function<bool()> shouldCancel,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    ExactDataFetchPhase phase,
                    std::function<bool()> onValidatedData = {});
                /**
                 * Fetch ordered results with at most maxOutstanding unfinished names.
                 * Zero selects capacity 128; the hard capacity is 256. Start up
                 * to 32 exact Interests without probing and adapt within capacity.
                 * The first-read callback follows initial-window dispatch;
                 * validated Data grants new credits and retries share the window.
                 */
                ExactDataFetchOperation startSignedExactDataBatch(
                    KeyScope keyScope,
                    const std::vector<ndn::Name>& dataNames,
                    const ndn::Name& expectedProducer,
                    int timeoutMs,
                    std::function<bool()> shouldCancel,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    ExactDataFetchPhase phase,
                    std::function<bool()> onValidatedData,
                    std::size_t maxOutstanding);
                /** Observe local work for every packet in an asynchronous batch. */
                ExactDataFetchOperation startSignedExactDataBatch(
                    KeyScope keyScope,
                    const std::vector<ndn::Name>& dataNames,
                    const ndn::Name& expectedProducer,
                    int timeoutMs,
                    std::function<bool()> shouldCancel,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    ExactDataFetchPhase phase,
                    std::function<bool()> onValidatedData,
                    std::size_t maxOutstanding,
                    CollaborationLocalWorkObserver localWorkObserver);
                /** Strict exact fetch. Include collaboration-input.hpp to use
                 * the result; maxOutstanding must be positive and bounded. */
                VerifiedExactDataFetchOperation startVerifiedSignedExactDataBatch(
                    KeyScope keyScope, const std::vector<ndn::Name>& dataNames,
                    const ndn::Name& expectedProducer, int timeoutMs,
                    std::function<bool()> shouldCancel,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    ExactDataFetchPhase phase, std::function<bool()> onValidatedData,
                    std::size_t maxOutstanding,
                    std::size_t maxWireBytes = 64 * 1024 * 1024);
                void subscribe(KeyScope keyScope,
                               Topic topicPrefix,
                               std::function<void(const CollaborationData&)> onData);
                void subscribe(KeyScope keyScope,
                               Topic topicPrefix,
                               std::function<void(CollaborationContext&,
                                                  const CollaborationData&)> onData);
                /**
                 * Allow encrypted collaboration Data for this request only
                 * when its scope and topic match the supplied binding.
                 *
                 * This is useful for applications that consume through
                 * waitOne()/waitFor(): the receive filter is installed before
                 * any Data is decrypted, so unrelated role traffic is dropped
                 * without attempting authentication with the wrong scope key.
                 */
                void allowData(KeyScope keyScope, Topic topicPrefix);
                std::optional<CollaborationData> waitOne(KeyScope keyScope,
                                                         Topic topicPrefix,
                                                         int timeoutMs);
                std::vector<CollaborationData> waitFor(KeyScope keyScope,
                                                       Topic topicPrefix,
                                                       size_t minCount,
                                                       int timeoutMs);
                void reportOperationStatus(ServiceOperationStatus status);
                void publishFinalResponse(const ndn::Buffer& payload);
                /**
                 * Publish a terminal unary failure while preserving an
                 * application payload for the requester callback. Selected
                 * nonterminal stream roles may report failures here; the
                 * stream terminal owner must use failStream() instead.
                 */
                void publishFinalFailureResponse(const ndn::Buffer& payload,
                                                 const std::string& errorInfo);

                /** Streamed DI bridge over the already-selected collaboration.
                 * These methods are valid only when the original Request carried
                 * StreamRequestOptions and Core attached its publisher after
                 * Selection; they never allocate another request or plan. */
                bool isStreamed() const;
                uint64_t publishStreamEvent(const ndn::Buffer& payload);
                bool finishStream(const ndn::Buffer& payload,
                                  StreamFinishReason reason);
                bool failStream(StreamedInvocationErrorCode code,
                                const std::string& message);
                /**
                 * Mark this selected collaboration role complete without
                 * publishing a user-facing Response.  This is required for
                 * non-final streamed DI roles: only the final role owns End
                 * and the terminal Response, while every other role must
                 * still release its provider-side pending request/lease.
                 */
                bool completeRole();
                bool streamCancelled() const;
                std::chrono::milliseconds streamRemainingDeadline() const;

                using Continuation = std::function<void(CollaborationContext&)>;
                using Resume = std::function<bool(Continuation)>;
                /** Yield this scoped handler. The one-shot resume callback
                 *  queues a continuation on the Provider handler executor.
                 *  Retain the callback, not a reference to this context. */
                Resume defer();

                /** Reserve one handler queue slot for an owned work completion.
                 *  If admission closes, the continuation is discarded on the
                 *  handler executor so its captures can safely drain there.
                 *  The caller holds retainDeferredWork() until its work drains.
                 */
                Resume deferOwnedWork();
                /** Anchor the step to the invocation timer. The returned
                 *  notification can be held by an input borrowed by the step
                 *  without retaining the step. Retirement queues its cleanup.
                 */
                std::function<void()> deferOwnedWork(Continuation next);

                /**
                 * Retain the context and registration drain lease for submitted work.
                 * Acquire once after defer(), and release when that work and its
                 * callbacks stop borrowing the context. The registration owner must
                 * drain before destroying its Provider. This lease cannot resume or
                 * authorize an invocation and must stay outside the invocation.
                 */
                std::shared_ptr<void> retainDeferredWork();

                using WorkRetirement = std::function<void(std::function<void()>)>;
                /** Retain the registration before submission and reserve one handler
                 *  turn for cleanup after a closed invocation's work settles. The
                 *  reserved turn grants no work authority. */
                WorkRetirement reserveOwnedWork();

                /** Submit a dependency completion whose data is already available.
                 *  Tasks must finish without waiting for another fetch worker.
                 */
                std::function<bool(std::function<void()>)> makeDependencyCompletionSubmitter();
                std::function<bool(std::function<void()>)> makeDependencyCompletionSubmitter(
                    bool allowHandler);
                /** Independent inputs may use both fetch workers. Handler work stays serial. */
                std::function<bool(std::function<void()>)> makeDependencyCompletionSubmitter(
                    bool allowHandler, bool parallelInputs);
                bool usesHandlerForCollaborationCompletions() const noexcept;
                /** Attach a service's ready queue to this serial handler. Keep the
                 * returned notification while the service owns the source. */
                std::function<void()> attachHandlerWorkSource(BoundedWorkerPool::WorkSource run);

            private:
                friend struct CollaborationInvocation;
                std::weak_ptr<CollaborationInvocation> m_invocation;
                friend class ndnsf::di::NdnsfCollaborationDependencyIo;
                friend struct test::ExactPublicationOracle;
                friend struct test::Spec226RecoveryOracle;
                ExactDataFetchOperation startAuthenticatedExactDataBatch(
                    const KeyScope& keyScope, const std::vector<ndn::Name>& dataNames,
                    const ndn::Name& expectedProducer, int timeoutMs,
                    std::function<bool()> shouldCancel,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    ExactDataFetchPhase phase, std::function<bool()> onValidatedData,
                    std::size_t maxOutstanding, CollaborationLocalWorkObserver localWorkObserver,
                    const CollaborationTransferMetrics* memberAuth);
                VerifiedExactDataFetchOperation startVerifiedSignedExactDataBatchImpl(
                    KeyScope keyScope, const CollaborationRole& producerRole,
                    const std::vector<ndn::Name>& dataNames,
                    const ndn::Name& expectedProducer, int timeoutMs,
                    std::function<bool()> shouldCancel,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    ExactDataFetchPhase phase, std::function<bool()> onValidatedData,
                    std::size_t maxOutstanding, std::size_t maxWireBytes,
                    std::function<void()> onReady,
                    ExactDataWireRecovery recoverMissing = {},
                    bool hybridKeyBootstrap = false,
                    std::vector<std::size_t> optionalSlots = {},
                    ExactDataRecoveryReady recoveryReady = {},
                    std::optional<ExactManifestRead> manifestRead = std::nullopt);
                InputAdmissionResult admitResolvedInputsImpl(
                    const std::vector<CollaborationInputSpec>& inputs,
                    std::vector<VerifiedInputObject> objects,
                    const InputSemanticValidator& validate, std::shared_ptr<void> retention);
                std::optional<ndn::Buffer> fetchProtectedDataCurrent(
                    const ndn::Name& dataName, const ndn::Name& expectedProducer,
                    std::chrono::steady_clock::time_point deadline);
                auto makeCurrentWorkCheck(std::chrono::steady_clock::time_point deadline) const;
                std::function<bool()> currentWorkPredicate(
                    std::chrono::steady_clock::time_point deadline) const;
                std::function<bool()> currentExactPublicationPredicate() const;
                std::function<bool()> cancelWhenWorkNotCurrent(
                    std::function<bool()> external) const;
                bool consumeCurrentCrypto(std::chrono::steady_clock::time_point deadline,
                    std::size_t maxOutputBytes,
                    std::function<bool(ServiceProvider&, ndn::Buffer&)> operation,
                    const std::function<void(const ndn::Buffer&)>& consume);
                // Retain the complete signed batch before any serving side effect.
                bool publishOwnedExactData(KeyScope keyScope,
                    const std::vector<std::pair<ndn::Name, ndn::Buffer>>& objects,
                    int freshnessMs, CollaborationTransferMetrics* metrics,
                    std::vector<std::shared_ptr<const ndn::Data>>& originals,
                    std::size_t maxWireBytes, std::uint64_t maxRetainedDiskBytes = 0,
                    std::size_t memberWindow = 0);
                bool replayOwnedExactData(KeyScope keyScope,
                    const std::vector<std::shared_ptr<const ndn::Data>>& originals,
                    CollaborationTransferMetrics* metrics);
                /** Release the acknowledged MAC-authenticated originals from
                 * this invocation's in-memory serial publication.
                 */
                void retireMemberAuthenticatedExactData(
                    ndn::span<const std::shared_ptr<const ndn::Data>> originals,
                    bool retainFinalReply = false);
                void scheduleFinalReplyRetirement(
                    ndn::span<const std::shared_ptr<const ndn::Data>> originals);

                class ExactManifestPublication
                {
                public:
                    ExactManifestPublication(const ExactManifestPublication&) = delete;
                    ExactManifestPublication& operator=(const ExactManifestPublication&) = delete;

                private:
                    friend class CollaborationContext;
                    ExactManifestPublication(std::weak_ptr<const std::atomic<bool>> owner,
                        ndn::Name requester,
                        ndn::Name request, KeyScope scope,
                        std::vector<std::shared_ptr<const ndn::Data>> packets)
                      : m_owner(std::move(owner))
                      , m_requester(std::move(requester))
                      , m_request(std::move(request))
                      , m_scope(std::move(scope))
                      , m_packets(std::move(packets))
                    {
                    }

                    std::weak_ptr<const std::atomic<bool>> m_owner;
                    ndn::Name m_requester;
                    ndn::Name m_request;
                    KeyScope m_scope;
                    std::vector<std::shared_ptr<const ndn::Data>> m_packets;
                    ndn::Name m_retainedRoot;
                    // Serialized with commit and replay under the Provider cache lock.
                    mutable bool m_retired = false;
                };

                std::shared_ptr<const ExactManifestPublication>
                publishManifestAuthenticatedExactData(
                    KeyScope keyScope, const SegmentManifestScope& scope,
                    const SegmentManifestLimits& limits,
                    ndn::span<const ndn::ConstBufferPtr> contents,
                    ndn::span<const uint8_t> applicationManifest, int freshnessMs,
                    CollaborationTransferMetrics* metrics, std::uint64_t maxRetainedDiskBytes = 0,
                    bool prefetchWhole = false);

                /** Read a planned member set without a manifest root.
                 *
                 *  The approved Spec 285 edge-salt exception lets the plan carry
                 *  the geometry, so the object is fetched as its members only.
                 *  The selected MAC verifies each slot. With memberAuth and a
                 *  nonzero maxRetainedWireBytes, strict deadline and wire limits
                 *  apply even when returning only authenticated Content. */
                ExactDataFetchOperation
                startMemberAuthenticatedExactData(
                    const KeyScope& keyScope, const std::vector<ndn::Name>& memberNames,
                    const ndn::Name& expectedProducer,
                    std::chrono::steady_clock::time_point deadline,
                    std::function<bool()> shouldCancel,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    std::function<bool()> onValidatedData, std::size_t maxOutstanding,
                    CollaborationLocalWorkObserver observer, std::function<void()> onComplete,
                    const CollaborationTransferMetrics* memberAuth = nullptr,
                    bool retainOriginalWire = false, std::size_t maxRetainedWireBytes = 0);

                ExactDataFetchOperation
                startVerifiedManifestAuthenticatedExactData(
                    const KeyScope& keyScope, const SegmentManifestScope& scope,
                    const SegmentManifestLimits& limits,
                    std::chrono::steady_clock::time_point deadline,
                    std::function<bool()> shouldCancel,
                    std::function<void(std::exception_ptr)> onFirstReadStarted,
                    std::function<bool()> onValidatedData, std::size_t maxOutstanding,
                    CollaborationLocalWorkObserver observer = {},
                    std::function<void()> onComplete = {},
                    const CollaborationTransferMetrics* memberAuth = nullptr,
                    bool prefetchMembers = true);

                bool
                replayManifestAuthenticatedExactData(
                    const KeyScope& keyScope, const ExactManifestPublication& publication,
                    CollaborationTransferMetrics* metrics);

                /** Release one in-memory publication. The receipt cannot be replayed.
                 * Keep the final reply available to exact Interests through its
                 * freshness interval, bounded by the work deadline.
                 */
                void
                retireManifestAuthenticatedExactData(
                    const KeyScope& keyScope, const ExactManifestPublication& publication,
                    bool retainFinalReply = false);

                bool commitManifestAuthenticatedExactData(
                    const KeyScope& keyScope, const ExactManifestPublication& publication,
                    CollaborationTransferMetrics* metrics, std::uint64_t maxRetainedDiskBytes,
                    bool prefetchWhole = false);

                bool hasRetainedExactData(const ndn::Name& name);
                std::weak_ptr<RetainedPackets> m_retainedExactPacketSet;
                std::shared_ptr<std::set<ndn::Name>> m_retainedMemoryNames;
                void releaseMemoryPacketsLocked();
                std::shared_ptr<StreamEventPublisher> streamPublisher() const;
                ServiceProvider& m_provider;
                ndn::Name m_requesterName;
                ndn::Name m_requestId;
                RequestMessage m_requestMessage;
                CollaborationAssignment m_assignment;
                const ndn::Name m_pendingKey;
                const ndn::Name& collaborationKey() const
                {
                    return m_requestMessage.isInvocationV3() ? m_pendingKey : m_requestId;
                }
                std::shared_ptr<ScopedProtectedObjectKeys> m_objectKeys;
                std::shared_ptr<std::atomic<bool>> m_workAuthorityRevoked =
                    std::make_shared<std::atomic<bool>>(false);
                std::shared_ptr<std::atomic<bool>> m_exactPublicationClosed =
                    std::make_shared<std::atomic<bool>>(false);
                std::shared_ptr<std::mutex> m_workAuthorityCommitMutex =
                    std::make_shared<std::mutex>();
                bool m_streamTerminal = false;
            };

            using CollaborationHandler =
                std::function<void(CollaborationContext& ctx,
                                   const RequestMessage& initialRequest)>;

            // Test-only publication boundary for LocalMockTag integration
            // fixtures. Production instances publish through SVSPubSub.
            using LocalPublicationHandler =
                std::function<void(const ndn::Name& messageName,
                                   const ndn::Buffer& wire)>;

            enum class ProviderRequestLifecycleState
            {
                REQUEST_OBSERVED,
                ACK_ADMISSION_CHECKED,
                ACK_SUPPRESSED_OVERLOAD,
                ACK_PUBLISHED,
                SELECTION_RECEIVED,
                EXECUTION_STARTED,
                EXECUTION_DONE,
                RESPONSE_PUBLISHED,
                PROVIDER_REQUEST_EXPIRED,
            };

            struct ProviderRequestLifecycleStatus
            {
                ndn::Name requestId;
                ndn::Name serviceName;
                ndn::Name providerName;
                ProviderRequestLifecycleState state =
                    ProviderRequestLifecycleState::REQUEST_OBSERVED;
                uint64_t requestObservedTimestampUs = 0;
                uint64_t ackAdmissionDecisionTimestampUs = 0;
                uint64_t ackPublishedOrSuppressedTimestampUs = 0;
                std::string suppressionReason;
                size_t providerPendingCountAtDecision = 0;
                uint64_t eventLoopLagUs = 0;
                uint64_t selectionLagUs = 0;
                uint64_t selectionReceivedTimestampUs = 0;
                uint64_t executionStartTimestampUs = 0;
                uint64_t executionDoneTimestampUs = 0;
                uint64_t responsePublishedTimestampUs = 0;
                std::string finalStatus;
            };

            using ProviderRequestLifecycleCallback =
                std::function<void(const ProviderRequestLifecycleStatus&)>;

            struct LocalMockTag
            {
            };

            ServiceProvider(ndn::Face& face, ndn::Name group_prefix, ndn::security::Certificate identityCert, ndn::security::Certificate attrAuthorityCertificate,std::string trustSchemaPath);
            ServiceProvider(ndn::Face& face,
                            ndn::Name group_prefix,
                            ndn::security::Certificate encryptionCert,
                            ndn::security::Certificate signingCert,
                            ndn::security::Certificate attrAuthorityCertificate,
                            std::string trustSchemaPath);
            ServiceProvider(LocalMockTag,
                            ndn::Face& face,
                            ndn::Name group_prefix,
                            ndn::security::Certificate identityCert,
                            ndn::security::Certificate attrAuthorityCertificate,
                            std::string trustSchemaPath);
            ServiceProvider(LocalMockTag,
                            ndn::Face& face,
                            ndn::Name group_prefix,
                            ndn::security::Certificate encryptionCert,
                            ndn::security::Certificate signingCert,
                            ndn::security::Certificate attrAuthorityCertificate,
                            std::string trustSchemaPath);
            virtual ~ServiceProvider();

            void init();

            /** Publish one immutable, provider-signed exact-name Data under the
             * provider's own NDNSF-DI namespace. Bounded to one NDN packet,
             * retained in the local IMS and never published to Repo or SVS.
             * Returns false on namespace, size, signing or wire rejection. */
            bool publishProviderExactData(const ndn::Name& exactName,
                                          const ndn::Buffer& payload,
                                          int freshnessMs = 60000);

            /**
             * Install an SVSPubSub instance on a LocalMock provider.
             *
             * This is intentionally restricted to the LocalMock construction
             * path so in-process integration tests can exercise the same
             * production collaboration transport without entering NAC-ABE
             * bootstrap. Normal providers create their SVS instance during
             * construction and must not call this hook.
             */
            void attachLocalMockPubSubForTest(
                std::shared_ptr<ndn::svs::SVSPubSub> pubSub);

            /**
             * Install only the LocalMock exact-Data/IMS interest filters.
             *
             * This keeps the LocalMock publication callback path intact while
             * allowing a test to fetch Data objects retained in the Provider
             * IMS.  It intentionally does not attach an SVSPubSub instance or
             * change publication semantics.
             */
            void installLocalMockDataIngressForTest();

            /**
             * Seed a receive key for a LocalMock integration test.  This keeps
             * the test on the real HybridMessageEnvelope ingress while
             * intentionally omitting the controller/NAC bootstrap from the
             * transport gate.
             */
            void cacheHybridReceiveKeyForTest(const std::string& keyId,
                                              const std::string& epochId,
                                              const ndn::Buffer& key);
            /** Evict only a Producer-owned prefix in an explicit LocalMock fixture. */
            size_t evictImsPrefixForTest(const ndn::Name& prefix);
            /** Deterministic publication boundaries for native race tests.
             * Configure only while the fixture is idle; hooks hold no authority
             * or controller lock and are empty in normal operation. */
            void setImmutablePublicationHooksForTest(
                std::function<void()> queued,
                std::function<void(const ndn::Name&)> beforeCommit,
                std::function<void(const ndn::Name&)> afterCommit);

            /**
             * Prime one LocalMock outbound epoch and return the matching key to
             * the integration fixture.  The fixture installs it in the peer's
             * receive cache, modelling a completed NAC-ABE MessageKey exchange
             * while retaining the real encrypted ACK/Response wire path.
             */
            HybridMessageKey prepareHybridSendKeyForTest(
                const ndn::Name& serviceName,
                const std::string& messageType);

            /**
             * Mark the LocalMock response epoch as already wrapped.  The
             * in-process transport gate has no controller/NAC-ABE producer,
             * so this lets it verify the real encrypted Response publication
             * without silently replacing the post-Selection path with a
             * plaintext callback.
             */
            void markHybridResponseKeyWrappedForTest(
                const ndn::Name& serviceName);

            /** Bind LocalMock signing to the fixture KeyChain that owns the
             * supplied certificate and private key. Production providers keep
             * using their process KeyChain. */
            void useSigningKeyChainForTest(ndn::KeyChain& keyChain);

            /** Switch LocalMock Data signing to another certificate belonging
             * to this Provider's identity inside the bound test KeyChain. */
            void useSigningCertificateForTest(
                const ndn::security::Certificate& cert);

            /** Reload the LocalMock validator trust schema from a test
             * trust.conf file. */
            void reloadTrustSchemaForTest(const std::string& trustSchemaPath);

            /** Return whether the active LocalMock NAC-ABE Consumer has
             * obtained its DKEY. */
            bool isNacConsumerReadyForTest();

            /** Return whether the active LocalMock NAC-ABE Producer has
             * obtained public parameters. */
            bool isNacProducerReadyForTest();

            /** Re-issue the LocalMock NAC-ABE Producer public-parameter
             * fetch after fixture transport wiring is complete. */
            void refreshNacProducerForTest();

            ndn::Name getName();

            /** Public names of the certificate used for Provider-signed Data.
             * These expose no private key material and let an external
             * application signer select the exact Provider signing key. */
            ndn::Name getSigningKeyName() const;
            ndn::Name getSigningCertificateName() const;

            /** Sign Producer-owned Data from a trusted worker without a collaboration.
             * The guard and deadline bound local publication work, not service permission.
             * Uses the existing bounded Face owner; failure preserves the caller's Data.
             */
            bool signProducerDataUntil(ndn::Data& data,
                std::chrono::steady_clock::time_point deadline,
                const std::function<void()>& requireCurrent);

            /** Create the sole Core-owned semantic-name live-stream publisher. */
            std::shared_ptr<LiveStreamPublisher>
            createLiveStream(const LiveStreamDefinition& definition);

            /** Create the additive high-level stream facade. */
            std::shared_ptr<StreamPublisher>
            createStream(const StreamConfig& config);

            void fetchPermissionsFromController(const ndn::Name& controllerPrefix);
            /** Re-fetch the identity-wide ProviderPermission renewal after an
             * already-installed policy status advanced to a newer
             * ControllerVersion (a revocation discovered through the
             * scheduled refresh).  Cold-bootstrap first installs skip this:
             * the enclosing bootstrap already fetched permissions. */
            void refreshProviderPermissionsAfterAdvance(
                const ndn::Name& serviceName);
            void applyPermissionResponse(const PermissionResponse& response);
            /** Install a Controller-signed policy status after the enclosing
             * Data has passed the configured trust validator. */
            bool installControllerStatus(const PolicyStatusData& status,
                                         bool controllerSignatureValid = true,
                                         bool freshQuery = false);
            /** Persist an accepted Controller status Data (opt-in durable
             * mode, FR-039); no-op when the store is disabled. */
            void persistAcceptedControllerStatus(
                const ndn::Data& validatedData,
                const PolicyStatusData& status);
            /** Restore persisted per-service statuses after startup (opt-in
             * durable mode, FR-039): unexpired, never-superseded records are
             * re-verified against the configured trust anchor and seeded as
             * authority; each seed schedules a bounded online confirmation
             * refresh whose Controller answer is authority. */
            void restorePersistedRuntimeStatuses();
            std::optional<ControllerVersion> getControllerVersion() const;
            std::optional<ControllerVersion> getControllerVersion(
                const ndn::Name& serviceName) const;
            /**
             * Return whether the current provider authorization table contains
             * permission for the requested service.  This is a runtime
             * readiness query, not an authorization bypass; request handling
             * still performs its own permission check.
            */
            bool hasProviderPermissionForService(const ndn::Name& serviceName) const;

            /** Invoked when a refreshed permission record no longer grants any service this Provider serves.
             *  The host application decides what stopping means for it; the Provider only reports the fact. */
            void setAuthorityWithdrawnHook(std::function<void(const std::vector<std::string>&)> hook)
            {
                m_authorityWithdrawnHook = std::move(hook);
            }
            /** Return whether NAC-ABE public parameters and the Provider DKEY
             * are installed so protected incoming requests can be decrypted. */
            bool isRequestDecryptionReady();

            /** True while a posted callback that captured this provider still holds its owner token.
             *  A shutdown path uses it to keep processing events until queued completions have run:
             *  the destructor waits for this count, and a stopped executor never runs them. */
            bool hasPendingOwnerTokens() const noexcept;
            /** Defer optional measurements while holding an offer or executing a request. */
            bool hasPendingOfferOrExecution() const
            {
                std::lock_guard<std::mutex> lock(m_pendingRequestMutex);
                return m_exclusiveAck.occupied() ||
                       m_selectedOutstandingRequests.load(std::memory_order_relaxed) != 0;
            }
            /** Refuse new owner-token acquisitions and close existing registrations.
             *  A shutdown path calls this before draining queued completions so new
             *  work cannot keep extending the drain. Idempotent; the destructor
             *  performs the same steps again. */
            void stopOwnerAdmission() noexcept;
            size_t getCurrentPolicyEpoch() const;
            size_t getCurrentPolicyEpoch(const ndn::Name& serviceName) const;
            static bool handlePermissionResponseData(const ndn::Data& data,
                                                     const ndn::Name& identity,
                                                     ndn::KeyChain& keyChain,
                                                     ServiceAuthorizationTable& permissionTable);

            size_t getPendingRequestCountForTesting() const;
            size_t getSelectedOutstandingRequestCountForTesting() const;
            size_t getPendingProviderTokenCountForTesting() const;
            size_t getCleanupInvocationCountForTesting() const;
            size_t getTokenConsumeCountForTesting() const;
            void setPendingRequestTimeoutGrace(ndn::time::milliseconds grace);
            void setPerformanceMode(bool enabled);
            void setHandlerThreads(size_t n);
            /** Reuse the application pool for nonblocking collaboration completions.
             * Configure before processing events. Synchronous reads retain the fetch pool. */
            void enableHandlerForCollaborationCompletions();

            using CollaborationReadFaces = std::array<std::shared_ptr<ndn::Face>, 4>;
            /** Isolate large remote batches from the publisher's pending Interests.
             * Configure once before use, with distinct connections to the same forwarder
             * on this Provider's event loop. By default all reads use the primary Face.
             */
            void
            setCollaborationReadFaces(CollaborationReadFaces faces);

            /** Give one registered synchronous unary service an independent bounded worker.
             * Configure on the Face thread or before the Provider starts processing events. */
            void reserveUnaryHandler(const ndn::Name& serviceName);
            size_t getHandlerThreads() const;
            size_t getHandlerQueueDepth() const;
            /** Validate original Data with the configured trust and Producer policy.
             * Standard certificates instead bind the exact subject to producer
             * and validate the issuer through that same configured trust schema.
             * Accepted certificates seed candidates, never new trust anchors.
             * Network callers run on a handler worker, never the Face thread.
             * Admission is bounded; shutdown or deadline expiration rejects the packet.
             * This validates an object, not service permission or storage authorization.
             */
            bool validateProducerPacketWireUntil(
              const std::vector<uint8_t>& wire, const ndn::Name& producer,
              std::chrono::steady_clock::time_point deadline);
            /** Return a configured-trust root proof to the calling handler worker. */
            std::optional<ValidatedManifestRoot>
            validateManifestRootUntil(const std::vector<uint8_t>& wire,
              const SegmentManifestScope& scope, std::chrono::steady_clock::time_point deadline);
            void stopProducerPacketValidation() noexcept;
            void setAckThreads(size_t n);
            size_t getAckThreads() const;
            size_t getAckQueueDepth() const;
            const ndn::Name& getIdentity() const noexcept { return identity; }
            void setUseTokens(bool enabled);
            bool getUseTokens() const;
            HybridCryptoCounters& getHybridCryptoCounters();
            void setTimelineTrace(bool enabled);
            void setAdaptiveAckAdmission(bool enabled);
            void setProviderAckMaxPending(size_t maxPending);
            void setProviderAckMaxEventLoopLag(ndn::time::milliseconds maxLag);
            void setProviderAckMaxSelectionLag(ndn::time::milliseconds maxLag);
            void setProviderRequestLifecycleCallback(
                ProviderRequestLifecycleCallback callback);
            std::optional<ProviderRequestLifecycleStatus>
            getProviderRequestStatus(const ndn::Name& requestId) const;
            std::vector<ProviderRequestLifecycleStatus>
            getActiveProviderRequestStatuses() const;
            std::optional<SelectionExecutionStatus>
            getSelectionExecutionStatus(const std::string& selectionDigest) const;
            std::map<std::string, uint64_t> getProviderAdmissionCounters() const;
            static const char* providerRequestLifecycleStateToString(
                ProviderRequestLifecycleState state);

            void publishServiceInfo(const ndn::Name& serviceName,
                                    int serviceLifetimeSeconds,
                                    std::map<std::string, std::string> serviceMetaInfo = {});

            /// Update one key in the internal NDNSD meta dict (thread-safe).
            void updateNdnsdMeta(const std::string& key, const std::string& value);

            /// Replace the entire internal NDNSD meta dict (thread-safe).
            void setNdnsdMeta(const std::map<std::string, std::string>& meta);

            /// Start periodic NDNSD heartbeat for all registered services.
            /// Meta is read from the internal dict (updated via updateNdnsdMeta).
            void startNdnsdPeriodicPublish(int intervalSeconds);

            /// Stop the periodic NDNSD heartbeat. Must be called on the Face
            /// event-loop thread because the scheduler is not thread-safe.
            void stopNdnsdPeriodicPublish();

            /**
             * Opaque move-only RAII handle for a scoped registration.  The
             * handle keeps the registration generation alive; close() (also
             * run on destruction) atomically closes the generation so no new
             * ACK/Selection dispatch and no queued execution can observe it,
             * then schedules Core entry cleanup on the Face event loop.
             * Closing a handle after the Provider has been destroyed is a
             * harmless no-op.  Handles are created only by the addScoped*
             * registration APIs below.
             */
            class ServiceRegistration;

            /**
             * Register a service under exclusive scoped ownership: the
             * returned handle's generation is bound to every authenticated
             * Request this service accepts, so closing the handle stops late
             * ACK completion, Selection dispatch and queued execution from
             * publishing results for that generation.  The name must not be
             * occupied by any other registration (legacy or active scoped);
             * closed generations are drained before the check.  All legacy
             * addService/addCollaborationHandler signatures and behavior are
             * unchanged; legacy adds refuse to overwrite an active scoped
             * registration.  Like the legacy registration APIs, these may be
             * called only on the Face event thread or before the event loop
             * starts.
             */
            ServiceRegistration addScopedService(const ndn::Name& serviceName,
                                                 AckStrategyHandler ackHandler,
                                                 RequestHandler requestHandler,
                                                 ServiceInvocationMode invocationMode);
            /** Register an async TargetedOnly handler with the same scoped
             * generation and close semantics as addScopedService. */
            ServiceRegistration addScopedTargetedService(
                const ndn::Name& serviceName,
                AsyncTargetedRequestHandler requestHandler);

            /**
             * Scoped variant of addCollaborationHandler with the same
             * generation binding and exclusivity rules as addScopedService.
             */
            ServiceRegistration addScopedCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AckStrategyHandler ackHandler,
                CollaborationHandler handler);
            ServiceRegistration addScopedCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AckStrategyHandler ackHandler,
                CollaborationHandler handler,
                CollaborationAdmissionLimits limits);
            ServiceRegistration addScopedAsyncCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AsyncAckStrategyHandler ackHandler,
                CollaborationHandler handler,
                CollaborationAdmissionLimits limits);
            ServiceRegistration addScopedAsyncCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AsyncAckStrategyHandler ackHandler,
                CollaborationHandler handler);
            /** Bind an async targeted handler to the same scoped
             * collaboration service and permission/lifecycle generation. */
            ServiceRegistration addScopedAsyncCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AsyncAckStrategyHandler ackHandler,
                CollaborationHandler handler,
                AsyncTargetedRequestHandler targetedHandler);
            ServiceRegistration addScopedCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AckStrategyHandler ackHandler,
                AsyncAckStrategyHandler asyncAckHandler,
                CollaborationHandler handler);
            ServiceRegistration addScopedCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AckStrategyHandler ackHandler,
                AsyncAckStrategyHandler asyncAckHandler,
                CollaborationHandler handler,
                AsyncTargetedRequestHandler targetedHandler);
            /** Register both ACK modes and the targeted handler with bounded
             * Core input-admission capability attached to this generation. */
            ServiceRegistration addScopedCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AckStrategyHandler ackHandler,
                AsyncAckStrategyHandler asyncAckHandler,
                CollaborationHandler handler,
                AsyncTargetedRequestHandler targetedHandler,
                CollaborationAdmissionLimits limits);
            /**
             * Register a collaboration handler with an explicit authorization
             * mode. `ControllerRole` keeps the historical semantics; `BaseService`
             * authorizes on the plain service grant and requires the local role
             * list to match, so a layout change no longer needs new policy.
             *
             * This overload is the only way to select the mode. Existing overloads
             * keep `ControllerRole` so no caller changes behaviour implicitly.
             */
            ServiceRegistration addScopedCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AckStrategyHandler ackHandler,
                AsyncAckStrategyHandler asyncAckHandler,
                CollaborationHandler handler,
                AsyncTargetedRequestHandler targetedHandler,
                CollaborationAdmissionLimits limits,
                CollaborationAuthorization authorization);
            ServiceRegistration addScopedCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AckStrategyHandler ackHandler,
                AsyncAckStrategyHandler asyncAckHandler,
                CollaborationHandler handler,
                AsyncTargetedRequestHandler targetedHandler,
                CollaborationAuthorization authorization);
            ServiceRegistration addScopedAsyncCollaborationHandler(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AsyncAckStrategyHandler ackHandler,
                CollaborationHandler handler,
                AsyncTargetedRequestHandler targetedHandler,
                CollaborationAuthorization authorization);

            void OnRequest(const ndn::svs::SVSPubSub::SubscriptionData &subscription);

            // After receiving service selection message, this function is called to consumeRequest.
            // Generic dynamic providers can rely on this safe default; legacy generated providers
            // may still override it for service-specific dispatch.
            void addService(const ndn::Name& serviceName,
                            AckStrategyHandler ackHandler,
                            RequestHandler requestHandler);

            /** Register a generic streamed handler. The handler receives the
             * same authenticated Request/Selection context as unary dispatch;
             * the Core owns cursor, AEAD, signed Data publication and the
             * terminal Response. */
            void addStreamingHandler(const ndn::Name& serviceName,
                                     StreamingHandler handler);

            template<typename RequestT, typename EventT, typename ResponseT>
            void addStreamingHandler(
                const ndn::Name& serviceName,
                std::function<void(const RequestT&,
                                   StreamedResponseWriter<EventT, ResponseT>&)> handler)
            {
                addStreamingHandler(
                    serviceName,
                    [handler = std::move(handler)](
                        const ndn::Name&, const ndn::Name&, const ndn::Name&,
                        const ndn::Name&, const RequestMessage& request,
                        StreamedResponseWriter<ndn::Buffer, ndn::Buffer>& writer) {
                        RequestT typedRequest;
                        const auto payload = request.getPayload();
                        if constexpr (std::is_same<RequestT, ndn::Buffer>::value) {
                            typedRequest = payload;
                        }
                        else if (!typedRequest.ParseFromArray(payload.data(), payload.size())) {
                            writer.fail(StreamedInvocationErrorCode::InvalidOptions,
                                        "stream request serialization failed");
                            return;
                        }
                        auto core = writer.core();
                        StreamedResponseWriter<EventT, ResponseT> typedWriter(core);
                        handler(typedRequest, typedWriter);
                    });
            }

            void addService(const ndn::Name& serviceName,
                            AckStrategyHandler ackHandler,
                            RequestHandler requestHandler,
                            ServiceMode mode);

            void addService(const ndn::Name& serviceName,
                            AckStrategyHandler ackHandler,
                            RequestHandler requestHandler,
                            ServiceInvocationMode invocationMode);

            void addService(const ndn::Name& serviceName,
                            LegacyAckStrategyHandler ackHandler,
                            RequestHandler requestHandler);

            void addService(const ndn::Name& serviceName,
                            RequestHandler requestHandler);

            void addService(const ndn::Name& serviceName,
                            AckStrategyHandler ackHandler,
                            SimpleRequestHandler requestHandler);

            void addService(const ndn::Name& serviceName,
                            AckStrategyHandler ackHandler,
                            SimpleRequestHandler requestHandler,
                            ServiceInvocationMode invocationMode);

            void addTargetedService(const ndn::Name& serviceName,
                                    RequestHandler requestHandler);

            void addTargetedService(const ndn::Name& serviceName,
                                    SimpleRequestHandler requestHandler);

            void addService(const ndn::Name& serviceName,
                            LegacyAckStrategyHandler ackHandler,
                            SimpleRequestHandler requestHandler);

            void addService(const ndn::Name& serviceName,
                            SimpleAckStrategyHandler ackHandler,
                            RequestHandler requestHandler);

            void addService(const ndn::Name& serviceName,
                            SimpleAckStrategyHandler ackHandler,
                            SimpleRequestHandler requestHandler);

            void addService(const ndn::Name& serviceName,
                            SimpleAckStrategyHandler ackHandler,
                            SimpleRequestHandler requestHandler,
                            ServiceInvocationMode invocationMode);

            void addCollaborationHandler(const ndn::Name& serviceName,
                                         AckStrategyHandler ackHandler,
                                         CollaborationHandler handler);

            void addCollaborationHandler(const ndn::Name& serviceName,
                                         std::vector<CollaborationRole> allowedRoles,
                                         AckStrategyHandler ackHandler,
                                         CollaborationHandler handler);

            void addCollaborationHandler(const ndn::Name& serviceName,
                                         CollaborationHandler handler);

            void addCollaborationHandler(const ndn::Name& serviceName,
                                         std::vector<CollaborationRole> allowedRoles,
                                         CollaborationHandler handler);

            void setAckStrategyHandler(const ndn::Name& serviceName,
                                       AckStrategyHandler ackHandler);

            void setLocalPublicationHandler(LocalPublicationHandler handler);


            void setSelectionStatusQueryable(const ndn::Name& serviceName,
                                              bool enabled = true);

            /** Attach the latest bounded member snapshot before a
             * CollaborationContext exists. The selection digest is the
             * responsibility binding; it is not readiness authority. */
            void reportSelectionOperationStatus(
                const std::string& selectionDigest,
                ServiceOperationStatus status);
            void setGenericAdmissionLeaseValidator(
                const ndn::Name& serviceName,
                GenericAdmissionLeaseValidator validator,
                bool required = true);
            void setGenericAdmissionLeaseRequired(const ndn::Name& serviceName,
                                                  bool required = true);
            void grantGenericAdmissionLease(GenericAdmissionLease lease);

            template<typename RequestT, typename ResponseT>
            void addHandler(const ndn::Name& serviceName,
                            std::function<void(const ndn::Name& requesterIdentity,
                                               const RequestT& request,
                                               ResponseT& response)> handler)
            {
                addService(serviceName,
                           [handler = std::move(handler)](
                               const ndn::Name& requesterIdentity,
                               const ndn::Name&,
                               const ndn::Name& serviceName,
                               const ndn::Name&,
                               const RequestMessage& requestMessage) {
                               const auto payload = requestMessage.getPayload();

                               RequestT typedRequest;
                               if (!typedRequest.ParseFromArray(payload.data(), payload.size())) {
                                   return makeErrorResponse("Failed to parse request payload for " +
                                                            serviceName.toUri());
                               }

                               ResponseT typedResponse;
                               handler(requesterIdentity, typedRequest, typedResponse);

                               std::string responseBytes;
                               if (!typedResponse.SerializeToString(&responseBytes)) {
                                   return makeErrorResponse("Failed to serialize response payload for " +
                                                            serviceName.toUri());
                               }

                               ndn::Buffer responsePayload(
                                   reinterpret_cast<const uint8_t*>(responseBytes.data()),
                                   responseBytes.size());

                               ResponseMessage responseMessage;
                               responseMessage.setStatus(true);
                               responseMessage.setErrorInfo("No error");
                               responseMessage.setPayload(responsePayload, responsePayload.size());
                               return responseMessage;
                           });
            }

            bool hasService(const ndn::Name& serviceName) const;

            LargeDataFetchResult fetchAndDecryptLargeData(
                const ndn::Name& encryptedDataName,
                const std::string& serviceName);
            LargeDataFetchResult fetchAndDecryptLargeData(
                const ndn::Name& encryptedDataName,
                const std::string& serviceName,
                DataNameReadMode readMode);

            LargeDataFetchResult resolveLargeDataReferencePayload(
                ndn::Buffer payload,
                const std::string& serviceName);

            // Request-scoped large responses cannot use the legacy
            // service-wide HybridMessageCrypto carrier.  Each segment is an
            // independently authenticated AeadEnvelope bound to the same
            // invocation and a unique segment identity.
            LargeDataReferenceResponseResult makeRequestScopedResponseWithLargeDataOptimization(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                ResponseMessage response,
                const RequestKeyBundle& keys,
                RequestSecurityBinding binding,
                size_t thresholdBytes = 0,
                ndn::time::milliseconds freshness = ndn::DEFAULT_FRESHNESS_PERIOD);

            ResponseMessage dispatchRequest(const ndn::Name& requesterIdentity,
                                            const ndn::Name& providerName,
                                            const ndn::Name& serviceName,
                                            const ndn::Name& requestId,
                                            const RequestMessage& requestMessage) const;

            ResponseMessage handleDecryptedRequestByName(const ndn::Name& requestName,
                                                         const RequestMessage& requestMessage) const;

            ResponseMessage handleDecryptedRequestByName(const ndn::Name& requestName,
                                                         const ndn::Block& requestBlock) const;

            void OnRequestDecryptionSuccessCallbackV2(const ndn::Name& requesterIdentity,
                                                       const ndn::Name& serviceName,
                                                       const ndn::Name& requestId,
                                                       const ndn::Buffer& buffer);

            void OnRequestDecryptionErrorCallback(const ndn::Name& requesterIdentity,
                                                  const ndn::Name& serviceName,
                                                  const ndn::Name& requestId,
                                                  const std::string& error);
            
            // ndnsd serviceinfo discovery callback
            void processNDNSDServiceInfoCallback(const ndnsd::discovery::Details& callback);

            void onPermissionResponseData(const ndn::Interest& interest,
                                           const ndn::Data& data);
            void onPermissionResponseTimeout(const ndn::Interest& interest,
                                             int attempt = 1);
            void fetchPolicyManifestFromController(const ndn::Name& controllerPrefix,
                                                   int attempt = 1);
            void onPolicyManifestData(const ndn::Interest& interest,
                                      const ndn::Data& data);
            void onPolicyManifestTimeout(const ndn::Interest& interest,
                                         int attempt = 1);
            void fetchPolicyStatusFromController(const ndn::Name& controllerPrefix,
                                                 const ndn::Name& serviceName,
                                                 int attempt = 1,
                                                 std::optional<ControllerVersion> expectedVersion = std::nullopt);
            void dispatchPolicyStatusFetch(const ndn::Name& controllerPrefix,
                                           const ndn::Name& serviceName, int attempt,
                                           std::optional<ControllerVersion> expectedVersion,
                                           bool replace);
            bool isCurrentPolicyStatusFetch(const ndn::Name& serviceName, uint64_t ticket,
                                            const ndn::Name& queryName) const;
            std::optional<ndn::Name> policyStatusController(
                const ndn::Interest& interest, uint64_t ticket) const;
            void finishPolicyStatusFetch(const ndn::Name& serviceName, uint64_t ticket);
            void onPolicyStatusData(const ndn::Interest& interest, const ndn::Data& data,
                                    int attempt, uint64_t ticket);
            void onPolicyStatusTimeout(const ndn::Interest& interest, int attempt,
                                       uint64_t ticket);
            void scheduleControllerStatusRefresh(
                const ndn::Name& serviceName,
                const PolicyStatusData& status);
            void scheduleControllerStatusExpiry(const PolicyStatusData& status);
            // Bounded DKEY re-arm retries for a LocalMock whose immediate
            // refresh was deferred (no fixture-owned Consumer).  The retry
            // fires only while the Face is pumped and stops as soon as the
            // Consumer is ready or the attempt bound is exhausted.
            void scheduleDeferredDkeyRefreshRetry(const ndn::Name& serviceName);
            bool isAcceptablePolicyEpoch(size_t messageEpoch) const;
            bool isAcceptablePolicyEpoch(const ndn::Name& serviceName,
                                         size_t messageEpoch) const;
            bool isAcceptableControllerVersion(
                const std::optional<ControllerVersion>& messageVersion) const;
            bool isAcceptableControllerVersion(
                const ndn::Name& serviceName,
                const std::optional<ControllerVersion>& messageVersion) const;
            void maybeRefreshControllerVersionHint(
                const ndn::Name& serviceName,
                const std::optional<ControllerVersion>& messageVersion) const;
            /** Enforce an installed Controller-signed revocation state at a
             * protected Provider transition while preserving the pre-status
             * bootstrap path. */
            #if defined(__GNUC__)
            __attribute__((noinline))
            #endif
            bool authorizeControllerTransition(
                const ndn::Name& serviceName,
                ProtectedTransition transition, bool requireNacProducerBinding = false) const;
            void adoptControllerVersion(const ControllerVersion& version);
            /**
             * Evict per-service authorization material after an authenticated
             * ControllerVersion change.  Replay tombstones remain bounded and
             * are not removed merely because a newer policy arrived.
             */
            void invalidateControllerScopedCaches(
                const ndn::Name& serviceName,
                const ControllerVersion& version,
                bool abeGenerationChanged = true,
                const PolicyStatusData* status = nullptr,
                bool grantOnlyDkeyRefresh = false);
            /**
             * Run the DKEY-only refresh leg of a Controller-status install
             * (grant-only target-policy replacement, FR-017/SC-022).  Called
             * from invalidateControllerScopedCaches on a version-advance
             * install and directly from installControllerStatus when an
             * equal-version install consumes a pending grant-only refresh
             * that arrived after the version-advance install already ran
             * (reverse order: the status channel installed the version before
             * the PermissionResponse recorded the grant).  A LocalMock
             * without its fixture-owned Consumer defers to the explicit
             * bootstrap path via scheduleDeferredDkeyRefreshRetry.
             */
            void refreshNacDkeyForControllerStatus(
                const ndn::Name& serviceName,
                const ControllerVersion& version,
                bool abeGenerationChanged,
                bool grantOnlyDkeyRefresh);


            bool replyFromIMS(const ndn::Interest &interest);
            bool replyFromRetainedPackets(const ndn::Interest& interest);
            std::pair<std::shared_ptr<RetainedPackets>, std::uint64_t>
            findRetainedExactPacket(const ndn::Name& name);
            void rememberPendingImsInterest(const ndn::Interest& interest);
            void insertDataIntoIMS(const ndn::Data& data);
            void insertDataIntoIMS(const ndn::Data& data,
                                   const ndn::time::milliseconds& freshness);
            enum class TensorBatch { MANIFEST, MEMBERS, DEFERRED_MEMBERS };
            /** Take the cache lock through retirement of all matching waiters. */
            void dispatchPendingTensor(
                std::unique_lock<std::mutex> cacheLock,
                const std::vector<std::shared_ptr<const ndn::Data>>& packets,
                TensorBatch kind, bool prefetchWhole);
            void collectPendingImsInterestsLocked(
                const ndn::Data& insertedData,
                bool ownedStreamEvent,
                bool matchFullName,
                std::vector<std::shared_ptr<const ndn::Data>>& toSend,
                const std::shared_ptr<const ndn::Data>& original = nullptr);
            void satisfyPendingImsInterestsLocked(const ndn::Data& insertedData,
                                                     bool ownedStreamEvent = false,
                                                     bool matchFullName = false);
            void satisfyPendingImsInterestsLocked();
            void pruneExpiredPendingImsInterestsLocked();

            void onPrefixRegisterFailure(const ndn::Name& prefix, const std::string& reason);

            void onInterest(const ndn::InterestFilter &, const ndn::Interest &interest);
            class PeerProbeInterestSigner;
            void signPeerProbeInterest(ndn::Interest& interest);
            bool handlePeerNetworkProbeInterest(const ndn::Interest& interest);
            bool allowPeerNetworkProbe(const ndn::Name& requesterIdentity);
            struct PeerProbeReadinessState
            {
                explicit PeerProbeReadinessState(
                    std::function<void(bool, std::string)> callback)
                  : callback(std::move(callback))
                {
                }

                void complete(bool ready, std::string confirmedBootEpoch = {})
                {
                    bool expected = false;
                    if (!completed.compare_exchange_strong(expected, true))
                        return;
                    auto callbackCopy = std::move(callback);
                    if (callbackCopy)
                        callbackCopy(ready, ready ? std::move(confirmedBootEpoch) : std::string{});
                }

                std::atomic<bool> completed{false};
                std::atomic<bool> validationFailureLogged{false};
                std::function<void(bool, std::string)> callback;
            };
            void waitForPeerProbeScopeAuthorization(
                const ndn::Name& targetProvider,
                const std::string& requestScopeDigest,
                bool requireRtt,
                bool requireGoodput,
                std::chrono::steady_clock::time_point deadline,
                std::shared_ptr<std::atomic<bool>> cancelled,
                std::function<void(bool, std::string)> callback);
            void pollPeerProbeScopeAuthorization(
                const ndn::Name& targetProvider,
                const std::string& requestScopeDigest,
                bool requireRtt,
                bool requireGoodput,
                std::chrono::steady_clock::time_point deadline,
                std::shared_ptr<std::atomic<bool>> cancelled,
                std::shared_ptr<PeerProbeReadinessState> state);
            void probePeerRtt(
                const ndn::Name& targetProvider,
                const std::string& requestScopeDigest,
                std::chrono::steady_clock::time_point deadline,
                std::shared_ptr<std::atomic<bool>> cancelled,
                std::function<void(std::optional<NetworkTelemetrySnapshot>)> callback);
            void probePeerGoodput(
                const ndn::Name& sourceProvider,
                const std::string& requestScopeDigest,
                std::chrono::steady_clock::time_point deadline,
                std::shared_ptr<std::atomic<bool>> cancelled,
                std::function<void(std::optional<NetworkTelemetrySnapshot>)> callback);
            bool handleExecutionActivateInterest(const ndn::Interest& interest);
            void publishProviderReady(const ndn::Name& requesterIdentity,
                                      const ProviderReadyMessage& ready,
                                      const std::string& statusHandle,
                                      int attempt = 0);

            /** Stable process-incarnation fence exposed to opaque application
             * participants. It is an identity binding, not a secret. */
            std::string getProviderBootEpoch() const
            {
                return std::to_string(m_processStartedAtUs);
            }

            std::optional<NetworkTelemetrySnapshot>
            getVerifiedFetch(const ndn::Name& requester, const ndn::Name& source) const
            {
                return m_networkTelemetry.getVerifiedFetch(identity, requester, source);
            }

            /** Read historical dedicated-probe facts without probing peers or
             * changing their timestamps. Consumers check current peer boots. */
            std::vector<std::pair<NetworkTelemetrySnapshot, uint64_t>>
            getCachedPeerProbeSamples(const std::vector<ndn::Name>& allowedPeers,
                                      NetworkProbeTrain train = NetworkProbeTrain::WARMED) const
            {
                return m_networkTelemetry.getCachedActiveProbeSamples(identity, allowedPeers, train);
            }

            /** Probe only caller-authorized request candidates. Provider names
             * must come from an authenticated request; results are scoped by
             * its opaque digest and bounded by deadline. */
            bool authorizeCandidatePeerObservationScope(
                const std::string& requestScopeDigest,
                const std::vector<ndn::Name>& candidateProviders,
                const std::vector<NetworkTelemetryDataEdge>& authorizedRttPairs,
                const std::vector<NetworkTelemetryDataEdge>& authorizedGoodputEdges,
                std::chrono::steady_clock::time_point expiresAt,
                NetworkProbeTrain train = NetworkProbeTrain::WARMED);
            void collectCandidatePeerObservations(
                const std::vector<ndn::Name>& authorizedCandidateProviders,
                const std::vector<NetworkTelemetryDataEdge>& authorizedRttPairs,
                const std::vector<NetworkTelemetryDataEdge>& authorizedGoodputEdges,
                const std::string& requestScopeDigest,
                std::chrono::steady_clock::time_point deadline,
                std::shared_ptr<std::atomic<bool>> cancelled,
                PeerProbeCollectionCallback callback,
                /** Skip the readiness polling handshake only when the caller
                 * has already targeted every peer to authorize this scope.
                 * Each peer still validates every signed probe Interest. */
                bool skipRemoteAuthorizationReadiness = false);

            /** Eligibility hints from the requester's current authenticated
             * targeted authorization ACKs. These do not replace scope checks
             * or the requester's final boot/age validation of measured facts. */
            void collectCandidatePeerObservations(
                const std::vector<ndn::Name>& authorizedCandidateProviders,
                const std::vector<NetworkTelemetryDataEdge>& authorizedRttPairs,
                const std::vector<NetworkTelemetryDataEdge>& authorizedGoodputEdges,
                const std::string& requestScopeDigest,
                std::chrono::steady_clock::time_point deadline,
                std::shared_ptr<std::atomic<bool>> cancelled,
                PeerProbeCollectionCallback callback,
                bool skipRemoteAuthorizationReadiness,
                const std::map<ndn::Name, std::string>& peerBootEpochHints);

            void serveDataWithIMS(ndn::nacabe::SPtrVector<ndn::Data>& contentData, ndn::nacabe::SPtrVector<ndn::Data>& ckData);

            void PublishRequestAckMessageV2(const ndn::Name& requesterIdentity,
                                            const ndn::Name& serviceName,
                                            const ndn::Name& requestId,
                                            bool status,
                                            const std::string& msg,
                                            const ndn::Buffer& payload = ndn::Buffer(),
                                            const std::string& userToken = "",
                                            const std::string& providerToken = "",
                                            const RequestMessage* sourceRequest = nullptr,
                                            const AckDecision* ackDecision = nullptr,
                                            bool deferExternalCallbacks = false);
    
            void onServiceSelectionMessage(const ndn::svs::SVSPubSub::SubscriptionData &subscription);
            void handleServiceSelectionMessage(const ndn::svs::SVSPubSub::SubscriptionData& subscription,
                                               bool checkFreshness);
            void prefetchSelectionMessageV2(const ndn::Name& requesterIdentity,
                                            const ndn::Name& serviceName,
                                            const ndn::Name& requestId);

            void PublishMessage(const ndn::Name& messageName,
                                const ndn::Name& messageNameWithoutPrefix,
                                AbstractMessage& message,
                                bool deferLocalPublication = false,
                                std::optional<ResponseNameV2> responseContext = std::nullopt);
            void publishHybridMessage(const ndn::Name& messageName,
                                      const ndn::Name& messageNameWithoutPrefix,
                                      AbstractMessage& message,
                                      std::optional<ResponseNameV2> responseContext = std::nullopt);
        protected:
            struct TokenPublication;

        public:
            void publishHybridMessageCandidates(
                const ndn::Name& messageName,
                std::vector<ndn::Buffer> plaintextCandidates,
                bool deferLocalPublication = false,
                std::optional<ResponseNameV2> responseContext = std::nullopt,
                std::shared_ptr<TokenPublication> publication = {});
            void publishHybridEncodedMessage(const ndn::Name& messageName,
                                             ndn::Buffer plaintext);
            void publishHybridEncodedMessageCandidates(
                const ndn::Name& messageName,
                std::vector<ndn::Buffer> plaintextCandidates,
                std::optional<ResponseNameV2> responseContext = std::nullopt,
                std::shared_ptr<TokenPublication> publication = {});
            bool isHybridAckPacketWithinLimit(
                const ndn::Name& messageName,
                const HybridMessageEnvelope& envelope,
                std::size_t ciphertextBytes);
            std::optional<std::size_t> firstHybridAckCandidateWithinLimit(
                const ndn::Name& messageName,
                const HybridMessageEnvelope& envelope,
                const std::vector<ndn::Buffer>& plaintextCandidates);
            bool decryptHybridMessage(const ndn::Name& messageName,
                                      const ndn::Block& envelopeBlock,
                                      const ndn::Name& expectedActor,
                                      const ndn::Name& expectedService,
                                      const ndn::Name& expectedRequestId,
                                      std::function<void(const ndn::Buffer&)> onSuccess,
                                      std::function<void(const std::string&)> onError);

            void OnServiceSelectionMessageDecryptionSuccessCallbackV2(const ndn::Name& requesterName,
                                                                          const ndn::Name& providerName,
                                                                          const ndn::Name& serviceName,
                                                                          const ndn::Name& msgId,
                                                                          const ndn::Buffer& buffer);

            void OnServiceSelectionMessageDecryptionErrorCallback(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& msgId,
                const std::string& reason);
            
            // Register NDNSF Messages in the ndn-svs
            void registerNDNSFMessages();
            // Scoped services may be added after init(). Keep their V2
            // request subscription aligned with the service table so a
            // dynamically served collaboration can receive Requests.
            void registerRequestSubscription(const ndn::Name& serviceName);

            // Register service info using ndnsd(). Generic dynamic providers may use the no-op
            // default; legacy generated providers may still override it.
            virtual void registerServiceInfo();

            bool isFresh(const ndn::svs::SVSPubSub::SubscriptionData &subscription);

        protected:
            void
            onMissingData(const std::vector<ndn::svs::MissingDataInfo> &);

        private:
            void
            serveWrappedOriginals(const std::vector<std::shared_ptr<const ndn::Data>>& packets);

            friend struct PythonStreamFaultTestAccess;

            // All three helpers require m_controllerVersionMutex. Never retain
            // a status pointer after releasing it.
            const RevocationState* findRevocationStateLocked(const std::string& serviceUri) const;
            bool acceptsControllerVersionLocked(
                const RevocationState* state,
                const std::optional<ControllerVersion>& messageVersion) const;
            bool authorizeControllerTransitionLocked(
                const RevocationState* state, const ndn::Name& serviceName,
                const ndn::Name& attribute, ProtectedTransition transition,
                bool requireNacProducerBinding) const;

            using StreamPublicationInterceptorForTest =
                std::function<bool(const ndn::Data& data)>;
            using StreamRetentionInterceptorForTest =
                std::function<bool(const ndn::Data& data)>;
            using CollaborationPublicationInterceptorForTest =
                std::function<bool(const ndn::Name& dataName)>;
            using StreamRetentionExpiryObserverForTest =
                std::function<void(const ndn::Name& eventName)>;

            /** Suppress SVS publication after the exact signed Data is retained. */
            void setStreamPublicationInterceptorForTest(
                StreamPublicationInterceptorForTest interceptor);
            /** Suppress event retention before publication. */
            void setStreamRetentionInterceptorForTest(
                StreamRetentionInterceptorForTest interceptor);
            /** Re-publish exact signed stream Data through the production SVS endpoint. */
            void publishStreamPacketForTest(const ndn::Data& data);

            /** Suppress SVS publication after the real collaboration Data is built. */
            void setCollaborationPublicationInterceptorForTest(
                CollaborationPublicationInterceptorForTest interceptor);
            /** Observe a retained event after eviction. */
            void setStreamRetentionExpiryObserverForTest(
                StreamRetentionExpiryObserverForTest observer);
            size_t streamPublisherHighWaterMarkForTest(
                const ndn::Name& requesterName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId);

        protected:
            friend struct ServiceProviderTestAccess;

            static ndn::Name extractLargeDataProducerPrefix(
                const ndn::Name& dataName);

            // ---- spec182 scoped registration ----
            // Each addScoped* registration allocates a non-zero generation and
            // a RegistrationState shared by the Core entry, pending-request
            // binds and collaboration-selection binds.  The public
            // ServiceRegistration handle is the only RAII that keeps a state
            // alive; close() flips the atomic closed flag and schedules
            // Core-entry cleanup on the Face event thread, and a closed state
            // is detached (never removed) only when it still owns its map
            // entry -- so an old handle can never delete a newer generation.
            struct RegistrationState
            {
                RegistrationState(ndn::Name name, uint64_t gen)
                    : serviceName(std::move(name)), generation(gen) {}

                ndn::Name serviceName;
                uint64_t generation = 0;
                bool scoped = true;
                std::atomic<bool> closed{false};
                std::mutex targetedHandlerMutex;
                std::condition_variable targetedHandlersDrained;
                std::size_t activeTargetedHandlers = 0;
                std::size_t activeCollaborationHandlers = 0;
                std::vector<std::weak_ptr<CollaborationInvocation>> deferredCollaborations;
                std::mutex ackCancellationMutex;
                std::vector<std::weak_ptr<std::atomic<bool>>> ackCancellations;

                bool tryBeginTargetedHandler()
                {
                    std::lock_guard<std::mutex> lock(targetedHandlerMutex);
                    if (closed.load(std::memory_order_relaxed))
                        return false;
                    ++activeTargetedHandlers;
                    return true;
                }

                void finishTargetedHandler() noexcept
                {
                    std::lock_guard<std::mutex> lock(targetedHandlerMutex);
                    if (activeTargetedHandlers > 0 && --activeTargetedHandlers == 0)
                        targetedHandlersDrained.notify_all();
                }

                bool tryBeginCollaborationHandler()
                {
                    std::lock_guard<std::mutex> lock(targetedHandlerMutex);
                    if (closed.load(std::memory_order_relaxed)) {
                        return false;
                    }
                    ++activeCollaborationHandlers;
                    return true;
                }

                void finishCollaborationHandler() noexcept
                {
                    std::lock_guard<std::mutex> lock(targetedHandlerMutex);
                    if (activeCollaborationHandlers > 0 &&
                        --activeCollaborationHandlers == 0) {
                        targetedHandlersDrained.notify_all();
                    }
                }

                void markClosed() noexcept;
                bool trackDeferredCollaboration(
                    const std::shared_ptr<CollaborationInvocation>& invocation);

                void trackAckCancellation(
                    const std::shared_ptr<std::atomic<bool>>& cancellation)
                {
                    std::lock_guard<std::mutex> lock(ackCancellationMutex);
                    if (closed.load(std::memory_order_relaxed)) {
                        cancellation->store(true, std::memory_order_relaxed);
                        return;
                    }
                    ackCancellations.erase(
                        std::remove_if(ackCancellations.begin(), ackCancellations.end(),
                          [] (const auto& entry) { return entry.expired(); }),
                        ackCancellations.end());
                    ackCancellations.push_back(cancellation);
                }

                void cancelPendingAcks() noexcept
                {
                    std::lock_guard<std::mutex> lock(ackCancellationMutex);
                    for (const auto& entry : ackCancellations) {
                        if (const auto cancellation = entry.lock())
                            cancellation->store(true, std::memory_order_relaxed);
                    }
                    ackCancellations.clear();
                }
            };

            struct RegistrationControl
            {
                // Serializes ownership hand-off between the Face event thread
                // (registration and cleanup) and the Provider destructor.
                std::mutex mutex;
                std::condition_variable drained;
                ServiceProvider* owner = nullptr;
                std::size_t activeOwnerCalls = 0;
                std::optional<ndn::Name> reservedUnaryService;
                BoundedWorkerPool reservedUnaryPool{"ServiceProvider reserved unary handler", 32};
                bool collaborationCompletionsOnHandler = false;
                CollaborationReadFaces readFaces;
                // Admission and retirement use Face. The mutex also covers owner destruction.
                std::mutex preparationReadMutex;
                std::deque<std::function<void()>> preparationReads;
                std::size_t activePreparationReads = 0;

                ServiceProvider* acquireOwner() noexcept
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (owner == nullptr)
                        return nullptr;
                    ++activeOwnerCalls;
                    return owner;
                }

                void releaseOwner() noexcept
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (activeOwnerCalls > 0 && --activeOwnerCalls == 0)
                        drained.notify_all();
                }
            };

        public:
            // Public so the opaque handle can be held by value and its
            // methods called; construction stays private to ServiceProvider.
            class ServiceRegistration
            {
            public:
                ServiceRegistration() noexcept = default;
                ServiceRegistration(ServiceRegistration&& other) noexcept;
                ServiceRegistration& operator=(ServiceRegistration&& other) noexcept;
                ServiceRegistration(const ServiceRegistration&) = delete;
                ServiceRegistration& operator=(const ServiceRegistration&) = delete;
                ~ServiceRegistration();

                void close() noexcept;
                /** Capture before close; wait off the Face thread until callbacks drain. */
                using TargetedHandlerDrainWaiter =
                    std::function<bool(std::chrono::milliseconds)>;
                TargetedHandlerDrainWaiter makeTargetedHandlerDrainWaiter() const;
                /** Capture before close; covers scoped preparation, queue and handler work.
                 * Wait off the Face thread while its owner keeps processing events.
                 * Detached Context operations and unrelated callbacks are not covered.
                 */
                using CollaborationHandlerDrainWaiter =
                    std::function<bool(std::chrono::milliseconds)>;
                CollaborationHandlerDrainWaiter makeCollaborationHandlerDrainWaiter() const;
                bool closed() const noexcept;
                bool valid() const noexcept;
                uint64_t generation() const noexcept;
                ndn::Name serviceName() const;

            private:
                friend class ServiceProvider;
                ServiceRegistration(std::shared_ptr<RegistrationState> state,
                                    std::weak_ptr<RegistrationControl> control);

                std::shared_ptr<RegistrationState> m_state;
                std::weak_ptr<RegistrationControl> m_control;
            };

        protected:
            struct RegisteredService
            {
                AckStrategyHandler ackHandler;
                AckStrategyHandler targetedAckHandler;
                RequestHandler requestHandler;
                RequestHandler targetedRequestHandler;
                AsyncTargetedRequestHandler asyncTargetedRequestHandler;
                StreamingHandler streamingHandler;
                ServiceMode mode = ServiceMode::Normal;
                bool selectionStatusQueryable = false;
                bool genericAdmissionLeaseRequired = false;
                GenericAdmissionLeaseValidator genericAdmissionLeaseValidator;
                // Both permanent and scoped registrations own one generation.
                std::shared_ptr<RegistrationState> registrationState;
            };

            struct RegisteredCollaborationService
            {
                AckStrategyHandler ackHandler;
                AsyncAckStrategyHandler asyncAckHandler;
                CollaborationHandler handler;
                std::vector<CollaborationRole> allowedRoles;
                // Chosen at registration; the dispatch check reads it instead of
                // inferring the mode from `allowedRoles` being non-empty.
                CollaborationAuthorization authorization =
                    CollaborationAuthorization::ControllerRole;
                // Same ownership rules as RegisteredService::registrationState.
                std::shared_ptr<RegistrationState> registrationState;
                std::optional<CollaborationAdmissionLimits> admissionLimits;
            };

            // Face-serialized helpers for scoped registration.  These run on
            // the Face event thread (registration calls or posted cleanup
            // closures), never concurrently with each other; the destructor
            // additionally serializes against them with
            // m_registrationControl->mutex.
            ServiceRegistration registerScopedCollaboration(
                const ndn::Name& serviceName,
                std::vector<CollaborationRole> allowedRoles,
                AckStrategyHandler ackHandler,
                AsyncAckStrategyHandler asyncAckHandler,
                CollaborationHandler handler,
                AsyncTargetedRequestHandler targetedHandler,
                std::optional<CollaborationAdmissionLimits> limits,
                CollaborationAuthorization authorization);
            uint64_t allocateRegistrationGeneration();
            // Legacy-registration guard: refuses (returns false) when the
            // service name in m_services is owned by a live scoped
            // registration, and clears a closed parked state (legacy
            // takeover) when the name is free.  Callers must hold
            // m_registrationControl->mutex.
            bool allowLegacyServiceTakeover(const ndn::Name& serviceName);
            // True when the m_services record already carries registration
            // content (scoped state, legacy handlers, stream sentinels, the
            // collaboration shell flag, or admission-lease settings).
            static bool serviceEntryBusy(const RegisteredService& entry);
            static bool hasTargetedRequestHandler(const RegisteredService& entry);
            // Removes every map entry that parks a closed registration state
            // and appends the retired handler owners to the out-vectors, so
            // callers destroy them only after the control lock is released.
            // Callers must hold m_registrationControl->mutex.
            void drainClosedRegistrations(
                std::vector<RegisteredService>& retiredServices,
                std::vector<RegisteredCollaborationService>& retiredCollaborations);
            // Removes map entries still owned by the given closed state and
            // moves their handler owners into the out-parameters, so callers
            // destroy them only after releasing any held lock.
            void detachClosedRegistration(
                const std::shared_ptr<RegistrationState>& state,
                RegisteredService& retiredService,
                RegisteredCollaborationService& retiredCollaboration);
            void closeAllRegistrationStates();

            struct PendingEncryptedCollaborationData
            {
                ndn::Name dataName;
                ndn::Name requestId;
                ndn::Name producer;
                CollaborationDataMessage message;
            };

            struct CollaborationSubscription
            {
                ndn::Name requestId;
                ndn::Name requesterName;
                KeyScope keyScope;
                Topic topicPrefix;
                RequestMessage requestMessage;
                CollaborationAssignment assignment;
                std::function<void(const CollaborationData&)> onData;
                std::function<void(CollaborationContext&,
                                   const CollaborationData&)> onContextData;
                bool receiveFilterOnly = false;
            };

            struct CollaborationInputRequestState
            {
                std::shared_ptr<std::atomic<bool>> failed = std::make_shared<std::atomic<bool>>(false);
                bool bounded = false;
                ndn::Name requester;
                ndn::Name service;
                RequestMessage request;
                std::string selectionDigest;
                CollaborationAdmissionLimits limits;
                std::function<bool()> current;
            };
            struct CollaborationInputNotification
            {
                CollaborationData data;
                std::shared_ptr<void> retention;
            };

            struct TargetedProviderTokenState
            {
                ndn::Name requesterIdentity;
                ndn::Name serviceName;
                uint64_t expiresAtMs = 0;
                ControllerVersion controllerVersion{};
                std::weak_ptr<RegistrationState> registrationState{};
            };

            struct TokenPublication
            {
                std::shared_ptr<RegistrationState> registration;
                ControllerVersion version{};
                uint64_t deadline = 0;
                std::chrono::steady_clock::time_point workLimit =
                    std::chrono::steady_clock::time_point::max();
                std::shared_ptr<RequestMessage> ackOwner;
                std::map<ndn::Name, std::string> ack;
                std::map<std::string, TargetedProviderTokenState> batch;
                struct Reservation
                {
                    ndn::Name requester;
                    ndn::Name service;
                    size_t count;
                };
                std::shared_ptr<const Reservation> reserved;
                std::function<void()> rollback;

                ~TokenPublication()
                {
                    if (rollback)
                        rollback();
                }
            };

            enum class HandlerOutcome { NotEntered, Threw, Returned };

            static ResponseMessage makeErrorResponse(const std::string& errorInfo);

            static AckDecision makeDefaultAckDecision();

            void schedulePendingRequestCleanup(const ndn::Name& pendingKey,
                                               ndn::time::milliseconds ttl = ndn::time::seconds(30),
                                               bool authoritative = false,
                                               ndn::time::milliseconds workTtl = {},
                                               std::chrono::steady_clock::time_point acceptedAt =
                                                   std::chrono::steady_clock::now());

            bool activateCollaborationDeadline(const ndn::Name& key);
            void checkPendingCleanup(const ndn::Name& key,
                                     std::chrono::steady_clock::time_point admission);

            struct CollaborationWorkFence
            {
                std::chrono::steady_clock::time_point deadline;
                std::function<bool()> current;
            };
            CollaborationWorkFence makeCollaborationWorkFence(
                const ndn::Name& requesterName, const ndn::Name& requestId,
                const ndn::Name& serviceName,
                std::optional<ControllerVersion> version,
                std::shared_ptr<RegistrationState> registrationState = nullptr);
            using PreparationReadCompletion = std::function<void(LargeDataFetchResult)>;
            bool startCollaborationPreparationRead(
                ndn::Name dataName, std::string serviceName, CollaborationWorkFence fence,
                DataNameReadMode readMode, PreparationReadCompletion complete,
                std::function<void()> started = {},
                std::optional<InvocationProtection> assignment = {});
            BoundedWorkerPool& collaborationCompletionPool() noexcept;
            void startQueuedCollaborationPreparationReads();
            std::function<bool()> retainPreparationReadAuthority(std::function<bool()> current);
            LargeDataFetchResult fetchAndDecryptLargeDataUntil(
                const ndn::Name& encryptedDataName, const std::string& serviceName,
                std::chrono::steady_clock::time_point deadline,
                std::function<bool()> current = {});
            LargeDataFetchResult fetchAndDecryptLargeDataUntil(
                const ndn::Name& encryptedDataName, const std::string& serviceName,
                std::chrono::steady_clock::time_point deadline,
                std::function<bool()> current, DataNameReadMode readMode);
            LargeDataFetchResult fetchAndDecryptLargeDataUntil(
                const ndn::Name& encryptedDataName, const std::string& serviceName,
                std::chrono::steady_clock::time_point deadline,
                std::function<bool()> current, DataNameReadMode readMode,
                const ndn::Name& expectedProducer,
                const ScopedProtectedObjectKeys* objectKeys = nullptr,
                ndn::ConstBufferPtr authenticatedEnvelope = {},
                const ProtectedBlobManifest* authenticatedManifest = nullptr,
                std::shared_ptr<const HybridMessageKeyOriginals> authenticatedKeys = {},
                const ProtectedRequestInputReference* requestInput = nullptr);
            // An empty result transfers completion to onPreparationReady.
            std::optional<LargeDataFetchResult> readLargeDataUntil(
                const ndn::Name& encryptedDataName, const std::string& serviceName,
                std::chrono::steady_clock::time_point deadline,
                std::function<bool()> current, DataNameReadMode readMode,
                const ndn::Name& expectedProducer,
                const ScopedProtectedObjectKeys* objectKeys,
                ndn::ConstBufferPtr authenticatedEnvelope,
                const ProtectedBlobManifest* authenticatedManifest,
                std::shared_ptr<const HybridMessageKeyOriginals> authenticatedKeys,
                const ProtectedRequestInputReference* requestInput,
                ndn::ConstBufferPtr verifiedPreparationBody,
                PreparationReadCompletion onPreparationReady,
                std::optional<InvocationProtection> assignment = {});
            void startLargeDataMessageKeyRead(
                const ndn::Name& producer, const std::string& serviceName,
                std::shared_ptr<const HybridMessageEnvelope> envelope, bool explicitProducerBound,
                std::shared_ptr<const HybridMessageKeyOriginals> authenticatedKeys,
                std::function<bool()> current,
                std::function<void(const ndn::Buffer&)> onKey,
                std::function<void(std::string)> onError,
                std::function<void()> onUnwrap = {},
                std::optional<InvocationProtection> assignment = {});
            struct ImmutablePublicationOperation
            {
                std::shared_ptr<std::mutex> authorityMutex;
                std::shared_ptr<const ImmutableProtectedDataResult> committed;
                bool inBandXor = false;
                bool abandoned = false; // protected by authorityMutex
            };
            ImmutableProtectedDataResult publishImmutableProtectedDataOnFace(
                const ndn::Name& service, const ndn::Name& semanticPrefix,
                const ndn::Buffer& payload, const std::function<bool()>& current,
                const std::shared_ptr<ImmutablePublicationOperation>& operation);

            void cleanupPendingRequestState(const ndn::Name& pendingKey,
                                            bool preserveReplayTombstone = false);
            // spec182: execution-side generation fence.  Under
            // m_pendingRequestMutex, binds pendingKey to the registration
            // state of the entry the dispatcher chose unless the request was
            // already bound to a different (earlier) generation.  Returns an
            // empty string when execution may proceed, else the refusal
            // reason.  Callers pass a null state only for legacy entries,
            // which always pass.
            std::string fencePendingRegistrationExecution(
                const ndn::Name& pendingKey,
                const std::shared_ptr<RegistrationState>& entryState);
            // spec182: inline (pool-0) execution fence.  Resolves the current
            // m_services entry for serviceName and refuses (publishing the
            // failure on the caller's behalf) when a scoped registration
            // retired or the pending binding names an earlier generation.
            // On success, *registrationState carries the state to forward to
            // finishRequestExecutionOnEventLoop (null for legacy entries).
            // Face-thread only.  Returns true when inline execution may
            // proceed.
            bool gateInlineRequestExecution(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                const RequestMessage& requestMessage,
                std::string selectionDigest,
                std::shared_ptr<RegistrationState>& registrationState);

            bool expirePendingRequestState(const ndn::Name& pendingKey);

            struct DataV1SubscriptionState;
            void releaseDataV1Subscriptions(const ndn::Name& requestId);

            bool shouldSuppressAdaptiveAck(const ndn::Name& requesterIdentity,
                                           const ndn::Name& serviceName,
                                           const ndn::Name& requestId);
            void updateProviderRequestLifecycleState(
                const ndn::Name& requestId,
                const ndn::Name& serviceName,
                ProviderRequestLifecycleState state,
                const std::string& suppressionReason = "",
                const std::string& finalStatus = "",
                bool deferExternalCallback = false);

            ProviderRequestLifecycleStatus& recordProviderRequestLifecycleState(
                const ndn::Name& requestId,
                const ndn::Name& serviceName,
                ProviderRequestLifecycleState state,
                const std::string& suppressionReason,
                const std::string& finalStatus);

            std::function<void()> finishCollaborationHandlerOnEventLoop(
                const ndn::Name& requestId,
                const ndn::Name& serviceName,
                const std::shared_ptr<RegistrationState>& registration);

            /** Attach streamed provider state to an existing pending request. */
            std::shared_ptr<StreamInvocationLifecycle>
            attachStreamLifecycle(const ndn::Name& pendingKey);

            std::shared_ptr<StreamInvocationLifecycle>
            getStreamLifecycle(const ndn::Name& pendingKey) const;
            /** Resolve C05 only through an existing immutable stream owner. */
            std::optional<ParsedInvocationEventName>
            parseOwnedStreamEventName(const ndn::Name& name) const;
            void updateSelectionExecutionStatus(
                const std::string& selectionDigest,
                SelectionExecutionState state,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                const std::string& message = "",
                const ndn::Name& responseName = ndn::Name());
            bool replySelectionExecutionStatus(const ndn::Interest& interest);
            static std::string encodeSelectionExecutionStatus(
                const SelectionExecutionStatus& status);
            static SelectionExecutionStatus makeUnknownSelectionExecutionStatus(
                const ndn::Name& providerName,
                const std::string& selectionDigest);
            // registrationState (spec182): non-null when the ack decision was
            // taken against a scoped registration; the worker fences against
            // it and forwards it to finishAckDecisionOnEventLoop.
            bool dispatchAckDecisionAsync(
                const ndn::Name& requesterIdentity,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                RequestMessage requestMessage,
                AckStrategyHandler ackHandler,
                std::shared_ptr<RegistrationState> registrationState = nullptr);
            bool dispatchAsyncAckDecision(
                const ndn::Name& requesterIdentity,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                RequestMessage requestMessage,
                AsyncAckStrategyHandler ackHandler,
                std::shared_ptr<RegistrationState> registrationState = nullptr);
            // registrationState (spec182): the scoped registration the
            // pending acceptance was bound to; when it closed or was
            // superseded before the decision finished, the positive decision
            // degrades to the negative path (no pending store, no positive
            // ACK).  Null for legacy acceptances.
            void finishAckDecisionOnEventLoop(
                const ndn::Name& requesterIdentity,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                RequestMessage requestMessage,
                AckDecision decision,
                std::shared_ptr<RegistrationState> registrationState = nullptr);
            GenericLeaseValidationResult validateGenericAdmissionLeaseForSelection(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                const RequestMessage& requestMessage,
                const ServiceSelectionMessage& selectionMessage,
                const ndn::Buffer& assignmentPayload);
            bool consumeProducerCryptoUntil(
                std::chrono::steady_clock::time_point deadline, std::size_t maxOutputBytes,
                const std::function<bool()>& current,
                std::function<bool(ServiceProvider&, ndn::Buffer&)> operation,
                const std::function<void(const ndn::Buffer&)>& consume);
            void finishDecodedRequestOnEventLoop(
                const ndn::Name& requesterIdentity,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                RequestMessage requestMessage);
            bool finishTargetedRequestOnEventLoop(
                const ndn::Name& requesterIdentity,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                RequestMessage requestMessage,
                std::string selectionDigest = {},
                bool consumeProviderToken = true,
                std::shared_ptr<RegistrationState> acceptedRegistration = nullptr);
            bool consumeTargetedProviderToken(const ndn::Name& requesterIdentity,
                                              const ndn::Name& serviceName,
                                              const RequestMessage& requestMessage,
                                              std::string& error,
                                              std::shared_ptr<RegistrationState> acceptedRegistration = nullptr) const;
            void attachTargetedTokenBatch(const ndn::Name& requester, const ndn::Name& service,
                                          size_t hint, ResponseMessage& response,
                                          TokenPublication& publication);
            // registrationStateOut (spec182): when non-null and the dispatch
            // resolved a scoped registration entry, receives the entry's
            // registration state (legacy entries leave it null).  Inline
            // fallback callers use it to fence a pool-0 dispatch.
            bool dispatchRequestExecutionAsync(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                RequestMessage requestMessage,
                std::string selectionDigest = "",
                std::shared_ptr<RegistrationState>* registrationStateOut = nullptr);
            bool initializeStreamPublisher(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                const RequestMessage& requestMessage,
                const ServiceSelectionMessage& selectionMessage,
                const std::string& selectionDigest);
            static void publishStreamEventOnFaceEventLoop(
                const std::weak_ptr<RegistrationControl>& registrationControl,
                PublishedStreamEvent event,
                uint64_t retentionMs,
                const ndn::Name& pendingKey,
                const std::shared_ptr<StreamInvocationLifecycle>& lifecycle,
                uint64_t deadlineEpochMs);
            void onStreamEvent(const ndn::svs::SVSPubSub::SubscriptionData& subscription);
            bool dispatchCollaborationExecutionAsync(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                RequestMessage requestMessage,
                CollaborationAssignment assignment,
                std::string selectionDigest = "");
            // registrationState (spec182): the scoped collaboration
            // registration the request was accepted against; bound under
            // m_collaborationMutex next to m_collaborationServiceNamesByRequest.
            void prepareCollaborationAssignmentAsync(
                const ndn::Name& requesterName,
                const ndn::Name& requestId,
                CollaborationAssignment assignment,
                std::function<void(bool, std::string,
                                   CollaborationAssignment)> onReady,
                std::shared_ptr<RegistrationState> registrationState = nullptr,
                bool expectedScopedInput = false);
            // registrationState (spec182): non-null when the executing
            // request was bound to a scoped registration; a positive response
            // whose registration closed meanwhile degrades to an error (the
            // retired registration must never commit work in its name).
            void finishRequestExecutionOnEventLoop(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                const RequestMessage& requestMessage,
                ResponseMessage response,
                std::string selectionDigest = "",
                std::shared_ptr<RegistrationState> registrationState = nullptr,
                HandlerOutcome outcome = HandlerOutcome::NotEntered);
            struct RequestScopedInvocationState;
            void commitExecutedRequestResponse(
                const ndn::Name& requesterName, const ndn::Name& providerName,
                const ndn::Name& serviceName, const ndn::Name& requestId,
                const std::string& selectionDigest, const std::string& userToken,
                const std::optional<RequestScopedInvocationState>& requestScopedState,
                LargeDataReferenceResponseResult prepared);
            std::optional<LargeDataReferenceResponseResult> prepareRequestScopedResponse(
                const ndn::Name& requesterName, const ndn::Name& providerName,
                const ndn::Name& serviceName, const ndn::Name& requestId,
                ResponseMessage response, const RequestKeyBundle& keys,
                RequestSecurityBinding binding, size_t thresholdBytes,
                ndn::time::milliseconds freshness,
                std::function<bool()> mayCommit = {},
                std::function<void(LargeDataReferenceResponseResult)> onReady = {},
                bool requireManifest = false);
            void postRequestScopedResponseBatch(std::function<bool()> batch);
            void fetchRequestScopedInputAndDispatch(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                RequestMessage requestMessage,
                const ServiceSelectionMessage& selectionMessage,
                const ndn::Buffer& assignmentPayload,
                const std::string& selectionDigest,
                bool targetedTokenConsumed = false,
                std::shared_ptr<RegistrationState> acceptedRegistration = nullptr);
            void publishExecutionFailureOnEventLoop(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                const RequestMessage& requestMessage,
                const std::string& error,
                std::string selectionDigest = "");
            void completeCollaborationRoleOnEventLoop(
                const ndn::Name& requesterName,
                const ndn::Name& providerName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                std::string selectionDigest = "");
            bool publishCollaborationData(const ndn::Name& requesterName,
                                          const ndn::Name& requestId,
                                          const std::string& producerRole,
                                          const std::string& keyScope,
                                          const ndn::Name& topic,
                                          const ndn::Buffer& payload,
                                          CollaborationLocalWorkObserver localWorkObserver = {},
                                          std::function<bool()> current = {},
                                          std::shared_ptr<std::mutex> authorityMutex = {});
            ndn::Name publishCollaborationLargeData(
                const ndn::Name& requesterName,
                const ndn::Name& requestId,
                const std::string& producerRole,
                const std::string& keyScope,
                const ndn::Name& topic,
                const ndn::Buffer& payload,
                size_t maxSegmentSize,
                int freshnessMs);
            ndn::Name publishCollaborationLargeData(
                const ndn::Name& requesterName,
                const ndn::Name& requestId,
                const std::string& producerRole,
                const std::string& keyScope,
                const ndn::Name& topic,
                const ndn::Buffer& payload,
                size_t maxSegmentSize,
                int freshnessMs,
                CollaborationTransferMetrics* metrics,
                DependencyRedundancy redundancy = DependencyRedundancy::None,
                size_t maxWireBytes = 64 * 1024 * 1024,
                std::function<bool()> current = {},
                std::shared_ptr<std::mutex> authorityMutex = {});
            ndn::Name publishCollaborationLargeDataNamed(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& dataName,
                const ndn::Buffer& payload,
                size_t maxSegmentSize,
                int freshnessMs);
            ndn::Name publishCollaborationLargeDataNamed(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& dataName,
                const ndn::Buffer& payload,
                size_t maxSegmentSize,
                int freshnessMs,
                CollaborationTransferMetrics* metrics);
            ndn::Name
            publishCollaborationLargeDataNamedCurrent(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& dataName,
                const ndn::Buffer& payload,
                size_t maxSegmentSize,
                int freshnessMs,
                CollaborationTransferMetrics* metrics,
                const std::function<bool()>& current,
                const std::shared_ptr<std::mutex>& authorityMutex);
            ImmutableProtectedPublicationStore& getImmutablePublicationStore();
            ndn::Name
            publishCollaborationLargeDataNamedCurrent(
                const ndn::Name& requestId, const std::string& keyScope,
                const ndn::Name& dataName, const ndn::Buffer& payload,
                size_t maxSegmentSize, int freshnessMs, CollaborationTransferMetrics* metrics,
                const std::function<bool()>& current,
                const std::shared_ptr<std::mutex>& authorityMutex,
                const ndn::Name& reusableService,
                DependencyRedundancy redundancy = DependencyRedundancy::None,
                size_t maxWireBytes = 64 * 1024 * 1024);
            std::optional<ndn::Buffer> fetchCollaborationLargeData(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& dataName,
                int timeoutMs,
                std::size_t expectedSegments = 0);
            std::optional<ndn::Buffer> fetchCollaborationLargeData(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& dataName,
                int timeoutMs,
                std::size_t expectedSegments,
                CollaborationTransferMetrics* metrics,
                ndn::Name expectedProducer = {},
                std::function<bool()> current = {},
                bool allowDigestSha256Segments = false,
                std::uint32_t digestSegmentBytes = 0,
                std::uint64_t digestExpectedBytes = 0,
                ndn::Name forwardingHint = {},
                const ndn::Buffer& objectKey = {},
                const ndn::Name& reusableService = {},
                std::size_t maxPlaintextBytes = 64 * 1024 * 1024,
                std::size_t maxSegments = 96 * 1024 * 1024 / ndn::MAX_NDN_PACKET_SIZE);
            bool publishCollaborationDataV1Segments(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const std::vector<std::pair<ndn::Name, ndn::Buffer>>& segments,
                int freshnessMs);
            std::optional<std::vector<ndn::Buffer>> fetchCollaborationDataV1Segments(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& producerPrefix,
                std::uint64_t operationIndex,
                const std::string& producerRank,
                const std::string& tensorDigest,
                std::size_t expectedSegments,
                std::size_t maxSegments,
                int timeoutMs,
                std::function<std::size_t(const ndn::Buffer&)>
                    segmentCountDecoder = {},
                DataV1SegmentNameFilter nameFilter = {});
            bool publishCollaborationSignedExactData(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const std::vector<std::pair<ndn::Name, ndn::Buffer>>& objects,
                int freshnessMs);
            bool publishCollaborationSignedExactData(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const std::vector<std::pair<ndn::Name, ndn::Buffer>>& objects,
                int freshnessMs,
                CollaborationTransferMetrics* metrics);
            ndn::security::SigningInfo exactSigningInfo(ndn::KeyType type) const;
            bool matchesOriginalAuth(const ndn::Data& packet,
                                     const CollaborationTransferMetrics* auth) const;
            bool publishCollaborationOwnedExactData(
                const ndn::Name& requestId, const std::string& keyScope,
                const std::vector<std::pair<ndn::Name, ndn::Buffer>>& objects,
                int freshnessMs, CollaborationTransferMetrics* metrics,
                std::vector<std::shared_ptr<const ndn::Data>>* originals,
                std::size_t maxWireBytes);
            bool publishCollaborationOwnedExactData(
                const ndn::Name& requestId, const std::string& keyScope,
                const std::vector<std::pair<ndn::Name, ndn::Buffer>>& objects,
                int freshnessMs, CollaborationTransferMetrics* metrics,
                std::vector<std::shared_ptr<const ndn::Data>>* originals,
                std::size_t maxWireBytes, const std::function<bool()>& current,
                const std::shared_ptr<std::mutex>& authorityMutex,
                const std::function<void(const std::vector<std::shared_ptr<const ndn::Data>>&)>&
                    retain = {}, std::set<ndn::Name>* memoryNames = nullptr,
                std::size_t memberWindow = 0);
            bool replayCollaborationOwnedExactData(
                const std::vector<std::shared_ptr<const ndn::Data>>& originals,
                CollaborationTransferMetrics* metrics);
            bool replayCollaborationOwnedExactData(
                const std::vector<std::shared_ptr<const ndn::Data>>& originals,
                CollaborationTransferMetrics* metrics,
                const std::function<bool()>& current,
                const std::shared_ptr<std::mutex>& authorityMutex,
                const std::function<void(const std::vector<std::shared_ptr<const ndn::Data>>&)>&
                    retain = {}, std::set<ndn::Name>* memoryNames = nullptr);
            void retainExactPackets(std::weak_ptr<RetainedPackets>& request,
                std::chrono::steady_clock::time_point deadline, std::uint64_t diskLimit,
                const std::vector<std::shared_ptr<const ndn::Data>>& originals,
                const std::function<bool()>& current, bool visible = true);
            bool retirePacketRetention(const std::shared_ptr<RetainedPackets>& request);
            void scheduleRetainedPacketExpiry(
                const std::shared_ptr<RetainedPackets>& request,
                std::chrono::steady_clock::time_point limit =
                    std::chrono::steady_clock::time_point::max());
            std::shared_ptr<RetainedPackets> reserveSegmentedResponse(
                const ndn::Name& prefix, std::uint64_t segmentCount,
                std::chrono::steady_clock::time_point deadline);
            void commitSegmentedResponse(
                const std::shared_ptr<RetainedPackets>& owner,
                std::shared_ptr<const detail::OriginalPacketFile> file);
            std::optional<ndn::Buffer> fetchCollaborationSignedExactData(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& dataName,
                const ndn::Name& expectedProducer,
                int timeoutMs,
                std::function<bool()> shouldCancel = {});
            std::optional<ndn::Buffer> fetchCollaborationSignedExactData(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& dataName,
                const ndn::Name& expectedProducer,
                int timeoutMs,
                std::function<bool()> shouldCancel,
                CollaborationTransferMetrics* metrics);
            std::optional<ndn::Buffer> fetchCollaborationSignedExactData(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& dataName,
                const ndn::Name& expectedProducer,
                int timeoutMs,
                std::function<bool()> shouldCancel,
                CollaborationTransferMetrics* metrics,
                std::function<void(std::exception_ptr)> onFirstReadStarted);
            std::optional<ndn::Buffer> fetchCollaborationSignedExactData(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& dataName,
                const ndn::Name& expectedProducer,
                int timeoutMs,
                std::function<bool()> shouldCancel,
                CollaborationTransferMetrics* metrics,
                std::function<void(std::exception_ptr)> onFirstReadStarted,
                ExactDataFetchPhase phase);
            std::optional<std::vector<ndn::Buffer>> fetchCollaborationSignedExactDataBatch(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const std::vector<ndn::Name>& dataNames,
                const ndn::Name& expectedProducer,
                int timeoutMs,
                std::function<bool()> shouldCancel,
                CollaborationTransferMetrics* metrics,
                std::function<void(std::exception_ptr)> onFirstReadStarted,
                ExactDataFetchPhase phase);
            std::optional<std::vector<ndn::Buffer>> fetchCollaborationSignedExactDataBatch(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const std::vector<ndn::Name>& dataNames,
                const ndn::Name& expectedProducer,
                int timeoutMs,
                std::function<bool()> shouldCancel,
                CollaborationTransferMetrics* metrics,
                std::function<void(std::exception_ptr)> onFirstReadStarted,
                ExactDataFetchPhase phase,
                std::function<bool()> onValidatedData);
            ExactDataFetchOperation startCollaborationSignedExactDataBatch(
                const ndn::Name& requestId,
                const std::string& keyScope,
                std::vector<ndn::Name> dataNames,
                const ndn::Name& expectedProducer,
                int timeoutMs,
                std::function<bool()> shouldCancel,
                std::function<void(std::exception_ptr)> onFirstReadStarted,
                ExactDataFetchPhase phase,
                std::function<bool()> onValidatedData,
                CollaborationLocalWorkObserver localWorkObserver,
                std::size_t maxOutstanding = 0,
                bool retainOriginalWire = false,
                std::size_t maxRetainedWireBytes = 0,
                std::function<void()> onReady = {},
                std::shared_ptr<std::atomic<bool>> signatureRejected = {},
                std::vector<ndn::Name> authorizedLocations = {},
                ExactDataWireRecovery recoverMissing = {},
                bool hybridKeyBootstrap = false,
                std::vector<std::size_t> optionalSlots = {},
                ExactDataRecoveryReady recoveryReady = {},
                std::optional<ExactManifestRead> manifestRead = std::nullopt,
                const CollaborationTransferMetrics* memberAuth = nullptr);
            void publishCollaborationFinalResponse(
                const ndn::Name& requesterName,
                const ndn::Name& serviceName,
                const ndn::Name& requestId,
                const RequestMessage& requestMessage,
                const ndn::Buffer& payload,
                const std::string& selectionDigest,
                bool status,
                const std::string& errorInfo);
            void onCollaborationDataMessage(
                const ndn::svs::SVSPubSub::SubscriptionData& subscription);
            void deliverCollaborationData(const ndn::Name& key, const CollaborationData& data);
            void failCollaborationInput(const ndn::Name& requestId, const std::string& reason);
            void retireCollaborationInput(const ndn::Name& requestId);
            void enqueueCollaborationCallback(const ndn::Name& requestId, std::function<void()> callback);
            void addCollaborationSubscription(
                const ndn::Name& requestId,
                KeyScope keyScope,
                Topic topicPrefix,
                std::function<void(const CollaborationData&)> onData);
            void addCollaborationSubscription(
                const ndn::Name& requesterName,
                const ndn::Name& requestId,
                RequestMessage requestMessage,
                CollaborationAssignment assignment,
                KeyScope keyScope,
                Topic topicPrefix,
                std::function<void(CollaborationContext&,
                                   const CollaborationData&)> onData);
            void addCollaborationReceiveFilter(const ndn::Name& requestId,
                                                KeyScope keyScope,
                                                Topic topicPrefix);
            void decryptCollaborationDataOrQueue(
                const ndn::Name& dataName,
                const ndn::Name& requestId,
                const ndn::Name& producer,
                const CollaborationDataMessage& message);
            bool maybeFetchCollaborationScopeKey(
                const ndn::Name& requestId,
                const KeyScope& keyScope);
            std::vector<CollaborationData> waitForCollaborationData(
                const ndn::Name& requestId,
                const std::string& keyScope,
                const ndn::Name& topicPrefix,
                size_t minCount,
                int timeoutMs);
            static CollaborationAssignment parseCollaborationAssignment(
                const ndn::Name& serviceName,
                const ndn::Buffer& payload);
            ndn::nacabe::Consumer& activeNacConsumer()
            {
                return m_testNacConsumer ? *m_testNacConsumer : nacConsumer;
            }

            ndn::nacabe::CacheProducer& activeNacProducer()
            {
                return m_testNacProducer ? *m_testNacProducer : nacProducer;
            }
            ndn::Face& m_face;
            ndn::Scheduler m_scheduler;
            /** Re-fetch this provider's permissions on the configured period, so a withdrawal reaches a
             *  Provider that has already been provisioned. */
            void scheduleProviderPermissionRefresh();
            bool m_providerPermissionRefreshScheduled = false;
            ndn::Name identity;
            ndn::KeyChain m_keyChain;
            ndn::KeyChain* m_testSigningKeyChain = nullptr;
            std::vector<std::shared_ptr<ndn::ScopedRegisteredPrefixHandle>> m_contentRegistrations;
            std::shared_ptr<ndn::svs::SVSPubSub> m_svsps;
            LocalPublicationHandler m_localPublicationHandler;
            mutable std::mutex m_streamPublicationInterceptorMutex;
            StreamPublicationInterceptorForTest m_streamPublicationInterceptorForTest;
            StreamRetentionInterceptorForTest m_streamRetentionInterceptorForTest;
            StreamRetentionExpiryObserverForTest m_streamRetentionExpiryObserverForTest;
            mutable std::mutex m_collaborationPublicationInterceptorMutex;
            CollaborationPublicationInterceptorForTest m_collaborationPublicationInterceptorForTest;
            std::shared_ptr<MessageValidator> validator;
            // Includes timed-out Context crypto until its Face callback drains.
            std::shared_ptr<std::atomic<size_t>> m_pendingContextCrypto =
              std::make_shared<std::atomic<size_t>>(0);
            std::unique_ptr<SecurityProfileStore> m_securityProfiles;
            std::shared_ptr<const SecurityProfileStore::Record> m_localSecurityProfile;
            std::shared_ptr<const SecurityProfileStore::Record> ensurePublishedSecurityProfile();
            // Face-owned diagnostic for explicit ambiguous request rejection.
            std::vector<std::string> m_serviceNames;

            //ndn::security::Validator nac_validator;
            ndn::Name currentControllerIdentityForControl() const;
            std::optional<ndn::Interest> prepareControllerControlQuery(
                const ndn::Name& producer, const std::string& operation,
                const ndn::Block& parameters, int attempt);
            // Face-owned prepared control calls; expiry follows their existing message owner.
            std::map<ndn::Name, ndn::Interest> m_preparedControlInterests;
            // Face-owned original acknowledgements live through the signed call expiry.
            struct OriginalControlAck {
                std::shared_ptr<const ndn::Data> packet;
                ndn::Interest request;
                uint64_t expiresAtUs;
            };
            std::map<ndn::Name, OriginalControlAck> m_originalControlAcks;
            size_t m_originalControlAckBytes = 0;
            bool admitOriginalControlAck(const ndn::Name& name, uint64_t expiresAtUs);
            bool serveOriginalControlAck(const ndn::Interest& request);
            void publishOriginalControlAck(const ndn::Interest& request, const ndn::Data& packet, uint64_t expiresAtUs);
            TrustSchemaValidator nac_validator{m_face};
            ndn::security::Certificate identityCert;
            ndn::security::Certificate signingCert;
            ndn::security::Certificate attrAuthorityCertificate;
            std::shared_ptr<detail::NacConsumerTransport> m_nacConsumerTransport;
            std::unique_ptr<ndn::Face> m_nacConsumerFace;
            ndn::nacabe::Consumer nacConsumer;
            std::unique_ptr<ndn::nacabe::Consumer> m_testNacConsumer;
            // LocalMock fixtures do not model the production Controller/AA
            // bootstrap lifecycle.  Keep their refresh path fail-closed until
            // the fixture explicitly completes its bootstrap.
            bool m_isLocalMock = false;
            //ndn::nacabe::Producer nacProducer;
            NetworkTelemetryStore m_networkTelemetry;
            struct PeerProbeCallbackState
            {
                explicit PeerProbeCallbackState(ServiceProvider* provider)
                  : owner(provider)
                {
                }

                std::mutex mutex;
                std::condition_variable drained;
                ServiceProvider* owner = nullptr;
                size_t activeCallbacks = 0;
                size_t pendingValidations = 0;
            };
            class PeerProbeCallbackLease
            {
            public:
                explicit PeerProbeCallbackLease(
                    std::weak_ptr<PeerProbeCallbackState> state);
                ~PeerProbeCallbackLease();
                PeerProbeCallbackLease(const PeerProbeCallbackLease&) = delete;
                PeerProbeCallbackLease& operator=(
                    const PeerProbeCallbackLease&) = delete;

                explicit operator bool() const { return m_owner != nullptr; }
                ServiceProvider* get() const { return m_owner; }

            private:
                std::shared_ptr<PeerProbeCallbackState> m_state;
                ServiceProvider* m_owner = nullptr;
                bool m_acquired = false;
            };
            class PeerProbeValidationPermit
            {
            public:
                explicit PeerProbeValidationPermit(
                    std::shared_ptr<PeerProbeCallbackState> state);
                ~PeerProbeValidationPermit();
                PeerProbeValidationPermit(const PeerProbeValidationPermit&) = delete;
                PeerProbeValidationPermit& operator=(
                    const PeerProbeValidationPermit&) = delete;

                explicit operator bool() const { return m_reserved.load(); }
                void release();

            private:
                std::shared_ptr<PeerProbeCallbackState> m_state;
                std::atomic<bool> m_reserved{false};
            };
            std::shared_ptr<PeerProbeCallbackState> m_peerProbeCallbackState =
                std::make_shared<PeerProbeCallbackState>(this);
            // Private fixture observer; configured before collection, used on Face IO.
            // It observes the real validator rather than replacing authentication.
            std::function<void(const char*, size_t, size_t)> m_peerGoodputStageObserver;
            mutable std::mutex m_peerProbeInterestSignerMutex;
            std::shared_ptr<PeerProbeInterestSigner> m_peerProbeInterestSigner;
            struct PeerProbeRateWindow
            {
                std::chrono::steady_clock::time_point started;
                std::chrono::steady_clock::time_point lastUsed;
                size_t accepted = 0;
            };
            mutable std::mutex m_peerProbeRateMutex;
            std::map<std::string, PeerProbeRateWindow> m_peerProbeRateWindows;
            struct SourceGoodputTrain;
            // Face-thread-only map; callbacks hold weak references to each
            // bounded train and obtain a PeerProbeCallbackLease before use.
            std::map<std::string, std::shared_ptr<SourceGoodputTrain>> m_sourceGoodputTrains;
            void queuePeerGoodputTrain(const ndn::Interest& interest,
                                      const ndn::Name& observer,
                                      const std::string& scope,
                                      const std::string& runNonce,
                                      size_t segment);
            ndn::nacabe::CacheProducer nacProducer;
            // LocalMock may sign with a fixture-owned in-memory KeyChain.
            // NAC-ABE Producer stores its KeyChain by reference, so changing
            // only the direct signing pointer is insufficient.
            std::unique_ptr<ndn::nacabe::CacheProducer> m_testNacProducer;
            ndn::security::SigningInfo m_signingInfo;
            // Environment-driven tracing must be resolved before the native
            // Python wrapper starts the Face loop; Python does not call the
            // C++ setter used by the standalone examples.
            bool m_timelineTrace = timelineTraceEnvEnabled();
            // Face-owned size bound for the configured Data signer, never a wire signature.
            ndn::tlv::SignatureTypeValue m_previewSignatureType = ndn::tlv::NullSignature;
            uint32_t m_previewSignatureBytes = 0;
            size_t m_currentPolicyEpoch = 0;
            mutable std::mutex m_controllerVersionMutex;
            std::optional<ControllerVersion> m_controllerVersion;
            std::map<std::string, RevocationState> m_revocationStates;
            std::map<std::string, PolicyRefreshCoordinator>
                m_policyRefreshCoordinators;
            ndn::Name m_controllerPrefix;
            std::map<std::string, std::shared_ptr<detail::PolicyStatusFetch>>
                m_policyStatusFetchInFlight;
            /** Reports that this Provider's authority was withdrawn; empty when the host ignores it. */
            std::function<void(const std::vector<std::string>&)> m_authorityWithdrawnHook;
            uint64_t m_nextPolicyStatusFetchTicket = 0;
            std::map<std::string, std::pair<ControllerVersion, uint64_t>>
                m_policyStatusRefreshScheduled;
            std::map<std::string, ndn::scheduler::ScopedEventId> m_policyStatusExpiryEvents;
            // A grant-only PermissionResponse can add a service while the
            // ABE generation remains unchanged. Defer one identity-scoped
            // DKEY replacement for the affected service until its signed
            // PolicyStatus is installed; keep this per-service so an update
            // for S cannot trigger a refresh while installing T's status.
            std::set<std::string> m_nacDkeyRefreshPendingServices;
            // ControllerVersion of the last permission wave for which a
            // DKEY refresh was requested; same-wave service status installs
            // collapse into that single identity-wide replacement fetch.
            std::optional<ControllerVersion> m_lastDkeyRefreshWave;
            // Opt-in durable runtime status (NDNSF_PERSIST_RUNTIME_STATE):
            // accepted per-service statuses are persisted and restored across
            // process restart.  DKEY material is never stored.
            std::unique_ptr<RuntimeStatusStore> m_runtimeStatusStore;
            std::map<std::string, RuntimeStatusStore::Record>
                m_persistedRuntimeStatuses;
            // Process-incarnation fence used by deployment capability and
            // readiness contracts. It is never an authorization secret.
            const uint64_t m_processStartedAtUs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
            // Face-executor-owned original protected packets; never request-owned.
            std::unique_ptr<ImmutableProtectedPublicationStore> m_immutableProtectedPublications;
            std::mutex m_retainedPacketMutex;
            std::vector<std::shared_ptr<RetainedPackets>> m_retainedPackets;
            std::function<void()> m_testImmutablePublicationQueued;
            std::function<void(const ndn::Name&)> m_testBeforeImmutablePublicationCommit;
            std::function<void(const ndn::Name&)> m_testAfterImmutablePublicationCommit;
            std::vector<ndn::Name> m_lastPublishedCkNames;
            size_t m_requiredKeyEpoch = 0;
            uint64_t m_policyGracePeriodMs = 0;
            HybridMessageCrypto m_hybridMessageCrypto;
            HybridCryptoCounters m_hybridCryptoCounters;
            BoundedWorkerPool m_handlerPool{"ServiceProvider application handlers"};
            BoundedWorkerPool m_ackPool{"ServiceProvider ACK handlers"};
            // Shared with queued Face callbacks; inspect before dereferencing this.
            std::shared_ptr<std::atomic<bool>> m_fetchStopping =
                std::make_shared<std::atomic<bool>>(false);
            static constexpr std::size_t COLLABORATION_FETCH_CAPACITY = 1024;
            BoundedWorkerPool m_fetchPool{
                "ServiceProvider collaboration fetches", COLLABORATION_FETCH_CAPACITY};
            BoundedWorkerPool m_retainedPacketReadPool{"ServiceProvider exact packet reads", 256};
            std::shared_ptr<std::atomic_size_t> m_retainedPacketReads =
                std::make_shared<std::atomic_size_t>(0);
            std::shared_ptr<detail::CollaborationInputBudget> m_inputBudget;

            // ChanllengeID->(Token->RequestNameWithoutRequestID)
            std::map<ndn::Name,std::pair<std::string, ndn::Name>> chanllengeRecords;
            // RequestPrefix is a Request Name Without RequestID
            std::set<ndn::Name> authorizedRequestPrefixSet;
            // Requests that are authorized request -> requestPrefix
            std::map<ndn::Name,ndn::Name> unauthorizedRequestMap;

            /*
                pending requests waiting for Service Selection Message;
                (/<requesterName>/<serviceName>/<requestID> -> RequestMessage)
            */
            std::map<ndn::Name,std::shared_ptr<RequestMessage>> pendingRequests;
            // spec182: registration-generation binding per pending request.
            // Mirrors pendingRequests (same key space, same lock
            // m_pendingRequestMutex, same lifetime).
            std::map<ndn::Name, std::shared_ptr<RegistrationState>>
                m_pendingRegistrationStates;
            std::map<ndn::Name,std::string> pendingProviderTokens;
            // Keyed by the existing requester/service/request-id pending key.
            // Stream attachment never creates a second request identity.
            std::map<ndn::Name, std::shared_ptr<StreamInvocationLifecycle>>
                m_streamLifecycles;
            std::map<ndn::Name, std::shared_ptr<StreamEventPublisher>>
                m_streamPublishers;
            std::map<ndn::Name, StreamBinding> m_streamBindings;
            std::map<ndn::Name, ReservationLease> pendingReservationLeases;
            detail::ExclusiveAck m_exclusiveAck;
            std::set<ndn::Name> m_recentProviderRequests;
            std::set<ndn::Name> m_selectedProviderRequests;
            std::set<ndn::Name> m_selectionDecryptsInFlight;
            struct R1AcceptedSelectionDecision
            {
                std::string decisionDigest;
                std::string providerTokenHash;
                std::string decision;
                ndn::Buffer receiptWire;
                uint64_t retainUntilMs = 0;
            };
            // First authenticated decision for a reservation is immutable.
            // Retaining the token proof permits exact duplicate decisions to
            // be acknowledged after their pending request has been consumed.
            std::map<std::string, R1AcceptedSelectionDecision>
                m_r1AcceptedSelectionDecisions;
            std::map<ndn::Name, std::string> m_pendingRequestTokenHashes;
            std::map<ndn::Name, std::string> m_selectedProviderTokenHashes;
            std::set<std::string> m_recentProviderRequestTokenHashes;
            std::set<std::string> m_consumedProviderTokenHashes;
            // Only selections with multiple separately dispatched local roles need a count.
            // The pending request owns it under m_pendingRequestMutex.
            std::map<ndn::Name, std::size_t> m_collaborationLocalRolesRemaining;
            struct RequestScopedInvocationState
            {
                RequestKeyBundle keys;
                RequestSecurityBinding binding;
                std::uint64_t inputBytes = 0;
                std::uint64_t inputPackets = 0;
                std::uint64_t inputAttempt = 0;
                bool inputObserved = false;
                bool inputClaimed = false;
                bool inputNestedInSelection = false;
                bool inputNestedInRequest = false;
                std::shared_ptr<detail::SegmentManifestFetch> inputManifestFetch{};
                std::shared_ptr<RegistrationState> issuer{};
                std::shared_ptr<TokenPublication> collaboration{};
                size_t batchHint = 0;
            };
            // One state entry is created only after a Selection envelope is
            // authenticated and consumed.  It is retained until the
            // terminal Response is published so the response key cannot be
            // reconstructed from a service-wide ABE key.
            std::map<ndn::Name, RequestScopedInvocationState>
                m_requestScopedInvocations;
            NonceRegistry m_requestScopedNonceRegistry;
            struct PreparedDeploymentExecution
            {
                ndn::Name requesterName;
                ndn::Name providerName;
                ndn::Name serviceName;
                ndn::Name requestId;
                RequestMessage request;
                DeploymentPlan plan;
                ProviderReadyMessage ready;
                std::string selectionDigest;
                std::string activationDigest;
                bool activated = false;
            };
            DeploymentPrepareHandler m_deploymentPrepareHandler;
            ProviderReadyPublisher m_providerReadyPublisher;
            std::map<ndn::Name, R1SelectionDecisionHandler>
                m_r1SelectionDecisionHandlers;
            std::shared_ptr<GenericSelectionTxnStore>
                m_genericSelectionTxnStore;
            std::map<ndn::Name, std::shared_ptr<OpaqueSelectionParticipant>>
                m_opaqueSelectionParticipants;
            std::map<ndn::Name, R1ReservationTerminalHandler>
                m_r1ReservationTerminalHandlers;
            std::map<ndn::Name, std::string> m_r1ReservationByRequest;
            std::map<std::string, PreparedDeploymentExecution> m_preparedDeployments;
            mutable std::map<std::string, TargetedProviderTokenState>
                m_targetedProviderTokens;
            std::vector<std::weak_ptr<const TokenPublication::Reservation>> m_stagedTargetedTokens;
            mutable std::mutex m_pendingRequestMutex;
            std::map<ndn::Name, RegisteredCollaborationService> m_collaborationServices;
            std::map<ndn::Name, std::vector<std::shared_ptr<const CollaborationInputNotification>>> m_collaborationDataByRequest;
            std::map<ndn::Name, std::shared_ptr<CollaborationInputRequestState>> m_collaborationInputRequests;
            std::map<ndn::Name, std::map<KeyScope, ndn::Buffer>> m_collaborationScopeKeysByRequest;
            std::map<ndn::Name, std::map<KeyScope, ndn::Name>> m_collaborationScopeKeyDataNamesByRequest;
            std::map<ndn::Name, ndn::Name> m_collaborationServiceNamesByRequest;
            // spec182: registration-generation binding per collaboration
            // request.  Mirrors m_collaborationServiceNamesByRequest (same
            // requestId key space, same lock m_collaborationMutex, same
            // lifetime); non-null only when the collaboration request was
            // accepted against a scoped collaboration registration.
            std::map<ndn::Name, std::shared_ptr<RegistrationState>>
                m_collaborationRegistrationStates;
            std::set<std::string> m_collaborationScopeKeyFetchesInFlight;
            std::map<ndn::Name, std::vector<PendingEncryptedCollaborationData>> m_pendingEncryptedCollaborationData;
            // One live SVS subscription per request/producer pair.  The
            // subscription is retained only for the collaboration request;
            // individual token fetches consume from its bounded publication
            // inbox instead of repeatedly installing catch-up subscriptions.
            std::map<ndn::Name,
                     std::map<ndn::Name,
                              std::shared_ptr<DataV1SubscriptionState>>>
                m_dataV1SubscriptionsByRequest;
            std::map<std::string, ndn::Buffer> m_collaborationArtifacts;
            std::vector<std::shared_ptr<const CollaborationSubscription>> m_collaborationSubscriptions;
            std::mutex m_collaborationMutex;
            std::condition_variable m_collaborationCv;
            std::atomic<uint64_t> m_collaborationSequence{0};
            std::atomic<size_t> m_selectedOutstandingRequests{0};
            size_t m_cleanupInvocationCount = 0;
            size_t m_tokenConsumeCount = 0;
            ndn::time::milliseconds m_pendingRequestTimeoutGrace{1000};
            bool m_performanceMode = false;
            bool m_useTokens = true;
            bool m_adaptiveAckAdmission = false;
            size_t m_providerAckMaxPending = 0;
            ndn::time::milliseconds m_providerAckMaxEventLoopLag{0};
            ndn::time::milliseconds m_providerAckMaxSelectionLag{0};
            mutable std::mutex m_pendingCleanupDeadlineMutex;
            std::map<ndn::Name, std::chrono::steady_clock::time_point>
                m_pendingCleanupDeadlines;
            std::map<ndn::Name, uint64_t> m_pendingCleanupExpiryUnixMs;
            struct AcceptedWork
            {
                std::chrono::steady_clock::time_point limit;
                bool active = false;
            };
            std::map<ndn::Name, AcceptedWork> m_authoritativePendingCleanupDeadlines;
            std::map<ndn::Name, ProviderRequestLifecycleStatus>
                m_providerRequestLifecycleStatuses;
            std::map<std::string, SelectionExecutionStatus>
                m_selectionExecutionStatuses;
            // Selection operation status is updated by collaboration worker
            // threads and may be queried from the Face thread concurrently.
            // Keep map/vector lifetime and snapshot reads under one lock.
            mutable std::mutex m_selectionExecutionStatusMutex;
            ProviderRequestLifecycleCallback m_providerRequestLifecycleCallback;
            std::map<std::string, uint64_t> m_providerAdmissionCounters;
            ProviderAdmissionLeaseTable m_genericAdmissionLeases;

            ndn::random::RandomNumberEngine random;

        private:
            // Disjoint admitted batches may occupy unused FIFO slots in publication
            // order. Manifest sources already carry their full-wire digests.
            ndn::InMemoryStorageFifo m_indexedIms;
            std::vector<std::shared_ptr<const ndn::Data>> m_unindexedMembers;

        protected:
            ndn::InMemoryStorageFifo& indexedImsLocked();
            std::shared_ptr<const ndn::Data> findImsLocked(const ndn::Interest& interest);
            std::mutex _cache_mutex;
            struct PendingImsInterest
            {
                ndn::Interest interest;
                ndn::time::steady_clock::time_point requestedAt;
                ndn::time::steady_clock::time_point expiresAt;
            };
            using PendingImsInterestList = std::list<PendingImsInterest>;
            using PendingImsInterestIterator = PendingImsInterestList::iterator;
            PendingImsInterestIterator erasePendingImsExactLocked(
                PendingImsInterestIterator it);
            void retireSerialPacketLocked(const ndn::Name& fullName, const ndn::Name& name);
            // Renewal only extends a deadline. A stale lower bound after removal
            // may trigger one early scan, but never misses an expired waiter.
            ndn::time::steady_clock::time_point m_pendingExpiryLowerBound =
                ndn::time::steady_clock::time_point::max();
            // One owner for live exact waiters in insertion order. Each map
            // bucket holds iterators into this list; removal updates both.
            PendingImsInterestList m_pendingExactImsInterests;
            std::unordered_map<ndn::Name, std::vector<PendingImsInterestIterator>>
                m_pendingImsInterestsByName;
            std::vector<PendingImsInterest> m_pendingPrefixImsInterests;

            OptionalServiceDiscovery m_ServiceDiscovery;
            std::map<std::string, std::string> m_ndnsdMeta;
            mutable std::mutex m_ndnsdMetaMutex;
            std::unique_ptr<ndn::Scheduler> m_ndnsdScheduler;
            ndn::scheduler::ScopedEventId m_ndnsdHeartbeatEvent;
            int m_ndnsdHeartbeatIntervalSeconds = 0;

            ServiceAuthorizationTable m_authorizations;

            ConfigManager m_configManager;

            PublicationHistory m_publications;

            // spec182 scoped registration bookkeeping.  All registration-path
            // code runs on the Face event thread, so m_registrationGeneration
            // needs no extra lock; m_registrationControl->mutex serializes
            // only against the Provider destructor.  m_registrationControl is
            // null only if construction never completed.
            friend struct ServiceProviderTestAccess;

            std::shared_ptr<RegistrationControl> m_registrationControl;
            uint64_t m_registrationGeneration = 0;

            std::map<ServiceKey, RegisteredService> m_services;
    };
}

#endif
