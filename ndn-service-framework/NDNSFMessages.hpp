#ifndef NDN_SERVICE_FRAMEWORK_MESSAGES_HPP
#define NDN_SERVICE_FRAMEWORK_MESSAGES_HPP

#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "common.hpp"
#include "ControllerVersion.hpp"
#include "InvocationStream.hpp"
#include "CollaborationDataflow.hpp"

namespace ndn_service_framework {

namespace tlv {
    // Message types
    enum {
        RequestMessageType = 128,
        ResponseMessageType = 129,
        RequestAckMessageType = 130,
        ServiceSelectionMessageType = 131,
        ServiceAccessMessageType = 132,
        ServiceProvisionMessageType = 133,
        TokenType = 150,
        PayloadType = 151,
        StatusType = 152,
        ErrorInfoType = 153,
        RequestIDType = 154,
        StrategyType = 155,
        PermissionEntryType = 156,
        PermissionResponseType = 157,
        ProviderNameType = 158,
        ServiceNameType = 159,
        PermissionKindType = 160,
        TargetIdentityType = 161,
        TtlType = 162,
        VersionType = 163,
        EncryptedPermissionResponseType = 164,
        RecipientCertNameType = 165,
        AlgorithmType = 166,
        EncryptedAesKeyType = 167,
        IvType = 168,
        CipherTextType = 169,
        UserTokenType = 170,
        ProviderTokenType = 171,
        HybridMessageEnvelopeType = 172,
        KeyIdType = 173,
        EpochIdType = 174,
        NonceType = 175,
        AuthTagType = 176,
        WrappedMessageKeyType = 177,
        MessageTypeType = 178,
        CollaborationDataMessageType = 179,
        KeyScopeType = 180,
        TopicType = 181,
        ProducerRoleType = 182,
        SequenceType = 183,
        AssignmentPayloadType = 184,
        SelectionProviderEntryType = 0xF503,
        PolicyManifestType = 185,
        ValidFromType = 186,
        GracePeriodMsType = 187,
        RequiredKeyEpochType = 188,
        RequestModeType = 189,
        ControllerVersionType = 0xF700,
        AllowedServiceListType = 0xF501,
        AllowedServiceType = 0xF502,
        DeploymentIntentType = 0xF610,
        ProviderCapabilityOfferType = 0xF611,
        DeploymentPlanType = 0xF612,
        ProviderReadyMessageType = 0xF613,
        ReadyAcknowledgementType = 0xF614,
        ExecutionActivateMessageType = 0xF615,
        SecureStatusQueryType = 0xF616,
        SecureStatusSnapshotType = 0xF617,
        DeploymentControlFieldType = 0xF618,
        DeploymentControlFieldNameType = 0xF619,
        DeploymentControlFieldValueType = 0xF61A,
        RequestCapabilitiesType = 0xF61B,
        EncryptedRequestInputType = 0xF61C,
        SelectionInputKeyOfferType = 0xF61D,
        SelectionInputKeyGrantType = 0xF61E,
        ReservationLeaseType = 0xF61F,
        SelectionDecisionType = 0xF620,
        SelectionDecisionReceiptType = 0xF621,
        RecipientEncryptedAssignmentType = 0xF622,
        StageInputEvidenceType = 0xF623,
        StageAbortType = 0xF624,
        SelectionDecisionTombstoneType = 0xF625,
        AttemptType = 0xF626,
        OpaqueAssignmentSetType = 0xF627,
        OpaqueAssignmentItemType = 0xF628,
        CollaborationAssignmentEnvelopeType = 0xF629,
        CollaborationRoleType = 0xF62A,
        CollaborationArtifactType = 0xF62B,
        CollaborationProvisioningType = 0xF62C,
        CollaborationProvisioningTimeoutType = 0xF62D,
        CollaborationOpaquePayloadType = 0xF62E,
        CollaborationScopeKeysType = 0xF62F,
        CollaborationScopeKeyType = 0xF630,
        CollaborationScopeKeyNameType = 0xF631,
        CollaborationScopeKeyValueType = 0xF632,
        CollaborationScopeKeyDataNamesType = 0xF633,
        CollaborationScopeKeyDataNameType = 0xF634,
        CollaborationScopeKeyDataValueType = 0xF635,
        CollaborationArtifactDataNameType = 0xF636,
        // Request-scoped confidentiality containers.  The concrete wire
        // schema lives in RequestConfidentiality.hpp; Core messages retain
        // them as opaque, validated blocks to avoid coupling the message
        // layer to the crypto implementation.
        RequestSecurityBindingType = 0xF810,
        AeadEnvelopeType = 0xF820,
        SelectionKeyEnvelopeType = 0xF830,
        EncryptionCertificateAdvertisementType = 0xF840,
        CertificateNameType = 0xF841,
        CertificateDigestType = 0xF842,
        CertificateValidFromType = 0xF843,
        CertificateValidUntilType = 0xF844,
        KeyEnvelopeAlgorithmType = 0xF845,
        PeerNetworkProbeType = 0xF846,
        PeerNetworkProbeResponseType = 0xF847,
        PeerNetworkGoodputProbeType = 0xF848,
        PeerNetworkGoodputProbeResponseType = 0xF849,
        InputDataType = 0xF900,
        InputDataNameType = 0xF901,
        InputEncryptionKeyType = 0xF902,
        ResultNameType = 0xF903,
        ResultEncryptionKeyType = 0xF904,
        ProviderTokenBatchType = 0xF905,
        ExpiresAtMsType = 0xF906,
        ProviderBootEpochType = 0xF907,
        RegistrationGenerationType = 0xF908,
    };

    // Selection strategies.
    enum {
        FirstResponding = 0,
        RandomSelection = 1,
        AllSelected = 2,
    };

    enum {
        NormalRequest = 0,
        // Targeted invocation still uses NDNSF Request/Response, but skips the
        // normal ACK/Selection phase because the requester already names the
        // intended provider.
        TargetedRequest = 1,
        TargetedBootstrapRequest = 2,
    };

    enum {
        UserPermission = 0,
        ProviderPermission = 1,
    };
}

class AbstractMessage {
public:
    virtual ~AbstractMessage() {}

    virtual ndn::Block WireEncode() const = 0;
    virtual bool WireDecode(const ndn::Block& block) = 0;
    virtual void Clear() = 0;
};

namespace detail {

/**
 * Bind a Response-name Provider to the identity encoded by a Data
 * KeyLocator certificate name. The caller must only pass a certificate name
 * from a Data packet already accepted by the configured trust validator.
 */
std::optional<ndn::Name>
matchResponseProviderIdentity(const ndn::Name& responseProvider,
                             const ndn::Name& keyLocatorCertificateName);

} // namespace detail

/** Canonical bounded container shared by Spec 129 deployment-control messages.
 *
 * Values are opaque UTF-8/byte strings at Core level. DI interprets model and
 * runtime fields; Core owns version, bounds, canonical wire, and digest.
 */
class DeploymentControlMessage : public AbstractMessage
{
public:
    static constexpr uint64_t VERSION = 1;
    static constexpr size_t MAX_FIELDS = 64;
    static constexpr size_t MAX_FIELD_NAME = 64;
    static constexpr size_t MAX_FIELD_VALUE = 8192;
    static constexpr size_t MAX_WIRE_SIZE = 65536;

    explicit DeploymentControlMessage(uint32_t messageType = tlv::DeploymentIntentType);
    void setVersion(uint64_t version);
    uint64_t getVersion() const;
    void setField(const std::string& name, const std::string& value);
    bool hasField(const std::string& name) const;
    const std::string& getField(const std::string& name) const;
    const std::map<std::string, std::string>& getFields() const;
    std::string computeDigest() const;
    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;

protected:
    uint32_t getMessageType() const;

private:
    uint32_t messageType_;
    uint64_t version_ = VERSION;
    std::map<std::string, std::string> fields_;
    mutable ndn::Block wire_;
};

class DeploymentIntent : public DeploymentControlMessage
{ public: DeploymentIntent(); };
class ProviderCapabilityOffer : public DeploymentControlMessage
{ public: ProviderCapabilityOffer(); };
class DeploymentPlan : public DeploymentControlMessage
{ public: DeploymentPlan(); };
class ProviderReadyMessage : public DeploymentControlMessage
{ public: ProviderReadyMessage(); };
class ReadyAcknowledgement : public DeploymentControlMessage
{ public: ReadyAcknowledgement(); };
class ExecutionActivateMessage : public DeploymentControlMessage
{ public: ExecutionActivateMessage(); };
class SecureStatusQuery : public DeploymentControlMessage
{ public: SecureStatusQuery(); };
class SecureStatusSnapshot : public DeploymentControlMessage
{ public: SecureStatusSnapshot(); };
class RequestCapabilities : public DeploymentControlMessage
{
public:
    static constexpr const char* EXCLUSIVE_ACK_FIELD = "ExclusiveAckV1";
    static constexpr const char* PUBLIC_REQUEST_ID_FIELD = "DI_PublicRequestId";
    static constexpr const char* INPUT_MANIFEST_V1_FIELD = "NDNSF_InputManifestV1";
    static constexpr const char* RESPONSE_MANIFEST_V1_FIELD = "NDNSF_ResponseManifestV1";
    RequestCapabilities();
};
class PeerNetworkProbe : public DeploymentControlMessage
{ public: PeerNetworkProbe(); };
class PeerNetworkProbeResponse : public DeploymentControlMessage
{ public: PeerNetworkProbeResponse(); };
class PeerNetworkGoodputProbe : public DeploymentControlMessage
{ public: PeerNetworkGoodputProbe(); };
class PeerNetworkGoodputProbeResponse : public DeploymentControlMessage
{ public: PeerNetworkGoodputProbeResponse(); };
class EncryptedRequestInput : public DeploymentControlMessage
{ public: EncryptedRequestInput(); };
class SelectionInputKeyOffer : public DeploymentControlMessage
{ public: SelectionInputKeyOffer(); };
class SelectionInputKeyGrant : public DeploymentControlMessage
{ public: SelectionInputKeyGrant(); };
class ReservationLease : public DeploymentControlMessage
{ public: ReservationLease(); };
class SelectionDecision : public DeploymentControlMessage
{ public: SelectionDecision(); };
class SelectionDecisionReceipt : public DeploymentControlMessage
{ public: SelectionDecisionReceipt(); };
class RecipientEncryptedAssignment : public DeploymentControlMessage
{ public: RecipientEncryptedAssignment(); };
class StageInputEvidence : public DeploymentControlMessage
{ public: StageInputEvidence(); };
class StageAbort : public DeploymentControlMessage
{ public: StageAbort(); };
class SelectionDecisionTombstone : public DeploymentControlMessage
{ public: SelectionDecisionTombstone(); };

/** Metadata for the RSA encryption certificate used by the request-scoped
 * key envelope.  This is intentionally separate from the signing
 * certificate: the advertisement is a binding input, while the enclosing
 * Request/ACK remains authenticated by the normal NDNSF Data signature. */
struct EncryptionCertificateAdvertisement : public AbstractMessage
{
    static constexpr uint32_t TYPE = tlv::EncryptionCertificateAdvertisementType;

    ndn::Name certificateName;
    std::string certificateDigest;
    uint64_t validFromMs = 0;
    uint64_t validUntilMs = 0;
    std::vector<std::string> supportedEnvelopeAlgorithms;

    bool isValid(uint64_t nowMs = 0) const;
    bool supportsAlgorithm(const std::string& algorithm) const;
    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;
};

/** Exact immutable profile reference. Resolution is local, never serialized. */
struct SecurityProfileReference
{
    static constexpr uint32_t TYPE = 0xF855;
    ndn::Name name;
    std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement;
    ndn::Block wireEncode() const;
    static SecurityProfileReference wireDecode(const ndn::Block& wire);
};

/** Encrypted object named by its Producer. The key travels inside a protected message. */
struct ExternalPayload
{
  ndn::Name name;
  ndn::Buffer key;
};

struct ProviderTokenBatch
{
  uint64_t expiresAtMs = 0;
  std::vector<std::string> providerTokens;
};

class RequestMessage : public AbstractMessage {
public:
    RequestMessage();
    RequestMessage(const RequestMessage& other);
    RequestMessage& operator=(const RequestMessage& other);

    /** Provider's own v3 participation metadata. Never supplied by a wire decoder. */
    const ndn::Buffer* getLocalAckMetaData() const { return m_localAckMetaData.get(); }

    void setTokens(const std::map<std::string, std::string>& tokens);
    void setUserToken(const std::string& userToken);
    void setProviderToken(const std::string& providerToken);
    void setPayload(ndn::Buffer& payload, size_t size);
    void setPayloadBlock(const ndn::Block& payloadBlock);
    /** Local preparation input: protected candidate-visible bytes, separate from execution input.
     * The User places these bytes in the existing Request Payload after preserving private input.
     * This parameter is not a new wire field and requires request-scoped confidentiality.
     */
    static constexpr size_t MAX_DISCOVERY_PAYLOAD_SIZE = 4096;
    void setDiscoveryPayload(const ndn::Buffer& payload);
    bool hasDiscoveryPayload() const;
    const ndn::Buffer& getDiscoveryPayload() const;
    // FirstResponding = 0, RandomSelection = 1, AllSelected = 2.
    void setStrategy(size_t strategy);
    void setRequestMode(size_t requestMode);
    void setTargetProvider(const ndn::Name& targetProvider);
    void setPolicyEpoch(size_t policyEpoch);
    void setControllerVersion(const ControllerVersion& version);
    void setUserEncryptionCertificate(
      const EncryptionCertificateAdvertisement& advertisement);
    void setUserSecurityProfile(const ndn::Name& exactName,
      std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement = {});
    bool hasUserSecurityProfile() const;
    const ndn::Name& getUserSecurityProfile() const;
    void resolveUserSecurityProfile(
      std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement);
    void setDeploymentIntent(const DeploymentIntent& intent);
    void setRequestCapabilities(const RequestCapabilities& capabilities);
    void setEncryptedRequestInput(const EncryptedRequestInput& input);
    void setRequestSecurityBinding(const ndn::Block& binding);
    void setStreamRequestOptions(const StreamRequestOptions& options);
    void clearStreamRequestOptions();
    void setConversationContinuation(
      const ConversationContinuationOptions& continuation);
    void clearConversationContinuation();
    bool hasDeploymentIntent() const;
    bool hasRequestCapabilities() const;
    bool requiresInputManifest() const;
    bool requiresResponseManifest() const;
    bool hasEncryptedRequestInput() const;
    bool hasRequestSecurityBinding() const;
    bool hasUserEncryptionCertificate() const;
    bool hasStreamRequestOptions() const;
    bool hasConversationContinuation() const;
    const DeploymentIntent& getDeploymentIntent() const;
    const RequestCapabilities& getRequestCapabilities() const;
    std::string getPublicRequestId() const;
    const EncryptedRequestInput& getEncryptedRequestInput() const;
    const ndn::Block& getRequestSecurityBinding() const;
    const EncryptionCertificateAdvertisement& getUserEncryptionCertificate() const;
    const StreamRequestOptions& getStreamRequestOptions() const;
    const ConversationContinuationOptions& getConversationContinuation() const;
    const std::map<std::string, std::string>& getTokens() const;
    const std::string& getUserToken() const;
    const std::string& getProviderToken() const;
    ndn::Buffer getPayload() const;
    const ndn::Block& getPayloadBlock() const;
    size_t getPayloadSize() const;
    size_t getStrategy() const;
    size_t getRequestMode() const;
    const ndn::Name& getTargetProvider() const;
    size_t getPolicyEpoch() const;
    bool hasControllerVersion() const;
    const ControllerVersion& getControllerVersion() const;
    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;


    /** Explicit v3 boundary. Legacy WireDecode never selects a format from inner fields. */
    ndn::Block wireEncodeV3() const;
    bool wireDecodeV3(const ndn::Block& block);
    bool hasPayload() const { return payloadBlock_ != nullptr; }
    void setExternalPayload(const ExternalPayload& value) { m_external = value; }
    const std::optional<ExternalPayload>& getExternalPayload() const { return m_external; }
    bool isInvocationV3() const { return m_invocationV3; }
    bool usesExclusiveAck() const
    {
      return isInvocationV3() && getRequestMode() == tlv::NormalRequest &&
             hasRequestCapabilities() &&
             getRequestCapabilities().hasField(RequestCapabilities::EXCLUSIVE_ACK_FIELD) &&
             getRequestCapabilities().getField(RequestCapabilities::EXCLUSIVE_ACK_FIELD) == "required";
    }
    void clearPayload() { payloadBlock_.reset(); payloadSize_ = 0; }

private:
    friend class ServiceUser;
    friend class ServiceProvider;
    RequestMessage forParticipation() const;
    std::shared_ptr<const ndn::Buffer> m_localAckMetaData;
    uint64_t m_executionAttempt = 1;
    bool m_invocationV3 = false;
    // Preparation hint local to this request. Never copied to the wire.
    std::optional<size_t> m_inlineInputLimit;
    std::optional<ExternalPayload> m_external;
    std::map<std::string, std::string> tokens_;
    std::string userToken_;
    std::string providerToken_;
    std::shared_ptr<const ndn::Block> payloadBlock_;
    size_t payloadSize_ = 0;
    std::optional<ndn::Buffer> m_discoveryPayload;
    size_t strategy_ = tlv::FirstResponding;
    size_t requestMode_ = tlv::NormalRequest;
    ndn::Name targetProvider_;
    size_t policyEpoch_ = 0;
    std::optional<ControllerVersion> controllerVersion_;
    std::optional<EncryptionCertificateAdvertisement> userEncryptionCertificate_;
    std::optional<SecurityProfileReference> userSecurityProfile_;
    std::optional<DeploymentIntent> deploymentIntent_;
    std::optional<RequestCapabilities> requestCapabilities_;
    std::optional<EncryptedRequestInput> encryptedRequestInput_;
    std::optional<ndn::Block> requestSecurityBinding_;
    std::optional<StreamRequestOptions> streamRequestOptions_;
    std::optional<ConversationContinuationOptions> conversationContinuation_;
    mutable std::shared_ptr<const ndn::Block> m_wire;
};

class ResponseMessage : public AbstractMessage {
public:
    ResponseMessage();
    ResponseMessage(const ResponseMessage& other);
    ResponseMessage& operator=(const ResponseMessage& other);

    void setStatus(bool status);
    void setErrorInfo(const std::string& errorInfo);
    void setTokens(const std::map<std::string, std::string>& tokens);
    void setProviderSecurityProfile(const ndn::Name& exactName);
    bool hasProviderSecurityProfile() const;
    bool hasResolvedProviderSecurityProfile() const;
    const ndn::Name& getProviderSecurityProfile() const;
    void resolveProviderSecurityProfile(
        std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement,
        const std::map<std::string, std::string>& stableTokens);
    void setUserToken(const std::string& userToken);
    void setPayload(ndn::Buffer& payload, size_t size);
    void setPayload(ndn::Buffer&& payload);
    void setPayloadBlock(const ndn::Block& payloadBlock);
    void setPolicyEpoch(size_t policyEpoch);
    void setControllerVersion(const ControllerVersion& version);
    void setAeadEnvelope(const ndn::Block& envelope);
    void setAuthenticatedTransportEvidence(const std::string& dataName,
                                           const std::string& signerCertificate,
                                           const std::string& wireDigest,
                                           std::string providerIdentity = {});
    void setStreamCompletion(const StreamCompletion& completion);
    void clearStreamCompletion();
    bool getStatus() const;
    const std::string& getErrorInfo() const;
    const std::map<std::string, std::string>& getTokens() const;
    const std::string& getUserToken() const;
    ndn::Buffer getPayload() const;
    const ndn::Block& getPayloadBlock() const;
    size_t getPayloadSize() const;
    size_t getPolicyEpoch() const;
    bool hasControllerVersion() const;
    bool hasAeadEnvelope() const;
    void clearAeadEnvelope();
    const ControllerVersion& getControllerVersion() const;
    const ndn::Block& getAeadEnvelope() const;
    const std::string& getDataName() const;
    const std::string& getSignerCertificate() const;
    const std::string& getWireDigest() const;
    const std::string& getProviderIdentity() const;
    bool hasStreamCompletion() const;
    const StreamCompletion& getStreamCompletion() const;
    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;


    /** Explicit v3 boundary. Legacy WireDecode never selects a format from inner fields. */
    ndn::Block wireEncodeV3() const;
    bool wireDecodeV3(const ndn::Block& block);
    bool hasPayload() const { return payloadBlock_ != nullptr; }
    void clearPayload() { payloadBlock_.reset(); payloadSize_ = 0; }
    void clearExternalPayload() { m_external.reset(); }
    void setExternalPayload(const ExternalPayload& value) { m_external = value; }
    const std::optional<ExternalPayload>& getExternalPayload() const { return m_external; }
    void setAttempt(uint64_t attempt) { m_attempt = attempt; }
    uint64_t getAttempt() const { return m_attempt; }
    void setIssuer(uint64_t boot, uint64_t generation)
    {
      m_boot = boot;
      m_generation = generation;
    }
    uint64_t getProviderBootEpoch() const { return m_boot; }
    uint64_t getRegistrationGeneration() const { return m_generation; }
    void setProviderTokenBatch(const ProviderTokenBatch& batch) { m_batch = batch; }
    const std::optional<ProviderTokenBatch>& getProviderTokenBatch() const { return m_batch; }
    void clearProviderTokenBatch() { m_batch.reset(); }
    // Local evidence only. Never encode it or deliver the credentials to the application.
    size_t getValidatedBatchCount() const { return m_validatedBatchCount; }
    std::optional<uint64_t> getValidatedBatchExpiryMs() const { return m_validatedBatchExpiry; }

private:
    friend class ServiceUser;
    size_t m_validatedBatchCount = 0;
    std::optional<uint64_t> m_validatedBatchExpiry;
    std::optional<ExternalPayload> m_external;
    uint64_t m_attempt = 1;
    uint64_t m_boot = 0;
    uint64_t m_generation = 0;
    std::optional<ProviderTokenBatch> m_batch;
    bool status_ = false;
    std::string errorInfo_;
    std::map<std::string, std::string> tokens_;
    std::string userToken_;
    std::shared_ptr<const ndn::Block> payloadBlock_;
    size_t payloadSize_ = 0;
    size_t policyEpoch_ = 0;
    std::optional<ControllerVersion> controllerVersion_;
    std::optional<ndn::Block> aeadEnvelope_;
    // Local metadata from the authenticated SVS Data packet. These fields are
    // deliberately excluded from ResponseMessage wire encoding.
    std::string dataName_;
    std::string signerCertificate_;
    std::string wireDigest_;
    std::string providerIdentity_;
    std::optional<StreamCompletion> streamCompletion_;
    std::optional<SecurityProfileReference> providerSecurityProfile_;
    std::shared_ptr<const std::map<std::string, std::string>> resolvedTokens_;
    mutable std::shared_ptr<const ndn::Block> m_wire;
};

class RequestAckMessage : public AbstractMessage {
public:
    RequestAckMessage();
    RequestAckMessage(const RequestAckMessage& other);
    RequestAckMessage& operator=(const RequestAckMessage& other);

    void setStatus(bool status);
    void setMessage(const std::string& message);
    void setUserToken(const std::string& userToken);
    void setProviderToken(const std::string& providerToken);
    void setPayload(ndn::Buffer& payload, size_t size);
    void setPayloadBlock(const ndn::Block& payloadBlock);
    void setPolicyEpoch(size_t policyEpoch);
    void setControllerVersion(const ControllerVersion& version);
    void setProviderEncryptionCertificate(
      const EncryptionCertificateAdvertisement& advertisement);
    void setProviderSecurityProfile(const ndn::Name& exactName,
      std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement = {});
    bool hasProviderSecurityProfile() const;
    const ndn::Name& getProviderSecurityProfile() const;
    void resolveProviderSecurityProfile(
      std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement);
    void resolveSelectionInputKeyOffer(const SelectionInputKeyOffer& offer);
    void setProviderCapabilityOffer(const ProviderCapabilityOffer& offer);
    void clearProviderCapabilityOffer();
    void setSelectionInputKeyOffer(const SelectionInputKeyOffer& offer);
    void setReservationLease(const ReservationLease& lease);
    bool hasProviderCapabilityOffer() const;
    bool hasSelectionInputKeyOffer() const;
    bool hasReservationLease() const;
    bool hasProviderEncryptionCertificate() const;
    const ProviderCapabilityOffer& getProviderCapabilityOffer() const;
    const SelectionInputKeyOffer& getSelectionInputKeyOffer() const;
    const ReservationLease& getReservationLease() const;
    const EncryptionCertificateAdvertisement& getProviderEncryptionCertificate() const;
    bool getStatus() const;
    const std::string& getMessage() const;
    const std::string& getUserToken() const;
    const std::string& getProviderToken() const;
    ndn::Buffer getPayload() const;
    const ndn::Block& getPayloadBlock() const;
    size_t getPayloadSize() const;
    size_t getPolicyEpoch() const;
    bool hasControllerVersion() const;
    const ControllerVersion& getControllerVersion() const;
    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;


    /** Explicit v3 boundary. Legacy WireDecode never selects a format from inner fields. */
    ndn::Block wireEncodeV3() const;
    bool wireDecodeV3(const ndn::Block& block);
    bool hasPayload() const { return payloadBlock_ != nullptr; }
    void setAckMetaData(const ndn::Buffer& data);
    ndn::Buffer getAckMetaData() const { return getPayload(); }

private:
    bool status_ = false;
    std::string message_;
    std::string userToken_;
    std::string providerToken_;
    std::shared_ptr<const ndn::Block> payloadBlock_;
    size_t payloadSize_ = 0;
    size_t policyEpoch_ = 0;
    std::optional<ControllerVersion> controllerVersion_;
    std::optional<EncryptionCertificateAdvertisement> providerEncryptionCertificate_;
    std::optional<SecurityProfileReference> providerSecurityProfile_;
    std::shared_ptr<const SelectionInputKeyOffer> resolvedSelectionInputKeyOffer_;
    std::optional<ProviderCapabilityOffer> providerCapabilityOffer_;
    std::optional<SelectionInputKeyOffer> selectionInputKeyOffer_;
    std::optional<ReservationLease> reservationLease_;
    mutable std::shared_ptr<const ndn::Block> m_wire;
};

/** Encode multiple generic collaboration assignments for one provider.
 *
 * Core preserves item order and byte identity but never interprets an item.
 * A single assignment remains its original bytes for wire compatibility.
 */
ndn::Buffer
encodeOpaqueAssignmentSet(const std::vector<ndn::Buffer>& assignments);

/** Decode a Core assignment set; a non-container is one opaque item. */
std::vector<ndn::Buffer>
decodeOpaqueAssignmentSet(const ndn::Buffer& payload);

/** Framework-owned metadata around one application-owned opaque assignment.
 *
 * The envelope keeps role/authorization and optional provisioning metadata
 * separate from the application bytes. Decoding returns false for legacy
 * semicolon assignments and arbitrary opaque payloads.
 */
struct CollaborationAssignmentEnvelope
{
    std::string role;
    ndn::Name assignedArtifact;
    // Content-addressed Data name for the assignment-bound canonical root.
    // This is framework metadata and must survive opaque V3 payloads.
    ndn::Name artifactDataName;
    bool requiresProvisioning = false;
    uint64_t provisioningTimeoutMs = 0;
    std::map<std::string, ndn::Buffer> scopeKeys;
    // Encrypted large-Data names from which Providers fetch request-scoped
    // keys when the assignment does not carry the raw key material.
    std::map<std::string, ndn::Name> scopeKeyDataNames;
    ndn::Buffer opaquePayload;
};

ndn::Buffer
encodeCollaborationAssignmentEnvelope(
    const CollaborationAssignmentEnvelope& assignment);

bool
decodeCollaborationAssignmentEnvelope(
    const ndn::Buffer& payload,
    CollaborationAssignmentEnvelope& assignment);

struct SelectionProviderEntry
{
    ndn::Name providerName;
    std::string providerTokenHash;
    ndn::Buffer assignmentPayload;
};

class ServiceSelectionMessage : public AbstractMessage {
public:
    ServiceSelectionMessage();
    ServiceSelectionMessage(const ServiceSelectionMessage& other);
    ServiceSelectionMessage& operator=(const ServiceSelectionMessage& other);

    void setRequestIDs(const std::vector<std::string>& requestIDs);
    void setProviderToken(const std::string& providerToken);
    void setAssignmentPayload(const ndn::Buffer& payload);
    void setCollaborationDataflowMetadata(const CollaborationDataflowMetadataV1& metadata);
    bool hasCollaborationDataflowMetadata() const;
    const CollaborationDataflowMetadataV1& getCollaborationDataflowMetadata() const;
    void setPolicyEpoch(size_t policyEpoch);
    void setControllerVersion(const ControllerVersion& version);
    void setAttempt(uint64_t attempt);
    /** V3 release only. No input or execution assignment may accompany it. */
    void setNotSelected() { m_notSelected = true; }
    bool isNotSelected() const { return m_notSelected; }
    void addProviderEntry(const SelectionProviderEntry& entry);
    void setDeploymentPlan(const DeploymentPlan& plan);
    void setSelectionDecision(const SelectionDecision& decision);
    void setSelectionInputKeyGrant(const SelectionInputKeyGrant& grant);
    void setSelectionKeyEnvelope(const ndn::Block& envelope);
    void clearSelectionKeyEnvelope();
    void setCompactKeyEnvelopeMode(bool enabled);
    bool hasCompactKeyEnvelopeMode() const;
    void setOptionalInlineSignedInput(bool enabled);
    bool hasOptionalInlineSignedInput() const;
    void setInlineSignedInputData(const ndn::Block& data);
    bool hasInlineSignedInputData() const;
    const ndn::Block& getInlineSignedInputData() const;
    // Remove the circular Data bytes while retaining the authenticated mode.
    void clearInlineSignedInputData();
    /** Set the provider-specific streamed event-key grant. The block must
     * contain exactly one HybridMessageEnvelope and is emitted only in the
     * selected Provider's Selection projection. */
    void setStreamEventKeyGrant(const ndn::Block& grant);
    void setRecipientEncryptedAssignment(const RecipientEncryptedAssignment& assignment);
    bool hasDeploymentPlan() const;
    bool hasSelectionDecision() const;
    bool hasSelectionInputKeyGrant() const;
    bool hasSelectionKeyEnvelope() const;
    bool hasStreamEventKeyGrant() const;
    bool hasRecipientEncryptedAssignment() const;
    const DeploymentPlan& getDeploymentPlan() const;
    const SelectionDecision& getSelectionDecision() const;
    const SelectionInputKeyGrant& getSelectionInputKeyGrant() const;
    const ndn::Block& getSelectionKeyEnvelope() const;
    const ndn::Block& getStreamEventKeyGrant() const;
    const RecipientEncryptedAssignment& getRecipientEncryptedAssignment() const;
    const std::vector<std::string>& getRequestIDs() const;
    const std::string& getProviderToken() const;
    const ndn::Buffer& getAssignmentPayload() const;
    size_t getPolicyEpoch() const;
    bool hasControllerVersion() const;
    const ControllerVersion& getControllerVersion() const;
    uint64_t getAttempt() const;
    const std::vector<SelectionProviderEntry>& getProviderEntries() const;
    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;


    /** Explicit v3 boundary. Legacy WireDecode never selects a format from inner fields. */
    ndn::Block wireEncodeV3() const;
    bool wireDecodeV3(const ndn::Block& block);
    void setExternalPayload(const ExternalPayload& value) { m_external = value; }
    const std::optional<ExternalPayload>& getExternalPayload() const { return m_external; }
    void setInput(const ndn::Buffer& input) { m_input = input; }
    const std::optional<ndn::Buffer>& getInput() const { return m_input; }

private:
    std::optional<ExternalPayload> m_external;
    std::optional<ndn::Buffer> m_input;
    std::vector<std::string> requestIDs_;
    std::string providerToken_;
    ndn::Buffer assignmentPayload_;
    size_t policyEpoch_ = 0;
    std::optional<ControllerVersion> controllerVersion_;
    uint64_t attempt_ = 1;
    bool m_notSelected = false;
    std::vector<SelectionProviderEntry> providerEntries_;
    std::optional<DeploymentPlan> deploymentPlan_;
    std::optional<SelectionDecision> selectionDecision_;
    std::optional<SelectionInputKeyGrant> selectionInputKeyGrant_;
    std::optional<ndn::Block> selectionKeyEnvelope_;
    bool compactKeyEnvelopeMode_ = false;
    bool optionalInlineSignedInput_ = false;
    std::shared_ptr<const ndn::Block> inlineSignedInputData_;
    std::optional<ndn::Block> streamEventKeyGrant_;
    std::optional<RecipientEncryptedAssignment> recipientEncryptedAssignment_;
    std::optional<CollaborationDataflowMetadataV1> collaborationDataflowMetadata_;
    mutable ndn::Block m_wire;
};

class CollaborationDataMessage : public AbstractMessage {
public:
    CollaborationDataMessage();

    void setKeyScope(const std::string& keyScope);
    void setTopic(const ndn::Name& topic);
    void setProducerRole(const std::string& role);
    void setSequence(uint64_t sequence);
    void setPayload(const ndn::Buffer& payload);

    const std::string& getKeyScope() const;
    const ndn::Name& getTopic() const;
    const std::string& getProducerRole() const;
    uint64_t getSequence() const;
    const ndn::Buffer& getPayload() const;

    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;

private:
    std::string keyScope_;
    ndn::Name topic_;
    std::string producerRole_;
    uint64_t sequence_ = 0;
    ndn::Buffer payload_;
    mutable ndn::Block m_wire;
};

class HybridMessageEnvelope : public AbstractMessage {
public:
    HybridMessageEnvelope();

    void setVersion(size_t version);
    void setAlgorithm(const std::string& algorithm);
    void setKeyId(const std::string& keyId);
    void setEpochId(const std::string& epochId);
    void setMessageType(const std::string& messageType);
    void setNonce(const ndn::Buffer& nonce);
    void setCipherText(const ndn::Buffer& cipherText);
    void setCipherText(ndn::Buffer&& cipherText);
    void setAuthTag(const ndn::Buffer& authTag);
    void setWrappedMessageKey(const ndn::Buffer& wrappedMessageKey);

    size_t getVersion() const;
    const std::string& getAlgorithm() const;
    const std::string& getKeyId() const;
    const std::string& getEpochId() const;
    const std::string& getMessageType() const;
    const ndn::Buffer& getNonce() const;
    const ndn::Buffer& getCipherText() const;
    const ndn::Buffer& getAuthTag() const;
    const ndn::Buffer& getWrappedMessageKey() const;
    bool hasWrappedMessageKey() const;

    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;

    bool wireDecodeV3(const ndn::Block& block);

private:
    bool decodeEnvelope(const ndn::Block& block, bool requireV3);
    // Version 2 keeps the public semantic fields but uses compact numeric and
    // binary encodings on the wire. Version 1 remains decodable for old
    // applications and is still available through setVersion(1).
    size_t version_ = 2;
    std::string algorithm_ = "AES-256-GCM";
    std::string keyId_;
    std::string epochId_;
    std::string messageType_;
    ndn::Buffer nonce_;
    ndn::Buffer cipherText_;
    ndn::Buffer authTag_;
    ndn::Buffer wrappedMessageKey_;
    mutable ndn::Block m_wire;
};

class PermissionEntry : public AbstractMessage {
public:
    PermissionEntry();

    void setProviderName(const std::string& providerName);
    void setServiceName(const std::string& serviceName);
    void setToken(const std::string& token);
    void setTtl(size_t ttl);
    void setVersion(size_t version);

    const std::string& getProviderName() const;
    const std::string& getServiceName() const;
    const std::string& getToken() const;
    size_t getTtl() const;
    size_t getVersion() const;
    std::string toString() const;

    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;

private:
    std::string providerName_;
    std::string serviceName_;
    std::string token_;
    size_t ttl_ = 0;
    size_t version_ = 1;
    mutable ndn::Block m_wire;
};

class PermissionResponse : public AbstractMessage {
public:
    PermissionResponse();

    void setTargetIdentity(const std::string& targetIdentity);
    void setPermissionKind(size_t permissionKind);
    void setPolicyEpoch(size_t policyEpoch);
    void setControllerVersion(const ControllerVersion& version);
    void setEntries(const std::vector<PermissionEntry>& entries);
    void addEntry(const PermissionEntry& entry);

    const std::string& getTargetIdentity() const;
    size_t getPermissionKind() const;
    size_t getPolicyEpoch() const;
    bool hasControllerVersion() const;
    const ControllerVersion& getControllerVersion() const;
    const std::vector<PermissionEntry>& getEntries() const;
    std::string toString() const;

    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;

private:
    std::string targetIdentity_;
    size_t permissionKind_ = tlv::UserPermission;
    size_t policyEpoch_ = 1;
    std::optional<ControllerVersion> controllerVersion_;
    std::vector<PermissionEntry> entries_;
    mutable ndn::Block m_wire;
};

class PolicyManifest : public AbstractMessage {
public:
    PolicyManifest();

    void setPolicyEpoch(size_t policyEpoch);
    void setControllerVersion(const ControllerVersion& version);
    void setValidFromMs(uint64_t validFromMs);
    void setGracePeriodMs(uint64_t gracePeriodMs);
    void setRequiredKeyEpoch(size_t requiredKeyEpoch);

    size_t getPolicyEpoch() const;
    bool hasControllerVersion() const;
    const ControllerVersion& getControllerVersion() const;
    uint64_t getValidFromMs() const;
    uint64_t getGracePeriodMs() const;
    size_t getRequiredKeyEpoch() const;
    std::string toString() const;

    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;

private:
    size_t policyEpoch_ = 1;
    std::optional<ControllerVersion> controllerVersion_;
    uint64_t validFromMs_ = 0;
    uint64_t gracePeriodMs_ = 0;
    size_t requiredKeyEpoch_ = 1;
    mutable ndn::Block m_wire;
};

// Used only for PermissionResponse encryption.
// This is not NAC-ABE and must not be used for NDNSF service message encryption.
// Intended algorithm: RSA-wrapped AES-CBC.
class EncryptedPermissionResponse : public AbstractMessage {
public:
    EncryptedPermissionResponse();

    void setRecipientCertName(const std::string& recipientCertName);
    void setAlgorithm(const std::string& algorithm);
    void setEncryptedAesKey(const ndn::Buffer& encryptedAesKey);
    void setIv(const ndn::Buffer& iv);
    void setCipherText(const ndn::Buffer& cipherText);

    const std::string& getRecipientCertName() const;
    const std::string& getAlgorithm() const;
    const ndn::Buffer& getEncryptedAesKey() const;
    const ndn::Buffer& getIv() const;
    const ndn::Buffer& getCipherText() const;
    std::string toString() const;

    void Clear() override;
    ndn::Block WireEncode() const override;
    bool WireDecode(const ndn::Block& block) override;

private:
    std::string recipientCertName_;
    std::string algorithm_;
    ndn::Buffer encryptedAesKey_;
    ndn::Buffer iv_;
    ndn::Buffer cipherText_;
    mutable ndn::Block m_wire;
};

} // namespace ndn_service_framework

#endif // NDN_SERVICE_FRAMEWORK_MESSAGES_HPP
