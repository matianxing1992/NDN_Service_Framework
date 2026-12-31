#include "NDNSFMessages.hpp"
#include "HybridMessageCrypto.hpp"
#include "ProducerDataNaming.hpp"

#include <algorithm>
#include <cctype>
#include <iomanip>
#include <ndn-cxx/security/certificate.hpp>
#include <openssl/sha.h>
#include <sstream>
#include <utility>

namespace ndn_service_framework {

std::optional<ndn::Name>
detail::matchResponseProviderIdentity(
    const ndn::Name& responseProvider,
    const ndn::Name& keyLocatorCertificateName)
{
    if (responseProvider.empty() || keyLocatorCertificateName.empty()) {
        return std::nullopt;
    }
    try {
        auto signerIdentity =
            ndn::security::extractIdentityFromCertName(keyLocatorCertificateName);
        if (signerIdentity != responseProvider) {
            return std::nullopt;
        }
        return signerIdentity;
    }
    catch (const std::exception&) {
        return std::nullopt;
    }
}

namespace {

constexpr size_t MAX_COLLABORATION_SCOPE_KEY_SET_BYTES = 128 * 1024;

std::string
hexEncodeBytes(const uint8_t* bytes, size_t size)
{
    std::ostringstream os;
    os << std::hex << std::setfill('0');
    for (size_t i = 0; i < size; ++i) {
        os << std::setw(2) << static_cast<unsigned>(bytes[i]);
    }
    return os.str();
}

bool
decodeFixedHex(const std::string& text, size_t expectedBytes, ndn::Buffer& result)
{
    if (text.size() != expectedBytes * 2) {
        return false;
    }
    result.resize(expectedBytes);
    for (size_t i = 0; i < expectedBytes; ++i) {
        const auto hi = std::tolower(static_cast<unsigned char>(text[i * 2]));
        const auto lo = std::tolower(static_cast<unsigned char>(text[i * 2 + 1]));
        auto value = [] (unsigned char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            return -1;
        };
        const int high = value(hi);
        const int low = value(lo);
        if (high < 0 || low < 0) {
            result.clear();
            return false;
        }
        result[i] = static_cast<uint8_t>((high << 4) | low);
    }
    return true;
}

uint64_t
hybridAlgorithmCode(const std::string& algorithm)
{
    return algorithm == "AES-256-GCM" ? 1 : 0;
}

std::string
hybridAlgorithmFromCode(uint64_t code)
{
    return code == 1 ? "AES-256-GCM" : std::string();
}

uint64_t
hybridMessageTypeCode(const std::string& messageType)
{
    if (messageType == "REQUEST") return 1;
    if (messageType == "ACK") return 2;
    if (messageType == "RESPONSE") return 3;
    if (messageType == "SELECTION") return 4;
    return 0;
}

std::string
hybridMessageTypeFromCode(uint64_t code)
{
    switch (code) {
    case 1: return "REQUEST";
    case 2: return "ACK";
    case 3: return "RESPONSE";
    case 4: return "SELECTION";
    default: return {};
    }
}

ndn::Block
makePayloadBlock(const uint8_t* payload, size_t size)
{
    if (size == 0) {
        ndn::Block block(tlv::PayloadType);
        block.encode();
        return block;
    }
    auto block = ndn::makeBinaryBlock(tlv::PayloadType, payload, payload + size);
    block.encode();
    return block;
}

std::shared_ptr<const ndn::Block>
makePayloadBlockPtr(const uint8_t* payload, size_t size)
{
    return std::make_shared<const ndn::Block>(makePayloadBlock(payload, size));
}

ndn::Block
makePayloadBlockFromBuffer(const ndn::Buffer& payload, size_t size)
{
    const auto boundedSize = std::min(size, payload.size());
    return makePayloadBlock(payload.data(), boundedSize);
}

std::shared_ptr<const ndn::Block>
clonePayloadBlock(const ndn::Block& payloadBlock)
{
    if (!payloadBlock.isValid()) {
        return makePayloadBlockPtr(nullptr, 0);
    }
    if (payloadBlock.type() != tlv::PayloadType) {
        throw std::invalid_argument("message payload block has unexpected TLV type");
    }
    return makePayloadBlockPtr(payloadBlock.value(), payloadBlock.value_size());
}

ndn::Block
cloneOpaqueContainer(const ndn::Block& block, uint32_t expectedType)
{
    if (!block.isValid() || block.type() != expectedType || block.size() > 65536) {
        throw std::invalid_argument("message confidentiality block has unexpected type or size");
    }
    const auto wire = ndn::span<const uint8_t>(block.data(), block.size());
    auto [ok, decoded] = ndn::Block::fromBuffer(wire);
    if (!ok || decoded.type() != expectedType || decoded.size() != block.size()) {
        throw std::invalid_argument("message confidentiality block is not canonical wire");
    }
    return decoded;
}

const ndn::Block&
emptyPayloadBlock()
{
    static const auto payloadBlock = makePayloadBlockPtr(nullptr, 0);
    return *payloadBlock;
}

const ndn::Block&
payloadBlockOrEmpty(const std::shared_ptr<const ndn::Block>& payloadBlock)
{
    return payloadBlock ? *payloadBlock : emptyPayloadBlock();
}

ndn::Buffer
payloadValueAsBuffer(const std::shared_ptr<const ndn::Block>& payloadBlock)
{
    if (!payloadBlock || !payloadBlock->isValid()) {
        return {};
    }
    return ndn::Buffer(payloadBlock->value(), payloadBlock->value_size());
}

} // namespace

DeploymentControlMessage::DeploymentControlMessage(uint32_t messageType)
  : messageType_(messageType)
{
}

void DeploymentControlMessage::setVersion(uint64_t version)
{
    version_ = version;
    wire_.reset();
}

uint64_t DeploymentControlMessage::getVersion() const { return version_; }

void DeploymentControlMessage::setField(const std::string& name, const std::string& value)
{
    if (name.empty() || name.size() > MAX_FIELD_NAME || value.size() > MAX_FIELD_VALUE) {
        throw std::invalid_argument("deployment control field exceeds bounds");
    }
    if (!hasField(name) && fields_.size() >= MAX_FIELDS) {
        throw std::invalid_argument("too many deployment control fields");
    }
    fields_[name] = value;
    wire_.reset();
}

bool DeploymentControlMessage::hasField(const std::string& name) const
{
    return fields_.find(name) != fields_.end();
}

const std::string& DeploymentControlMessage::getField(const std::string& name) const
{
    const auto it = fields_.find(name);
    if (it == fields_.end()) {
        throw std::out_of_range("missing deployment control field: " + name);
    }
    return it->second;
}

const std::map<std::string, std::string>& DeploymentControlMessage::getFields() const
{
    return fields_;
}

uint32_t DeploymentControlMessage::getMessageType() const { return messageType_; }

void DeploymentControlMessage::Clear()
{
    version_ = VERSION;
    fields_.clear();
    wire_.reset();
}

ndn::Block DeploymentControlMessage::WireEncode() const
{
    if (version_ != VERSION) {
        throw std::invalid_argument("unsupported deployment control version");
    }
    ndn::Block block(messageType_);
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::VersionType, version_));
    for (const auto& [name, value] : fields_) {
        ndn::Block field(tlv::DeploymentControlFieldType);
        field.push_back(ndn::makeStringBlock(tlv::DeploymentControlFieldNameType, name));
        field.push_back(ndn::makeBinaryBlock(tlv::DeploymentControlFieldValueType,
                                             reinterpret_cast<const uint8_t*>(value.data()),
                                             reinterpret_cast<const uint8_t*>(value.data()) + value.size()));
        field.encode();
        block.push_back(field);
    }
    block.encode();
    if (block.size() > MAX_WIRE_SIZE) {
        throw std::invalid_argument("deployment control message exceeds wire bound");
    }
    wire_ = block;
    return wire_;
}

bool DeploymentControlMessage::WireDecode(const ndn::Block& block)
{
    try {
        const ndn::Block* payload = &block;
        if (block.type() == ndn::tlv::Content || block.type() == ndn::tlv::ApplicationParameters) {
            // Standard NDN carriers contain exactly one bounded business TLV.
            // Do not accept sibling/trailing values or nested carrier blocks.
            if (block.value_size() > MAX_WIRE_SIZE) return false;
            block.parse();
            if (block.elements().size() != 1) return false;
            payload = &block.elements().front();
        }
        if (payload->type() != messageType_ || payload->size() > MAX_WIRE_SIZE) return false;
        payload->parse();
        const auto& elements = payload->elements();
        if (elements.empty() || elements.front().type() != tlv::VersionType ||
            elements.size() - 1 > MAX_FIELDS) return false;
        DeploymentControlMessage decoded(messageType_);
        decoded.version_ = ndn::readNonNegativeInteger(elements.front());
        if (decoded.version_ != VERSION) return false;
        std::string previousName;
        for (size_t i = 1; i < elements.size(); ++i) {
            const auto& item = elements[i];
            if (item.type() != tlv::DeploymentControlFieldType) return false;
            item.parse();
            if (item.elements().size() != 2 ||
                item.elements()[0].type() != tlv::DeploymentControlFieldNameType ||
                item.elements()[1].type() != tlv::DeploymentControlFieldValueType) return false;
            const auto name = ndn::readString(item.elements()[0]);
            const auto& valueBlock = item.elements()[1];
            if (name.empty() || name.size() > MAX_FIELD_NAME ||
                valueBlock.value_size() > MAX_FIELD_VALUE ||
                (!previousName.empty() && name <= previousName)) return false;
            decoded.fields_.emplace(name, std::string(
                reinterpret_cast<const char*>(valueBlock.value()), valueBlock.value_size()));
            previousName = name;
        }
        const auto canonical = decoded.WireEncode();
        if (canonical.size() != payload->size() ||
            !std::equal(canonical.begin(), canonical.end(), payload->begin())) return false;
        version_ = decoded.version_;
        fields_ = std::move(decoded.fields_);
        wire_ = canonical;
        return true;
    }
    catch (const std::exception&) {
        return false;
    }
}

std::string DeploymentControlMessage::computeDigest() const
{
    const auto wire = WireEncode();
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(&*wire.begin(), wire.size(), digest);
    std::ostringstream os;
    os << std::hex << std::setfill('0');
    for (unsigned char byte : digest) os << std::setw(2) << unsigned(byte);
    return os.str();
}

DeploymentIntent::DeploymentIntent() : DeploymentControlMessage(tlv::DeploymentIntentType) {}
ProviderCapabilityOffer::ProviderCapabilityOffer() : DeploymentControlMessage(tlv::ProviderCapabilityOfferType) {}
DeploymentPlan::DeploymentPlan() : DeploymentControlMessage(tlv::DeploymentPlanType) {}
ProviderReadyMessage::ProviderReadyMessage() : DeploymentControlMessage(tlv::ProviderReadyMessageType) {}
ReadyAcknowledgement::ReadyAcknowledgement() : DeploymentControlMessage(tlv::ReadyAcknowledgementType) {}
ExecutionActivateMessage::ExecutionActivateMessage() : DeploymentControlMessage(tlv::ExecutionActivateMessageType) {}
SecureStatusQuery::SecureStatusQuery() : DeploymentControlMessage(tlv::SecureStatusQueryType) {}
SecureStatusSnapshot::SecureStatusSnapshot() : DeploymentControlMessage(tlv::SecureStatusSnapshotType) {}
RequestCapabilities::RequestCapabilities() : DeploymentControlMessage(tlv::RequestCapabilitiesType) {}
PeerNetworkProbe::PeerNetworkProbe() : DeploymentControlMessage(tlv::PeerNetworkProbeType) {}
PeerNetworkProbeResponse::PeerNetworkProbeResponse() : DeploymentControlMessage(tlv::PeerNetworkProbeResponseType) {}
PeerNetworkGoodputProbe::PeerNetworkGoodputProbe() : DeploymentControlMessage(tlv::PeerNetworkGoodputProbeType) {}
PeerNetworkGoodputProbeResponse::PeerNetworkGoodputProbeResponse() : DeploymentControlMessage(tlv::PeerNetworkGoodputProbeResponseType) {}
EncryptedRequestInput::EncryptedRequestInput() : DeploymentControlMessage(tlv::EncryptedRequestInputType) {}
SelectionInputKeyOffer::SelectionInputKeyOffer() : DeploymentControlMessage(tlv::SelectionInputKeyOfferType) {}
SelectionInputKeyGrant::SelectionInputKeyGrant() : DeploymentControlMessage(tlv::SelectionInputKeyGrantType) {}
ReservationLease::ReservationLease() : DeploymentControlMessage(tlv::ReservationLeaseType) {}
SelectionDecision::SelectionDecision() : DeploymentControlMessage(tlv::SelectionDecisionType) {}
SelectionDecisionReceipt::SelectionDecisionReceipt() : DeploymentControlMessage(tlv::SelectionDecisionReceiptType) {}
RecipientEncryptedAssignment::RecipientEncryptedAssignment() : DeploymentControlMessage(tlv::RecipientEncryptedAssignmentType) {}
StageInputEvidence::StageInputEvidence() : DeploymentControlMessage(tlv::StageInputEvidenceType) {}
StageAbort::StageAbort() : DeploymentControlMessage(tlv::StageAbortType) {}
SelectionDecisionTombstone::SelectionDecisionTombstone() : DeploymentControlMessage(tlv::SelectionDecisionTombstoneType) {}

bool
EncryptionCertificateAdvertisement::isValid(uint64_t nowMs) const
{
    if (certificateName.empty() || certificateDigest.size() != 71 ||
        certificateDigest.compare(0, 7, "sha256:") != 0 ||
        validFromMs == 0 || validUntilMs <= validFromMs ||
        (nowMs != 0 && (nowMs < validFromMs || nowMs >= validUntilMs)) ||
        supportedEnvelopeAlgorithms.empty()) {
        return false;
    }
    for (size_t i = 7; i < certificateDigest.size(); ++i) {
        const auto c = static_cast<unsigned char>(certificateDigest[i]);
        if (!std::isxdigit(c)) return false;
    }
    std::set<std::string> algorithms;
    std::string previousAlgorithm;
    for (const auto& algorithm : supportedEnvelopeAlgorithms) {
        if (algorithm.empty() || algorithm.size() > 64 ||
            (!previousAlgorithm.empty() && algorithm <= previousAlgorithm) ||
            !algorithms.insert(algorithm).second) {
            return false;
        }
        previousAlgorithm = algorithm;
    }
    return true;
}

bool
EncryptionCertificateAdvertisement::supportsAlgorithm(const std::string& algorithm) const
{
    return std::find(supportedEnvelopeAlgorithms.begin(),
                     supportedEnvelopeAlgorithms.end(), algorithm) !=
           supportedEnvelopeAlgorithms.end();
}

void
EncryptionCertificateAdvertisement::Clear()
{
    certificateName.clear();
    certificateDigest.clear();
    validFromMs = 0;
    validUntilMs = 0;
    supportedEnvelopeAlgorithms.clear();
}

ndn::Block
EncryptionCertificateAdvertisement::WireEncode() const
{
    if (!isValid()) {
        throw std::invalid_argument("invalid encryption certificate advertisement");
    }
    ndn::Block block(TYPE);
    block.push_back(ndn::makeStringBlock(tlv::CertificateNameType,
                                         certificateName.toUri()));
    block.push_back(ndn::makeStringBlock(tlv::CertificateDigestType,
                                         certificateDigest));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::CertificateValidFromType,
                                                     validFromMs));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::CertificateValidUntilType,
                                                     validUntilMs));
    for (const auto& algorithm : supportedEnvelopeAlgorithms) {
        block.push_back(ndn::makeStringBlock(tlv::KeyEnvelopeAlgorithmType,
                                             algorithm));
    }
    block.encode();
    return block;
}

bool
EncryptionCertificateAdvertisement::WireDecode(const ndn::Block& block)
{
    Clear();
    if (block.type() != TYPE) return false;
    try {
        block.parse();
        const auto& elements = block.elements();
        if (elements.size() < 5 ||
            elements[0].type() != tlv::CertificateNameType ||
            elements[1].type() != tlv::CertificateDigestType ||
            elements[2].type() != tlv::CertificateValidFromType ||
            elements[3].type() != tlv::CertificateValidUntilType) {
            return false;
        }
        EncryptionCertificateAdvertisement decoded;
        decoded.certificateName = ndn::Name(ndn::readString(elements[0]));
        decoded.certificateDigest = ndn::readString(elements[1]);
        decoded.validFromMs = ndn::readNonNegativeInteger(elements[2]);
        decoded.validUntilMs = ndn::readNonNegativeInteger(elements[3]);
        for (size_t i = 4; i < elements.size(); ++i) {
            if (elements[i].type() != tlv::KeyEnvelopeAlgorithmType) return false;
            decoded.supportedEnvelopeAlgorithms.push_back(ndn::readString(elements[i]));
        }
        if (!decoded.isValid()) return false;
        const auto canonical = decoded.WireEncode();
        if (canonical.size() != block.size() ||
            !std::equal(canonical.begin(), canonical.end(), block.begin())) {
            return false;
        }
        *this = std::move(decoded);
        return true;
    }
    catch (const std::exception&) {
        Clear();
        return false;
    }
}

ndn::Block SecurityProfileReference::wireEncode() const
{
    checkNamingNameSize(name);
    if (name.empty()) throw std::invalid_argument("empty security profile reference");
    ndn::Block block(TYPE);
    block.push_back(name.wireEncode());
    block.encode();
    return block;
}

SecurityProfileReference SecurityProfileReference::wireDecode(const ndn::Block& wire)
{
    if (wire.type() != TYPE) throw std::invalid_argument("wrong profile reference type");
    wire.parse();
    if (wire.elements().size() != 1 || wire.elements()[0].type() != ndn::tlv::Name)
        throw std::invalid_argument("malformed profile reference");
    SecurityProfileReference reference{ndn::Name(wire.elements()[0]), {}};
    if (reference.wireEncode() != wire)
        throw std::invalid_argument("noncanonical profile reference");
    return reference;
}

RequestMessage::RequestMessage() {}

RequestMessage::RequestMessage(const RequestMessage& other)
{
    *this = other;
}

RequestMessage&
RequestMessage::operator=(const RequestMessage& other)
{
    if (this != &other) {
        m_localAckMetaData = other.m_localAckMetaData;
        m_executionAttempt = other.m_executionAttempt;
        m_invocationV3 = other.m_invocationV3;
        m_inlineInputLimit = other.m_inlineInputLimit;
        m_external = other.m_external;
        tokens_ = other.tokens_;
        userToken_ = other.userToken_;
        providerToken_ = other.providerToken_;
        payloadBlock_ = other.payloadBlock_;
        payloadSize_ = other.payloadSize_;
        m_discoveryPayload = other.m_discoveryPayload;
        strategy_ = other.strategy_;
        requestMode_ = other.requestMode_;
        targetProvider_ = other.targetProvider_;
        policyEpoch_ = other.policyEpoch_;
        controllerVersion_ = other.controllerVersion_;
        userEncryptionCertificate_ = other.userEncryptionCertificate_;
        userSecurityProfile_ = other.userSecurityProfile_;
        deploymentIntent_ = other.deploymentIntent_;
        requestCapabilities_ = other.requestCapabilities_;
        encryptedRequestInput_ = other.encryptedRequestInput_;
        if (other.requestSecurityBinding_) {
            requestSecurityBinding_ = cloneOpaqueContainer(
                *other.requestSecurityBinding_, tlv::RequestSecurityBindingType);
        }
        else {
            requestSecurityBinding_.reset();
        }
        streamRequestOptions_ = other.streamRequestOptions_;
        conversationContinuation_ = other.conversationContinuation_;
        m_wire.reset();
    }
    return *this;
}

void RequestMessage::setTokens(const std::map<std::string, std::string>& tokens) {
    tokens_ = tokens;
}

void RequestMessage::setUserToken(const std::string& userToken) {
    userToken_ = userToken;
}

void RequestMessage::setProviderToken(const std::string& providerToken) {
    providerToken_ = providerToken;
}

RequestMessage
RequestMessage::forParticipation() const
{
  RequestMessage view(*this);
  if (m_invocationV3) {
    view.clearPayload();
    view.m_external.reset();
    if (hasDiscoveryPayload()) {
      auto data = getDiscoveryPayload();
      view.setPayload(data, data.size());
    }
  }
  return view;
}

void RequestMessage::setPayload(ndn::Buffer& payload, size_t size) {
    payloadBlock_ = std::make_shared<const ndn::Block>(makePayloadBlockFromBuffer(payload, size));
    payloadSize_ = payloadBlock_->value_size();
}

void RequestMessage::setPayloadBlock(const ndn::Block& payloadBlock) {
    payloadBlock_ = clonePayloadBlock(payloadBlock);
    payloadSize_ = payloadBlock_->value_size();
}

void
RequestMessage::setDiscoveryPayload(const ndn::Buffer& payload)
{
  if (payload.size() > MAX_DISCOVERY_PAYLOAD_SIZE) {
    throw std::invalid_argument("discovery payload exceeds 4096 bytes");
  }
  m_discoveryPayload = payload;
}

bool
RequestMessage::hasDiscoveryPayload() const
{
  return m_discoveryPayload.has_value();
}

const ndn::Buffer&
RequestMessage::getDiscoveryPayload() const
{
  if (!m_discoveryPayload) {
    throw std::logic_error("request has no discovery payload");
  }
  return *m_discoveryPayload;
}

void RequestMessage::setStrategy(size_t strategy) {
    strategy_ = strategy;
}

void RequestMessage::setRequestMode(size_t requestMode) {
    requestMode_ = requestMode;
}

void RequestMessage::setTargetProvider(const ndn::Name& targetProvider) {
    targetProvider_ = targetProvider;
}

void RequestMessage::setPolicyEpoch(size_t policyEpoch) {
    policyEpoch_ = policyEpoch;
}

void RequestMessage::setControllerVersion(const ControllerVersion& version) {
    if (!version.isValid()) throw std::invalid_argument("invalid ControllerVersion");
    controllerVersion_ = version;
    m_wire.reset();
}

void RequestMessage::setUserEncryptionCertificate(
    const EncryptionCertificateAdvertisement& advertisement) {
    if (!advertisement.isValid()) {
        throw std::invalid_argument("invalid user encryption certificate advertisement");
    }
    userEncryptionCertificate_ = advertisement;
    userSecurityProfile_.reset();
    m_wire.reset();
}

void RequestMessage::setUserSecurityProfile(const ndn::Name& name,
    std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement) {
    SecurityProfileReference reference{name, std::move(advertisement)};
    reference.wireEncode();
    if (reference.advertisement && !reference.advertisement->isValid())
        throw std::invalid_argument("invalid resolved User advertisement");
    userSecurityProfile_ = std::move(reference);
    userEncryptionCertificate_.reset();
    m_wire.reset();
}
bool RequestMessage::hasUserSecurityProfile() const { return userSecurityProfile_.has_value(); }
const ndn::Name& RequestMessage::getUserSecurityProfile() const {
    if (!userSecurityProfile_) throw std::logic_error("request has no profile reference");
    return userSecurityProfile_->name;
}
void RequestMessage::resolveUserSecurityProfile(
    std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement) {
    if (!userSecurityProfile_ || !advertisement || !advertisement->isValid())
        throw std::invalid_argument("invalid User profile resolution");
    userSecurityProfile_->advertisement = std::move(advertisement);
}

void RequestMessage::setDeploymentIntent(const DeploymentIntent& intent) {
    if (intent.getVersion() != DeploymentControlMessage::VERSION) {
        throw std::invalid_argument("unsupported deployment intent version");
    }
    deploymentIntent_ = intent;
    m_wire.reset();
}
void RequestMessage::setRequestCapabilities(const RequestCapabilities& capabilities) {
    if (capabilities.hasField(RequestCapabilities::PUBLIC_REQUEST_ID_FIELD))
        (void)makePublicNamingLabelComponent(capabilities.getField(
            RequestCapabilities::PUBLIC_REQUEST_ID_FIELD));
    requestCapabilities_ = capabilities;
    m_wire.reset();
}
void RequestMessage::setEncryptedRequestInput(const EncryptedRequestInput& input) {
    encryptedRequestInput_ = input;
    m_wire.reset();
}
void RequestMessage::setRequestSecurityBinding(const ndn::Block& binding) {
    requestSecurityBinding_ = cloneOpaqueContainer(
        binding, tlv::RequestSecurityBindingType);
    m_wire.reset();
}
void RequestMessage::setStreamRequestOptions(const StreamRequestOptions& options) {
    options.validate();
    streamRequestOptions_ = options;
    m_wire.reset();
}
void RequestMessage::clearStreamRequestOptions() {
    streamRequestOptions_.reset();
    m_wire.reset();
}
void RequestMessage::setConversationContinuation(
    const ConversationContinuationOptions& continuation) {
    continuation.validate();
    conversationContinuation_ = continuation;
    m_wire.reset();
}
void RequestMessage::clearConversationContinuation() {
    conversationContinuation_.reset();
    m_wire.reset();
}
bool RequestMessage::hasDeploymentIntent() const { return deploymentIntent_.has_value(); }
bool RequestMessage::hasRequestCapabilities() const { return requestCapabilities_.has_value(); }
bool RequestMessage::requiresInputManifest() const
{
  const auto field = RequestCapabilities::INPUT_MANIFEST_V1_FIELD;
  return requestCapabilities_ && requestCapabilities_->hasField(field) &&
         requestCapabilities_->getField(field) == "required";
}

bool RequestMessage::requiresResponseManifest() const
{
  const auto field = RequestCapabilities::RESPONSE_MANIFEST_V1_FIELD;
  return requestCapabilities_ && requestCapabilities_->hasField(field) &&
         requestCapabilities_->getField(field) == "required";
}
bool RequestMessage::hasEncryptedRequestInput() const { return encryptedRequestInput_.has_value(); }
bool RequestMessage::hasRequestSecurityBinding() const { return requestSecurityBinding_.has_value(); }
bool RequestMessage::hasUserEncryptionCertificate() const {
    return userEncryptionCertificate_.has_value() ||
        (userSecurityProfile_ && userSecurityProfile_->advertisement);
}
bool RequestMessage::hasStreamRequestOptions() const { return streamRequestOptions_.has_value(); }
bool RequestMessage::hasConversationContinuation() const { return conversationContinuation_.has_value(); }
const DeploymentIntent& RequestMessage::getDeploymentIntent() const {
    if (!deploymentIntent_) throw std::logic_error("request has no deployment intent");
    return *deploymentIntent_;
}
const RequestCapabilities& RequestMessage::getRequestCapabilities() const {
    if (!requestCapabilities_) throw std::logic_error("request has no capabilities");
    return *requestCapabilities_;
}
std::string RequestMessage::getPublicRequestId() const {
    return requestCapabilities_ &&
        requestCapabilities_->hasField(RequestCapabilities::PUBLIC_REQUEST_ID_FIELD)
        ? requestCapabilities_->getField(RequestCapabilities::PUBLIC_REQUEST_ID_FIELD)
        : std::string{};
}
const EncryptedRequestInput& RequestMessage::getEncryptedRequestInput() const {
    if (!encryptedRequestInput_) throw std::logic_error("request has no encrypted input");
    return *encryptedRequestInput_;
}
const ndn::Block& RequestMessage::getRequestSecurityBinding() const {
    if (!requestSecurityBinding_) throw std::logic_error("request has no security binding");
    return *requestSecurityBinding_;
}
const EncryptionCertificateAdvertisement& RequestMessage::getUserEncryptionCertificate() const {
    if (userSecurityProfile_ && userSecurityProfile_->advertisement)
        return *userSecurityProfile_->advertisement;
    if (!userEncryptionCertificate_) {
        throw std::logic_error("request has no user encryption certificate");
    }
    return *userEncryptionCertificate_;
}
const StreamRequestOptions& RequestMessage::getStreamRequestOptions() const {
    if (!streamRequestOptions_) throw std::logic_error("request has no stream options");
    return *streamRequestOptions_;
}
const ConversationContinuationOptions& RequestMessage::getConversationContinuation() const {
    if (!conversationContinuation_) throw std::logic_error("request has no conversation continuation");
    return *conversationContinuation_;
}

const std::map<std::string, std::string>& RequestMessage::getTokens() const {
    return tokens_;
}

const std::string& RequestMessage::getUserToken() const {
    return userToken_;
}

const std::string& RequestMessage::getProviderToken() const {
    return providerToken_;
}

ndn::Buffer RequestMessage::getPayload() const {
    return payloadValueAsBuffer(payloadBlock_);
}

const ndn::Block& RequestMessage::getPayloadBlock() const {
    return payloadBlockOrEmpty(payloadBlock_);
}

size_t RequestMessage::getPayloadSize() const {
    return payloadSize_;
}

size_t RequestMessage::getStrategy() const {
    return strategy_;
}

size_t RequestMessage::getRequestMode() const {
    return requestMode_;
}

const ndn::Name& RequestMessage::getTargetProvider() const {
    return targetProvider_;
}

size_t RequestMessage::getPolicyEpoch() const {
    return policyEpoch_;
}

bool RequestMessage::hasControllerVersion() const { return controllerVersion_.has_value(); }
const ControllerVersion& RequestMessage::getControllerVersion() const {
    if (!controllerVersion_) throw std::logic_error("request has no ControllerVersion");
    return *controllerVersion_;
}

void RequestMessage::Clear() {
    m_localAckMetaData.reset();
    m_executionAttempt = 1;
    m_invocationV3 = false;
    m_inlineInputLimit.reset();
    m_external = {};
    tokens_.clear();
    userToken_.clear();
    providerToken_.clear();
    payloadBlock_.reset();
    payloadSize_ = 0;
    strategy_ = tlv::FirstResponding;
    requestMode_ = tlv::NormalRequest;
    targetProvider_.clear();
    m_wire.reset();
    policyEpoch_ = 0;
    controllerVersion_.reset();
    userEncryptionCertificate_.reset();
    userSecurityProfile_.reset();
    deploymentIntent_.reset();
    requestCapabilities_.reset();
    encryptedRequestInput_.reset();
    requestSecurityBinding_.reset();
    streamRequestOptions_.reset();
    conversationContinuation_.reset();
    m_discoveryPayload.reset();
}

ndn::Block RequestMessage::WireEncode() const {
    if (m_wire && m_wire->hasWire()) {
        m_wire.reset();
    }
    ndn::Block block(tlv::RequestMessageType);
    for (const auto& token : tokens_) {
        block.push_back(ndn::makeStringBlock(tlv::TokenType, token.first + "=" + token.second));
    }
    if (!userToken_.empty()) {
        block.push_back(ndn::makeStringBlock(tlv::UserTokenType, userToken_));
    }
    if (!providerToken_.empty()) {
        block.push_back(ndn::makeStringBlock(tlv::ProviderTokenType, providerToken_));
    }
    // payload
    block.push_back(payloadBlockOrEmpty(payloadBlock_));
    // strategy
    ndn::Block strategyloadBlock = ndn::makeNonNegativeIntegerBlock(tlv::StrategyType, strategy_);
    block.push_back(strategyloadBlock);
    if (requestMode_ != tlv::NormalRequest) {
        block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::RequestModeType, requestMode_));
    }
    if (!targetProvider_.empty()) {
        block.push_back(ndn::makeStringBlock(tlv::ProviderNameType, targetProvider_.toUri()));
    }
    if (policyEpoch_ > 0) {
        block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::VersionType, policyEpoch_));
    }
    if (controllerVersion_) block.push_back(controllerVersion_->wireEncode());
    if (userEncryptionCertificate_) block.push_back(userEncryptionCertificate_->WireEncode());
    if (userSecurityProfile_) block.push_back(userSecurityProfile_->wireEncode());
    if (deploymentIntent_) block.push_back(deploymentIntent_->WireEncode());
    if (requestCapabilities_) block.push_back(requestCapabilities_->WireEncode());
    if (encryptedRequestInput_) block.push_back(encryptedRequestInput_->WireEncode());
    if (requestSecurityBinding_) block.push_back(*requestSecurityBinding_);
    if (streamRequestOptions_) block.push_back(streamRequestOptions_->wireEncode());
    if (conversationContinuation_) block.push_back(conversationContinuation_->wireEncode());
    block.encode();
    m_wire = std::make_shared<const ndn::Block>(block);
    return *m_wire;
}

bool RequestMessage::WireDecode(const ndn::Block& block) {
    Clear(); // 清除已初始化的值

    if (block.type() != tlv::RequestMessageType) {
        return false; // 消息类型不匹配
    }

    try {
      block.parse();
      bool seenStreamOptions = false;
      bool seenConversationContinuation = false;
      for (auto b : block.elements()) {
        if (seenConversationContinuation) {
            return false;
        }
        if (seenStreamOptions && b.type() != tlv::ConversationContinuationType) {
            return false;
        }
        if (b.type() == tlv::TokenType) {
            std::string tokenStr = ndn::readString(b);
            size_t pos = tokenStr.find('=');
            if (pos != std::string::npos) {
                std::string key = tokenStr.substr(0, pos);
                std::string value = tokenStr.substr(pos + 1);
                tokens_[key] = value;
            }
        }
        else if (b.type() == tlv::UserTokenType) {
            userToken_ = ndn::readString(b);
        }
        else if (b.type() == tlv::ProviderTokenType) {
            providerToken_ = ndn::readString(b);
        }
        else if (b.type() == tlv::PayloadType) {
            payloadBlock_ = clonePayloadBlock(b);
            payloadSize_ = payloadBlock_->value_size();
        }
        else if (b.type() == tlv::StrategyType) {
            strategy_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::RequestModeType) {
            requestMode_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::ProviderNameType) {
            targetProvider_ = ndn::Name(ndn::readString(b));
        }
        else if (b.type() == tlv::VersionType) {
            policyEpoch_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::ControllerVersionType) {
            if (controllerVersion_) return false;
            ControllerVersion version;
            if (!version.wireDecode(b)) return false;
            controllerVersion_ = std::move(version);
        }
        else if (b.type() == tlv::EncryptionCertificateAdvertisementType) {
            if (userEncryptionCertificate_ || userSecurityProfile_) return false;
            EncryptionCertificateAdvertisement advertisement;
            if (!advertisement.WireDecode(b)) return false;
            userEncryptionCertificate_ = std::move(advertisement);
        }
        else if (b.type() == SecurityProfileReference::TYPE) {
            if (userEncryptionCertificate_ || userSecurityProfile_) return false;
            userSecurityProfile_ = SecurityProfileReference::wireDecode(b);
        }
        else if (b.type() == tlv::DeploymentIntentType) {
            DeploymentIntent intent;
            if (!intent.WireDecode(b)) return false;
            deploymentIntent_ = std::move(intent);
        }
        else if (b.type() == tlv::RequestCapabilitiesType) {
            RequestCapabilities capabilities;
            if (requestCapabilities_ || !capabilities.WireDecode(b)) return false;
            try { setRequestCapabilities(capabilities); }
            catch (const std::invalid_argument&) { return false; }
        }
        else if (b.type() == tlv::EncryptedRequestInputType) {
            EncryptedRequestInput input;
            if (!input.WireDecode(b)) return false;
            encryptedRequestInput_ = std::move(input);
        }
        else if (b.type() == tlv::RequestSecurityBindingType) {
            if (requestSecurityBinding_) return false;
            requestSecurityBinding_ = cloneOpaqueContainer(
                b, tlv::RequestSecurityBindingType);
        }
        else if (b.type() == tlv::StreamRequestOptionsType) {
            if (streamRequestOptions_) return false;
            StreamRequestOptions options;
            if (!options.wireDecode(b)) return false;
            streamRequestOptions_ = std::move(options);
            seenStreamOptions = true;
        }
        else if (b.type() == tlv::ConversationContinuationType) {
            if (conversationContinuation_) return false;
            ConversationContinuationOptions continuation;
            if (!continuation.wireDecode(b)) return false;
            conversationContinuation_ = std::move(continuation);
            seenConversationContinuation = true;
        }
      }
    }
    catch (const std::exception&) {
      Clear();
      return false;
    }

    return true;
}

ResponseMessage::ResponseMessage() {}

ResponseMessage::ResponseMessage(const ResponseMessage& other)
{
    *this = other;
}

ResponseMessage&
ResponseMessage::operator=(const ResponseMessage& other)
{
    if (this != &other) {
        m_external = other.m_external;
        m_attempt = other.m_attempt;
        m_boot = other.m_boot;
        m_generation = other.m_generation;
        m_batch = other.m_batch;
        m_validatedBatchCount = other.m_validatedBatchCount;
        m_validatedBatchExpiry = other.m_validatedBatchExpiry;
        status_ = other.status_;
        errorInfo_ = other.errorInfo_;
        tokens_ = other.tokens_;
        userToken_ = other.userToken_;
        payloadBlock_ = other.payloadBlock_;
        payloadSize_ = other.payloadSize_;
        policyEpoch_ = other.policyEpoch_;
        controllerVersion_ = other.controllerVersion_;
        dataName_ = other.dataName_;
        signerCertificate_ = other.signerCertificate_;
        wireDigest_ = other.wireDigest_;
        providerIdentity_ = other.providerIdentity_;
        streamCompletion_ = other.streamCompletion_;
        providerSecurityProfile_ = other.providerSecurityProfile_;
        resolvedTokens_ = other.resolvedTokens_;
        if (other.aeadEnvelope_) {
            aeadEnvelope_ = cloneOpaqueContainer(
                *other.aeadEnvelope_, tlv::AeadEnvelopeType);
        }
        else {
            aeadEnvelope_.reset();
        }
        m_wire.reset();
    }
    return *this;
}

void ResponseMessage::setStatus(bool status) {
    status_ = status;
}

void ResponseMessage::setErrorInfo(const std::string& errorInfo) {
    errorInfo_ = errorInfo;
}

void ResponseMessage::setTokens(const std::map<std::string, std::string>& tokens) {
    tokens_ = tokens;
    resolvedTokens_.reset();
    if (providerSecurityProfile_) providerSecurityProfile_->advertisement.reset();
}

namespace {
bool isStableTargetedRecipientField(const std::string& name)
{
    for (const char* field : {"targeted.recipientPublicKey", "targeted.recipientCertName",
            "targeted.recipientCertDigest", "targeted.binaryKeyEnvelopeV1",
            "targeted.inlineSignedInputV1", "targeted.compactKeyEnvelopeV1",
            "targeted.securityProfileReferenceV1"}) {
        if (name == field) return true;
    }
    return false;
}
bool hasLegacyTargetedRecipientMetadata(const std::map<std::string, std::string>& tokens)
{
    return std::any_of(tokens.begin(), tokens.end(), [](const auto& token) {
        return isStableTargetedRecipientField(token.first);
    });
}
}

void ResponseMessage::setProviderSecurityProfile(const ndn::Name& name) {
    if (hasLegacyTargetedRecipientMetadata(tokens_))
        throw std::invalid_argument("Response mixes profile and recipient metadata");
    SecurityProfileReference reference{name, {}};
    reference.wireEncode();
    providerSecurityProfile_ = std::move(reference);
    resolvedTokens_.reset();
    m_wire.reset();
}
bool ResponseMessage::hasProviderSecurityProfile() const { return providerSecurityProfile_.has_value(); }
bool ResponseMessage::hasResolvedProviderSecurityProfile() const {
    return providerSecurityProfile_ && providerSecurityProfile_->advertisement && resolvedTokens_;
}
const ndn::Name& ResponseMessage::getProviderSecurityProfile() const {
    if (!providerSecurityProfile_) throw std::logic_error("Response has no profile reference");
    return providerSecurityProfile_->name;
}
void ResponseMessage::resolveProviderSecurityProfile(
    std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement,
    const std::map<std::string, std::string>& stableTokens) {
    if (!providerSecurityProfile_ || !advertisement || !advertisement->isValid() ||
        hasLegacyTargetedRecipientMetadata(tokens_))
        throw std::invalid_argument("invalid Response profile resolution");
    if (stableTokens.size() != 7 ||
        !stableTokens.count("targeted.recipientCertName") ||
        stableTokens.at("targeted.recipientCertName") != advertisement->certificateName.toUri())
        throw std::invalid_argument("incomplete or contradictory Response profile metadata");
    auto resolved = tokens_;
    for (const auto& [field, value] : stableTokens) {
        if (!isStableTargetedRecipientField(field) || value.empty())
            throw std::invalid_argument("Response resolution changes dynamic tokens");
        if (field.find("V1") != std::string::npos && value != "0" && value != "1")
            throw std::invalid_argument("invalid resolved Response capability");
        resolved.emplace(field, value);
    }
    providerSecurityProfile_->advertisement = std::move(advertisement);
    resolvedTokens_ = std::make_shared<const std::map<std::string, std::string>>(std::move(resolved));
}

void ResponseMessage::setUserToken(const std::string& userToken) {
    userToken_ = userToken;
}

void ResponseMessage::setPayload(ndn::Buffer& payload, size_t size) {
    payloadBlock_ = std::make_shared<const ndn::Block>(makePayloadBlockFromBuffer(payload, size));
    payloadSize_ = payloadBlock_->value_size();
}

void
ResponseMessage::setPayload(ndn::Buffer&& payload)
{
    auto value = std::make_shared<const ndn::Buffer>(std::move(payload));
    payloadBlock_ = std::make_shared<const ndn::Block>(tlv::PayloadType, std::move(value));
    payloadSize_ = payloadBlock_->value_size();
    m_wire.reset();
}

void ResponseMessage::setPayloadBlock(const ndn::Block& payloadBlock) {
    payloadBlock_ = clonePayloadBlock(payloadBlock);
    payloadSize_ = payloadBlock_->value_size();
}

void ResponseMessage::setPolicyEpoch(size_t policyEpoch) {
    policyEpoch_ = policyEpoch;
}

void ResponseMessage::setControllerVersion(const ControllerVersion& version) {
    if (!version.isValid()) throw std::invalid_argument("invalid ControllerVersion");
    controllerVersion_ = version;
    m_wire.reset();
}

void ResponseMessage::setAeadEnvelope(const ndn::Block& envelope) {
    aeadEnvelope_ = cloneOpaqueContainer(envelope, tlv::AeadEnvelopeType);
    m_wire.reset();
}

void ResponseMessage::clearAeadEnvelope() {
    aeadEnvelope_.reset();
    m_wire.reset();
}

void ResponseMessage::setAuthenticatedTransportEvidence(
    const std::string& dataName,
    const std::string& signerCertificate,
    const std::string& wireDigest,
    std::string providerIdentity) {
    dataName_ = dataName;
    signerCertificate_ = signerCertificate;
    wireDigest_ = wireDigest;
    providerIdentity_ = std::move(providerIdentity);
}

void ResponseMessage::setStreamCompletion(const StreamCompletion& completion) {
    completion.validate();
    streamCompletion_ = completion;
    m_wire.reset();
}

void ResponseMessage::clearStreamCompletion() {
    streamCompletion_.reset();
    m_wire.reset();
}

bool ResponseMessage::getStatus() const {
    return status_;
}

const std::string& ResponseMessage::getErrorInfo() const {
    return errorInfo_;
}

const std::map<std::string, std::string>& ResponseMessage::getTokens() const {
    return resolvedTokens_ ? *resolvedTokens_ : tokens_;
}

const std::string& ResponseMessage::getUserToken() const {
    return userToken_;
}

ndn::Buffer ResponseMessage::getPayload() const {
    return payloadValueAsBuffer(payloadBlock_);
}

const ndn::Block& ResponseMessage::getPayloadBlock() const {
    return payloadBlockOrEmpty(payloadBlock_);
}

size_t ResponseMessage::getPayloadSize() const {
    return payloadSize_;
}

size_t ResponseMessage::getPolicyEpoch() const {
    return policyEpoch_;
}

bool ResponseMessage::hasControllerVersion() const { return controllerVersion_.has_value(); }
bool ResponseMessage::hasAeadEnvelope() const { return aeadEnvelope_.has_value(); }
const ControllerVersion& ResponseMessage::getControllerVersion() const {
    if (!controllerVersion_) throw std::logic_error("response has no ControllerVersion");
    return *controllerVersion_;
}
const ndn::Block& ResponseMessage::getAeadEnvelope() const {
    if (!aeadEnvelope_) throw std::logic_error("response has no AEAD envelope");
    return *aeadEnvelope_;
}

const std::string& ResponseMessage::getDataName() const {
    return dataName_;
}

const std::string& ResponseMessage::getSignerCertificate() const {
    return signerCertificate_;
}

const std::string& ResponseMessage::getWireDigest() const {
    return wireDigest_;
}

const std::string& ResponseMessage::getProviderIdentity() const {
    return providerIdentity_;
}

bool ResponseMessage::hasStreamCompletion() const {
    return streamCompletion_.has_value();
}

const StreamCompletion& ResponseMessage::getStreamCompletion() const {
    if (!streamCompletion_) throw std::logic_error("response has no stream completion");
    return *streamCompletion_;
}

void ResponseMessage::Clear() {
    m_external = {};
    m_attempt = 1;
    m_boot = 0;
    m_generation = 0;
    m_batch = {};
    status_ = false;
    errorInfo_.clear();
    tokens_.clear();
    userToken_.clear();
    payloadBlock_.reset();
    payloadSize_ = 0;
    policyEpoch_ = 0;
    controllerVersion_.reset();
    aeadEnvelope_.reset();
    dataName_.clear();
    signerCertificate_.clear();
    wireDigest_.clear();
    providerIdentity_.clear();
    streamCompletion_.reset();
    providerSecurityProfile_.reset();
    resolvedTokens_.reset();
    m_wire.reset();
}

ndn::Block ResponseMessage::WireEncode() const {
    if (providerSecurityProfile_ && hasLegacyTargetedRecipientMetadata(tokens_))
        throw std::invalid_argument("Response mixes profile and recipient metadata");
    if (m_wire && m_wire->hasWire()) {
        m_wire.reset();
    }
    ndn::Block block(tlv::ResponseMessageType);
    // 编码 status
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::StatusType, static_cast<int>(status_)));
    // 编码 errorInfo
    block.push_back(ndn::makeStringBlock(tlv::ErrorInfoType, errorInfo_));
    for (const auto& token : tokens_) {
        block.push_back(ndn::makeStringBlock(tlv::TokenType, token.first + "=" + token.second));
    }
    if (!userToken_.empty()) {
        block.push_back(ndn::makeStringBlock(tlv::UserTokenType, userToken_));
    }
    // 编码 payload
    block.push_back(payloadBlockOrEmpty(payloadBlock_));
    if (policyEpoch_ > 0) {
        block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::VersionType, policyEpoch_));
    }
    if (controllerVersion_) block.push_back(controllerVersion_->wireEncode());
    if (aeadEnvelope_) block.push_back(*aeadEnvelope_);
    if (providerSecurityProfile_) block.push_back(providerSecurityProfile_->wireEncode());
    if (streamCompletion_) block.push_back(streamCompletion_->wireEncode());
    block.encode();
    m_wire = std::make_shared<const ndn::Block>(block);
    return *m_wire;
}

bool ResponseMessage::WireDecode(const ndn::Block& block) {
    Clear(); // 清除已初始化的值

    if (block.type() != tlv::ResponseMessageType) {
        return false; // 消息类型不匹配
    }
    try {
      block.parse();
      bool seenStreamCompletion = false;
      for (auto b : block.elements()) {
        if (seenStreamCompletion) {
            return false;
        }
        if (b.type() == tlv::StatusType) {
            status_ = ndn::readNonNegativeInteger(b) > 0 ? true : false;
        }
        else if (b.type() == tlv::ErrorInfoType) {
            errorInfo_ = ndn::readString(b);
        }
        else if (b.type() == tlv::TokenType) {
            std::string tokenStr = ndn::readString(b);
            size_t pos = tokenStr.find('=');
            if (pos != std::string::npos) {
                tokens_[tokenStr.substr(0, pos)] = tokenStr.substr(pos + 1);
            }
        }
        else if (b.type() == tlv::UserTokenType) {
            userToken_ = ndn::readString(b);
        }
        else if (b.type() == tlv::PayloadType) {
            payloadBlock_ = clonePayloadBlock(b);
            payloadSize_ = payloadBlock_->value_size();
        }
        else if (b.type() == tlv::VersionType) {
            policyEpoch_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::ControllerVersionType) {
            if (controllerVersion_) return false;
            ControllerVersion version;
            if (!version.wireDecode(b)) return false;
            controllerVersion_ = std::move(version);
        }
        else if (b.type() == tlv::AeadEnvelopeType) {
            if (aeadEnvelope_) return false;
            aeadEnvelope_ = cloneOpaqueContainer(b, tlv::AeadEnvelopeType);
        }
        else if (b.type() == SecurityProfileReference::TYPE) {
            if (providerSecurityProfile_) return false;
            providerSecurityProfile_ = SecurityProfileReference::wireDecode(b);
        }
        else if (b.type() == tlv::StreamCompletionType) {
            if (streamCompletion_) return false;
            StreamCompletion completion;
            if (!completion.wireDecode(b)) return false;
            streamCompletion_ = std::move(completion);
            seenStreamCompletion = true;
        }
      }
    }
    catch (const std::exception&) {
      Clear();
      return false;
    }

    if (providerSecurityProfile_ && hasLegacyTargetedRecipientMetadata(tokens_)) {
        Clear();
        return false;
    }
    return true;
}

RequestAckMessage::RequestAckMessage() {}

RequestAckMessage::RequestAckMessage(const RequestAckMessage& other)
{
    *this = other;
}

RequestAckMessage&
RequestAckMessage::operator=(const RequestAckMessage& other)
{
    if (this != &other) {
        status_ = other.status_;
        message_ = other.message_;
        userToken_ = other.userToken_;
        providerToken_ = other.providerToken_;
        payloadBlock_ = other.payloadBlock_;
        payloadSize_ = other.payloadSize_;
        policyEpoch_ = other.policyEpoch_;
        controllerVersion_ = other.controllerVersion_;
        providerEncryptionCertificate_ = other.providerEncryptionCertificate_;
        providerSecurityProfile_ = other.providerSecurityProfile_;
        resolvedSelectionInputKeyOffer_ = other.resolvedSelectionInputKeyOffer_;
        providerCapabilityOffer_ = other.providerCapabilityOffer_;
        selectionInputKeyOffer_ = other.selectionInputKeyOffer_;
        reservationLease_ = other.reservationLease_;
        m_wire.reset();
    }
    return *this;
}

void RequestAckMessage::setStatus(bool status) {
    status_ = status;
}

void RequestAckMessage::setMessage(const std::string& message) {
    message_ = message;
}

void RequestAckMessage::setUserToken(const std::string& userToken) {
    userToken_ = userToken;
}

void RequestAckMessage::setProviderToken(const std::string& providerToken) {
    providerToken_ = providerToken;
}

void RequestAckMessage::setPayload(ndn::Buffer& payload, size_t size) {
    payloadBlock_ = std::make_shared<const ndn::Block>(makePayloadBlockFromBuffer(payload, size));
    payloadSize_ = payloadBlock_->value_size();
}

void RequestAckMessage::setPayloadBlock(const ndn::Block& payloadBlock) {
    payloadBlock_ = clonePayloadBlock(payloadBlock);
    payloadSize_ = payloadBlock_->value_size();
}

void RequestAckMessage::setPolicyEpoch(size_t policyEpoch) {
    policyEpoch_ = policyEpoch;
}

void RequestAckMessage::setControllerVersion(const ControllerVersion& version) {
    if (!version.isValid()) throw std::invalid_argument("invalid ControllerVersion");
    controllerVersion_ = version;
    m_wire.reset();
}

void RequestAckMessage::setProviderEncryptionCertificate(
    const EncryptionCertificateAdvertisement& advertisement) {
    if (!advertisement.isValid()) {
        throw std::invalid_argument("invalid provider encryption certificate advertisement");
    }
    providerEncryptionCertificate_ = advertisement;
    providerSecurityProfile_.reset();
    m_wire.reset();
}

void RequestAckMessage::setProviderSecurityProfile(const ndn::Name& name,
    std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement) {
    SecurityProfileReference reference{name, std::move(advertisement)};
    reference.wireEncode();
    if (reference.advertisement && !reference.advertisement->isValid())
        throw std::invalid_argument("invalid resolved Provider advertisement");
    providerSecurityProfile_ = std::move(reference);
    providerEncryptionCertificate_.reset();
    resolvedSelectionInputKeyOffer_.reset();
    m_wire.reset();
}
bool RequestAckMessage::hasProviderSecurityProfile() const { return providerSecurityProfile_.has_value(); }
const ndn::Name& RequestAckMessage::getProviderSecurityProfile() const {
    if (!providerSecurityProfile_) throw std::logic_error("ACK has no profile reference");
    return providerSecurityProfile_->name;
}
void RequestAckMessage::resolveProviderSecurityProfile(
    std::shared_ptr<const EncryptionCertificateAdvertisement> advertisement) {
    if (!providerSecurityProfile_ || !advertisement || !advertisement->isValid())
        throw std::invalid_argument("invalid Provider profile resolution");
    providerSecurityProfile_->advertisement = std::move(advertisement);
}
void RequestAckMessage::resolveSelectionInputKeyOffer(const SelectionInputKeyOffer& offer) {
    if (!providerSecurityProfile_ || !providerSecurityProfile_->advertisement || !selectionInputKeyOffer_)
        throw std::logic_error("ACK key offer resolution needs validated profile");
    resolvedSelectionInputKeyOffer_ = std::make_shared<const SelectionInputKeyOffer>(offer);
}

void RequestAckMessage::setProviderCapabilityOffer(const ProviderCapabilityOffer& offer) {
    providerCapabilityOffer_ = offer;
    m_wire.reset();
}

void RequestAckMessage::clearProviderCapabilityOffer() {
    providerCapabilityOffer_.reset();
    m_wire.reset();
}
bool RequestAckMessage::hasProviderCapabilityOffer() const { return providerCapabilityOffer_.has_value(); }
const ProviderCapabilityOffer& RequestAckMessage::getProviderCapabilityOffer() const {
    if (!providerCapabilityOffer_) throw std::logic_error("ACK has no provider capability offer");
    return *providerCapabilityOffer_;
}
void RequestAckMessage::setSelectionInputKeyOffer(const SelectionInputKeyOffer& offer) {
    selectionInputKeyOffer_ = offer;
    resolvedSelectionInputKeyOffer_.reset();
    m_wire.reset();
}
void RequestAckMessage::setReservationLease(const ReservationLease& lease) {
    reservationLease_ = lease;
    m_wire.reset();
}
bool RequestAckMessage::hasSelectionInputKeyOffer() const { return selectionInputKeyOffer_.has_value(); }
bool RequestAckMessage::hasReservationLease() const { return reservationLease_.has_value(); }
bool RequestAckMessage::hasProviderEncryptionCertificate() const {
    return providerEncryptionCertificate_.has_value() ||
        (providerSecurityProfile_ && providerSecurityProfile_->advertisement);
}
const SelectionInputKeyOffer& RequestAckMessage::getSelectionInputKeyOffer() const {
    if (resolvedSelectionInputKeyOffer_) return *resolvedSelectionInputKeyOffer_;
    if (!selectionInputKeyOffer_) throw std::logic_error("ACK has no selection input key offer");
    return *selectionInputKeyOffer_;
}
const ReservationLease& RequestAckMessage::getReservationLease() const {
    if (!reservationLease_) throw std::logic_error("ACK has no reservation lease");
    return *reservationLease_;
}
const EncryptionCertificateAdvertisement& RequestAckMessage::getProviderEncryptionCertificate() const {
    if (providerSecurityProfile_ && providerSecurityProfile_->advertisement)
        return *providerSecurityProfile_->advertisement;
    if (!providerEncryptionCertificate_) {
        throw std::logic_error("ACK has no provider encryption certificate");
    }
    return *providerEncryptionCertificate_;
}

bool RequestAckMessage::getStatus() const {
    return status_;
}

const std::string& RequestAckMessage::getMessage() const {
    return message_;
}

const std::string& RequestAckMessage::getUserToken() const {
    return userToken_;
}

const std::string& RequestAckMessage::getProviderToken() const {
    return providerToken_;
}

ndn::Buffer RequestAckMessage::getPayload() const {
    return payloadValueAsBuffer(payloadBlock_);
}

const ndn::Block& RequestAckMessage::getPayloadBlock() const {
    return payloadBlockOrEmpty(payloadBlock_);
}

size_t RequestAckMessage::getPayloadSize() const {
    return payloadSize_;
}

size_t RequestAckMessage::getPolicyEpoch() const {
    return policyEpoch_;
}

bool RequestAckMessage::hasControllerVersion() const { return controllerVersion_.has_value(); }
const ControllerVersion& RequestAckMessage::getControllerVersion() const {
    if (!controllerVersion_) throw std::logic_error("ACK has no ControllerVersion");
    return *controllerVersion_;
}

void RequestAckMessage::Clear() {
    status_ = false;
    message_.clear();
    userToken_.clear();
    providerToken_.clear();
    payloadBlock_.reset();
    payloadSize_ = 0;
    policyEpoch_ = 0;
    controllerVersion_.reset();
    providerEncryptionCertificate_.reset();
    providerSecurityProfile_.reset();
    resolvedSelectionInputKeyOffer_.reset();
    providerCapabilityOffer_.reset();
    selectionInputKeyOffer_.reset();
    reservationLease_.reset();
    m_wire.reset();
}

ndn::Block RequestAckMessage::WireEncode() const {
    if (m_wire && m_wire->hasWire()) {
        m_wire.reset();
    }
    ndn::Block block(tlv::RequestAckMessageType);
    // 编码 status
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::StatusType, static_cast<int>(status_)));
    // 编码 message
    block.push_back(ndn::makeStringBlock(tlv::ErrorInfoType, message_));
    if (!userToken_.empty()) {
        block.push_back(ndn::makeStringBlock(tlv::UserTokenType, userToken_));
    }
    if (!providerToken_.empty()) {
        block.push_back(ndn::makeStringBlock(tlv::ProviderTokenType, providerToken_));
    }
    // 编码 payload
    block.push_back(payloadBlockOrEmpty(payloadBlock_));
    if (policyEpoch_ > 0) {
        block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::VersionType, policyEpoch_));
    }
    if (controllerVersion_) block.push_back(controllerVersion_->wireEncode());
    if (providerEncryptionCertificate_) {
        block.push_back(providerEncryptionCertificate_->WireEncode());
    }
    if (providerSecurityProfile_) block.push_back(providerSecurityProfile_->wireEncode());
    if (providerCapabilityOffer_) block.push_back(providerCapabilityOffer_->WireEncode());
    if (selectionInputKeyOffer_) block.push_back(selectionInputKeyOffer_->WireEncode());
    if (reservationLease_) block.push_back(reservationLease_->WireEncode());
    block.encode();
    m_wire = std::make_shared<const ndn::Block>(block);
    return *m_wire;
}

bool RequestAckMessage::WireDecode(const ndn::Block& block) {
    Clear(); // 清除已初始化的值

    if (block.type() != tlv::RequestAckMessageType) {
        return false; // 消息类型不匹配
    }

    block.parse();
    for(auto b : block.elements()){
        if (b.type() == tlv::StatusType) {
            status_ = ndn::readNonNegativeInteger(b) > 0 ? true : false;
        }
        else if (b.type() == tlv::ErrorInfoType) {
            message_ = ndn::readString(b);
        }
        else if (b.type() == tlv::UserTokenType) {
            userToken_ = ndn::readString(b);
        }
        else if (b.type() == tlv::ProviderTokenType) {
            providerToken_ = ndn::readString(b);
        }
        else if (b.type() == tlv::PayloadType) {
            payloadBlock_ = clonePayloadBlock(b);
            payloadSize_ = payloadBlock_->value_size();
        }
        else if (b.type() == tlv::VersionType) {
            policyEpoch_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::ControllerVersionType) {
            if (controllerVersion_) return false;
            ControllerVersion version;
            if (!version.wireDecode(b)) return false;
            controllerVersion_ = std::move(version);
        }
        else if (b.type() == tlv::EncryptionCertificateAdvertisementType) {
            if (providerEncryptionCertificate_ || providerSecurityProfile_) return false;
            EncryptionCertificateAdvertisement advertisement;
            if (!advertisement.WireDecode(b)) return false;
            providerEncryptionCertificate_ = std::move(advertisement);
        }
        else if (b.type() == SecurityProfileReference::TYPE) {
            if (providerEncryptionCertificate_ || providerSecurityProfile_) return false;
            try { providerSecurityProfile_ = SecurityProfileReference::wireDecode(b); }
            catch (const std::exception&) { Clear(); return false; }
        }
        else if (b.type() == tlv::ProviderCapabilityOfferType) {
            ProviderCapabilityOffer offer;
            if (!offer.WireDecode(b)) return false;
            providerCapabilityOffer_ = std::move(offer);
        }
        else if (b.type() == tlv::SelectionInputKeyOfferType) {
            SelectionInputKeyOffer offer;
            if (!offer.WireDecode(b)) return false;
            selectionInputKeyOffer_ = std::move(offer);
        }
        else if (b.type() == tlv::ReservationLeaseType) {
            ReservationLease lease;
            if (!lease.WireDecode(b)) return false;
            reservationLease_ = std::move(lease);
        }
    }

    return true;
}

ServiceSelectionMessage::ServiceSelectionMessage() {}

ndn::Buffer
encodeOpaqueAssignmentSet(const std::vector<ndn::Buffer>& assignments)
{
    if (assignments.empty()) {
        return {};
    }
    if (assignments.size() == 1) {
        if (assignments.front().size() > 1024 * 1024)
            throw std::length_error("opaque assignment exceeds byte bound");
        return assignments.front();
    }
    if (assignments.size() > 256) {
        throw std::length_error("opaque assignment set exceeds item bound");
    }
    ndn::Block block(tlv::OpaqueAssignmentSetType);
    size_t total = 0;
    for (const auto& assignment : assignments) {
        if (assignment.size() > 1024 * 1024 ||
            total > 4 * 1024 * 1024 - assignment.size()) {
            throw std::length_error("opaque assignment set exceeds byte bound");
        }
        total += assignment.size();
        block.push_back(ndn::makeBinaryBlock(
            tlv::OpaqueAssignmentItemType,
            {assignment.data(), assignment.size()}));
    }
    block.encode();
    return ndn::Buffer(block.data(), block.size());
}

std::vector<ndn::Buffer>
decodeOpaqueAssignmentSet(const ndn::Buffer& payload)
{
    if (payload.empty()) {
        return {};
    }
    try {
        const auto [ok, wire] = ndn::Block::fromBuffer(payload);
        if (!ok || wire.type() != tlv::OpaqueAssignmentSetType) {
            if (payload.size() > 1024 * 1024)
                throw std::length_error("opaque assignment exceeds byte bound");
            return {payload};
        }
        auto block = wire;
        if (block.size() != payload.size())
            throw std::runtime_error("trailing bytes after opaque assignment set");
        block.parse();
        size_t total = 0;
        std::vector<ndn::Buffer> assignments;
        for (const auto& element : block.elements()) {
            if (element.type() != tlv::OpaqueAssignmentItemType ||
                assignments.size() >= 256 ||
                element.value_size() > 1024 * 1024 ||
                total > 4 * 1024 * 1024 - element.value_size()) {
                throw std::runtime_error("invalid opaque assignment set");
            }
            total += element.value_size();
            assignments.emplace_back(element.value_begin(), element.value_end());
        }
        if (assignments.size() < 2) {
            throw std::runtime_error("non-canonical opaque assignment set");
        }
        return assignments;
    }
    catch (const ndn::tlv::Error&) {
        throw std::runtime_error("malformed opaque assignment set");
    }
}

ndn::Buffer
encodeCollaborationAssignmentEnvelope(
    const CollaborationAssignmentEnvelope& assignment)
{
    if (assignment.role.empty() || assignment.role.size() > 1024 ||
        assignment.assignedArtifact.toUri().size() > 8192 ||
        assignment.opaquePayload.size() > 1024 * 1024) {
        throw std::invalid_argument(
            "collaboration assignment envelope exceeds bounds");
    }
    ndn::Block block(tlv::CollaborationAssignmentEnvelopeType);
    block.push_back(ndn::makeStringBlock(
        tlv::CollaborationRoleType, assignment.role));
    if (!assignment.assignedArtifact.empty()) {
        block.push_back(ndn::makeStringBlock(
            tlv::CollaborationArtifactType,
            assignment.assignedArtifact.toUri()));
    }
    if (!assignment.artifactDataName.empty()) {
        if (assignment.artifactDataName.toUri().size() > 8192) {
            throw std::invalid_argument(
                "collaboration assignment artifact Data name exceeds bounds");
        }
        block.push_back(ndn::makeStringBlock(
            tlv::CollaborationArtifactDataNameType,
            assignment.artifactDataName.toUri()));
    }
    block.push_back(ndn::makeNonNegativeIntegerBlock(
        tlv::CollaborationProvisioningType,
        assignment.requiresProvisioning ? 1 : 0));
    block.push_back(ndn::makeNonNegativeIntegerBlock(
        tlv::CollaborationProvisioningTimeoutType,
        assignment.provisioningTimeoutMs));
    if (!assignment.scopeKeys.empty()) {
        ndn::Block scopeKeys(tlv::CollaborationScopeKeysType);
        size_t scopeKeysBytes = 0;
        for (const auto& [scope, key] : assignment.scopeKeys) {
            if (scope.empty() || scope.size() > 1024 ||
                key.size() != HybridMessageCrypto::MESSAGE_KEY_SIZE) {
                throw std::invalid_argument(
                    "invalid collaboration assignment scope key");
            }
            ndn::Block entry(tlv::CollaborationScopeKeyType);
            entry.push_back(ndn::makeStringBlock(
                tlv::CollaborationScopeKeyNameType, scope));
            entry.push_back(ndn::makeBinaryBlock(
                tlv::CollaborationScopeKeyValueType,
                {key.data(), key.size()}));
            entry.encode();
            if (entry.size() > MAX_COLLABORATION_SCOPE_KEY_SET_BYTES - scopeKeysBytes)
                throw std::invalid_argument("collaboration assignment scope-key set exceeds bounds");
            scopeKeysBytes += entry.size();
            scopeKeys.push_back(entry);
        }
        scopeKeys.encode();
        block.push_back(scopeKeys);
    }
    if (!assignment.scopeKeyDataNames.empty()) {
        ndn::Block scopeKeyDataNames(tlv::CollaborationScopeKeyDataNamesType);
        for (const auto& [scope, dataName] : assignment.scopeKeyDataNames) {
            if (scope.empty() || scope.size() > 1024 || dataName.empty() ||
                dataName.toUri().size() > 8192) {
                throw std::invalid_argument(
                    "invalid collaboration scope-key Data reference");
            }
            ndn::Block entry(tlv::CollaborationScopeKeyDataNameType);
            entry.push_back(ndn::makeStringBlock(
                tlv::CollaborationScopeKeyDataValueType,
                dataName.toUri()));
            entry.push_back(ndn::makeStringBlock(
                tlv::CollaborationScopeKeyNameType, scope));
            entry.encode();
            scopeKeyDataNames.push_back(entry);
        }
        scopeKeyDataNames.encode();
        block.push_back(scopeKeyDataNames);
    }
    block.push_back(ndn::makeBinaryBlock(
        tlv::CollaborationOpaquePayloadType,
        {assignment.opaquePayload.data(), assignment.opaquePayload.size()}));
    block.encode();
    return ndn::Buffer(block.data(), block.size());
}

bool
decodeCollaborationAssignmentEnvelope(
    const ndn::Buffer& payload,
    CollaborationAssignmentEnvelope& assignment)
{
    if (payload.empty()) {
        return false;
    }
    const auto wire = ndn::span<const uint8_t>(
        payload.data(), payload.size());
    auto [isBlock, candidate] = ndn::Block::fromBuffer(wire);
    if (!isBlock ||
        candidate.type() != tlv::CollaborationAssignmentEnvelopeType) {
        return false;
    }
    try {
        ndn::Block block = std::move(candidate);
        block.parse();
        CollaborationAssignmentEnvelope decoded;
        bool hasRole = false;
        bool hasArtifactDataName = false;
        bool hasOpaquePayload = false;
        for (const auto& element : block.elements()) {
            switch (element.type()) {
            case tlv::CollaborationRoleType:
                if (hasRole) {
                    throw std::runtime_error(
                        "duplicate collaboration assignment role");
                }
                decoded.role = ndn::readString(element);
                hasRole = true;
                break;
            case tlv::CollaborationArtifactType:
                if (!decoded.assignedArtifact.empty()) {
                    throw std::runtime_error(
                        "duplicate collaboration assignment artifact");
                }
                decoded.assignedArtifact = ndn::Name(ndn::readString(element));
                break;
            case tlv::CollaborationArtifactDataNameType:
                if (hasArtifactDataName) {
                    throw std::runtime_error(
                        "duplicate collaboration assignment artifact Data name");
                }
                decoded.artifactDataName = ndn::Name(ndn::readString(element));
                if (decoded.artifactDataName.empty() ||
                    decoded.artifactDataName.toUri().size() > 8192) {
                    throw std::runtime_error(
                        "invalid collaboration assignment artifact Data name");
                }
                hasArtifactDataName = true;
                break;
            case tlv::CollaborationProvisioningType:
                decoded.requiresProvisioning =
                    ndn::readNonNegativeInteger(element) != 0;
                break;
            case tlv::CollaborationProvisioningTimeoutType:
                decoded.provisioningTimeoutMs =
                    ndn::readNonNegativeInteger(element);
                break;
            case tlv::CollaborationScopeKeysType:
                if (element.value_size() > MAX_COLLABORATION_SCOPE_KEY_SET_BYTES) {
                    throw std::runtime_error(
                        "collaboration assignment scope-key set exceeds bounds");
                }
                {
                    auto scopeBlock = element;
                    scopeBlock.parse();
                    for (const auto& scopeElement : scopeBlock.elements()) {
                        if (scopeElement.type() != tlv::CollaborationScopeKeyType) {
                            throw std::runtime_error(
                                "unknown collaboration assignment scope-key field");
                        }
                        auto entry = scopeElement;
                        entry.parse();
                        std::string scope;
                        ndn::Buffer key;
                        for (const auto& field : entry.elements()) {
                            if (field.type() == tlv::CollaborationScopeKeyNameType) {
                                if (!scope.empty()) {
                                    throw std::runtime_error(
                                        "duplicate collaboration assignment scope-key name");
                                }
                                scope = ndn::readString(field);
                            }
                            else if (field.type() == tlv::CollaborationScopeKeyValueType) {
                                if (!key.empty()) {
                                    throw std::runtime_error(
                                        "duplicate collaboration assignment scope-key value");
                                }
                                key = ndn::Buffer(field.value_begin(), field.value_end());
                            }
                            else {
                                throw std::runtime_error(
                                    "unknown collaboration assignment scope-key field");
                            }
                        }
                        if (scope.empty() || scope.size() > 1024 ||
                            key.size() != HybridMessageCrypto::MESSAGE_KEY_SIZE ||
                            decoded.scopeKeys.count(scope) != 0) {
                            throw std::runtime_error(
                                "invalid collaboration assignment scope key");
                        }
                        decoded.scopeKeys.emplace(std::move(scope), std::move(key));
                    }
                }
                break;
            case tlv::CollaborationScopeKeyDataNamesType:
                if (element.value_size() > 64 * 1024) {
                    throw std::runtime_error(
                        "collaboration assignment scope-key Data set exceeds bounds");
                }
                {
                    auto scopeBlock = element;
                    scopeBlock.parse();
                    for (const auto& scopeElement : scopeBlock.elements()) {
                        if (scopeElement.type() !=
                            tlv::CollaborationScopeKeyDataNameType) {
                            throw std::runtime_error(
                                "unknown collaboration scope-key Data field");
                        }
                        auto entry = scopeElement;
                        entry.parse();
                        std::string scope;
                        ndn::Name dataName;
                        for (const auto& field : entry.elements()) {
                            if (field.type() == tlv::CollaborationScopeKeyNameType) {
                                if (!scope.empty()) {
                                    throw std::runtime_error(
                                        "duplicate collaboration scope-key Data scope");
                                }
                                scope = ndn::readString(field);
                            }
                            else if (field.type() ==
                                     tlv::CollaborationScopeKeyDataValueType) {
                                if (!dataName.empty()) {
                                    throw std::runtime_error(
                                        "duplicate collaboration scope-key Data name");
                                }
                                dataName = ndn::Name(ndn::readString(field));
                            }
                            else {
                                throw std::runtime_error(
                                    "unknown collaboration scope-key Data field");
                            }
                        }
                        if (scope.empty() || scope.size() > 1024 || dataName.empty() ||
                            decoded.scopeKeyDataNames.count(scope) != 0) {
                            throw std::runtime_error(
                                "invalid collaboration scope-key Data reference");
                        }
                        decoded.scopeKeyDataNames.emplace(std::move(scope),
                                                         std::move(dataName));
                    }
                }
                break;
            case tlv::CollaborationOpaquePayloadType:
                if (hasOpaquePayload || element.value_size() > 1024 * 1024) {
                    throw std::runtime_error(
                        "invalid collaboration opaque assignment payload");
                }
                decoded.opaquePayload = ndn::Buffer(
                    element.value_begin(), element.value_end());
                hasOpaquePayload = true;
                break;
            default:
                throw std::runtime_error(
                    "unknown collaboration assignment envelope field");
            }
        }
        if (!hasRole || decoded.role.empty() || !hasOpaquePayload) {
            throw std::runtime_error(
                "incomplete collaboration assignment envelope");
        }
        assignment = std::move(decoded);
        return true;
    }
    catch (const ndn::tlv::Error&) {
        throw std::runtime_error(
            "invalid collaboration assignment envelope wire");
    }
}

ServiceSelectionMessage::ServiceSelectionMessage(const ServiceSelectionMessage& other)
{
    *this = other;
}

ServiceSelectionMessage&
ServiceSelectionMessage::operator=(const ServiceSelectionMessage& other)
{
    if (this != &other) {
        m_external = other.m_external;
        m_input = other.m_input;
        requestIDs_ = other.requestIDs_;
        providerToken_ = other.providerToken_;
        assignmentPayload_ = other.assignmentPayload_;
        policyEpoch_ = other.policyEpoch_;
        controllerVersion_ = other.controllerVersion_;
        attempt_ = other.attempt_;
        m_notSelected = other.m_notSelected;
        providerEntries_ = other.providerEntries_;
        deploymentPlan_ = other.deploymentPlan_;
        selectionDecision_ = other.selectionDecision_;
        selectionInputKeyGrant_ = other.selectionInputKeyGrant_;
        compactKeyEnvelopeMode_ = other.compactKeyEnvelopeMode_;
        optionalInlineSignedInput_ = other.optionalInlineSignedInput_;
        inlineSignedInputData_ = other.inlineSignedInputData_;
        if (other.selectionKeyEnvelope_) {
            selectionKeyEnvelope_ = cloneOpaqueContainer(
                *other.selectionKeyEnvelope_, tlv::SelectionKeyEnvelopeType);
        }
        else {
            selectionKeyEnvelope_.reset();
        }
        streamEventKeyGrant_ = other.streamEventKeyGrant_;
        recipientEncryptedAssignment_ = other.recipientEncryptedAssignment_;
        collaborationDataflowMetadata_ = other.collaborationDataflowMetadata_;
        m_wire.reset();
    }
    return *this;
}

void ServiceSelectionMessage::setRequestIDs(const std::vector<std::string>& requestIDs) {
    requestIDs_ = requestIDs;
}

void ServiceSelectionMessage::setProviderToken(const std::string& providerToken) {
    providerToken_ = providerToken;
}

void ServiceSelectionMessage::setAssignmentPayload(const ndn::Buffer& payload) {
    assignmentPayload_ = payload;
}

void ServiceSelectionMessage::setCollaborationDataflowMetadata(
    const CollaborationDataflowMetadataV1& metadata) {
    metadata.wireEncode();
    collaborationDataflowMetadata_ = metadata;
    m_wire.reset();
}
bool ServiceSelectionMessage::hasCollaborationDataflowMetadata() const {
    return collaborationDataflowMetadata_.has_value();
}
const CollaborationDataflowMetadataV1&
ServiceSelectionMessage::getCollaborationDataflowMetadata() const {
    if (!collaborationDataflowMetadata_) throw std::logic_error("no collaboration dataflow metadata");
    return *collaborationDataflowMetadata_;
}

void ServiceSelectionMessage::setPolicyEpoch(size_t policyEpoch) {
    policyEpoch_ = policyEpoch;
}

void ServiceSelectionMessage::setControllerVersion(const ControllerVersion& version) {
    if (!version.isValid()) throw std::invalid_argument("invalid ControllerVersion");
    controllerVersion_ = version;
    m_wire.reset();
}

void ServiceSelectionMessage::setAttempt(uint64_t attempt) {
    if (attempt == 0) throw std::invalid_argument("Selection attempt must be positive");
    attempt_ = attempt;
    m_wire.reset();
}

void ServiceSelectionMessage::addProviderEntry(const SelectionProviderEntry& entry) {
    providerEntries_.push_back(entry);
}

void ServiceSelectionMessage::setDeploymentPlan(const DeploymentPlan& plan) {
    deploymentPlan_ = plan;
    m_wire.reset();
}
bool ServiceSelectionMessage::hasDeploymentPlan() const { return deploymentPlan_.has_value(); }
const DeploymentPlan& ServiceSelectionMessage::getDeploymentPlan() const {
    if (!deploymentPlan_) throw std::logic_error("Selection has no deployment plan");
    return *deploymentPlan_;
}
void ServiceSelectionMessage::setSelectionDecision(const SelectionDecision& decision) {
    selectionDecision_ = decision;
    m_wire.reset();
}
void ServiceSelectionMessage::setSelectionInputKeyGrant(const SelectionInputKeyGrant& grant) {
    selectionInputKeyGrant_ = grant;
    m_wire.reset();
}
void ServiceSelectionMessage::setSelectionKeyEnvelope(const ndn::Block& envelope) {
    selectionKeyEnvelope_ = cloneOpaqueContainer(
        envelope, tlv::SelectionKeyEnvelopeType);
    m_wire.reset();
}
void ServiceSelectionMessage::clearSelectionKeyEnvelope() {
    selectionKeyEnvelope_.reset();
    m_wire.reset();
}
void ServiceSelectionMessage::setCompactKeyEnvelopeMode(bool enabled) {
    compactKeyEnvelopeMode_ = enabled;
    m_wire.reset();
}
bool ServiceSelectionMessage::hasCompactKeyEnvelopeMode() const { return compactKeyEnvelopeMode_; }
void ServiceSelectionMessage::setOptionalInlineSignedInput(bool enabled) {
    optionalInlineSignedInput_ = enabled;
    if (!enabled) inlineSignedInputData_.reset();
    m_wire.reset();
}
bool ServiceSelectionMessage::hasOptionalInlineSignedInput() const { return optionalInlineSignedInput_; }
void ServiceSelectionMessage::setInlineSignedInputData(const ndn::Block& data) {
    if (!optionalInlineSignedInput_ || data.type() != ndn::tlv::Data || data.size() > 2048 ||
        ndn::Data(data).wireEncode() != data)
        throw std::invalid_argument("invalid bounded inline signed input Data");
    inlineSignedInputData_ = std::make_shared<const ndn::Block>(data);
    m_wire.reset();
}
bool ServiceSelectionMessage::hasInlineSignedInputData() const { return bool(inlineSignedInputData_); }
const ndn::Block& ServiceSelectionMessage::getInlineSignedInputData() const {
    if (!inlineSignedInputData_) throw std::logic_error("Selection has no inline input Data");
    return *inlineSignedInputData_;
}
void ServiceSelectionMessage::clearInlineSignedInputData() {
    inlineSignedInputData_.reset();
    m_wire.reset();
}
void ServiceSelectionMessage::setStreamEventKeyGrant(const ndn::Block& grant) {
    if (grant.type() != tlv::HybridMessageEnvelopeType) {
        throw std::invalid_argument("stream event key grant must be a HybridMessageEnvelope");
    }
    auto wrapper = ndn::Block(tlv::StreamEventKeyGrantType);
    wrapper.push_back(grant);
    wrapper.encode();
    streamEventKeyGrant_ = std::move(wrapper);
    m_wire.reset();
}
void ServiceSelectionMessage::setRecipientEncryptedAssignment(const RecipientEncryptedAssignment& assignment) {
    recipientEncryptedAssignment_ = assignment;
    m_wire.reset();
}
bool ServiceSelectionMessage::hasSelectionDecision() const { return selectionDecision_.has_value(); }
bool ServiceSelectionMessage::hasSelectionInputKeyGrant() const { return selectionInputKeyGrant_.has_value(); }
bool ServiceSelectionMessage::hasSelectionKeyEnvelope() const { return selectionKeyEnvelope_.has_value(); }
bool ServiceSelectionMessage::hasStreamEventKeyGrant() const { return streamEventKeyGrant_.has_value(); }
bool ServiceSelectionMessage::hasRecipientEncryptedAssignment() const { return recipientEncryptedAssignment_.has_value(); }
const SelectionDecision& ServiceSelectionMessage::getSelectionDecision() const {
    if (!selectionDecision_) throw std::logic_error("Selection has no R1 decision");
    return *selectionDecision_;
}
const SelectionInputKeyGrant& ServiceSelectionMessage::getSelectionInputKeyGrant() const {
    if (!selectionInputKeyGrant_) throw std::logic_error("Selection has no input key grant");
    return *selectionInputKeyGrant_;
}
const ndn::Block& ServiceSelectionMessage::getSelectionKeyEnvelope() const {
    if (!selectionKeyEnvelope_) throw std::logic_error("Selection has no key envelope");
    return *selectionKeyEnvelope_;
}
const ndn::Block& ServiceSelectionMessage::getStreamEventKeyGrant() const {
    if (!streamEventKeyGrant_) throw std::logic_error("Selection has no streamed event key grant");
    return *streamEventKeyGrant_;
}
const RecipientEncryptedAssignment& ServiceSelectionMessage::getRecipientEncryptedAssignment() const {
    if (!recipientEncryptedAssignment_) throw std::logic_error("Selection has no encrypted assignment");
    return *recipientEncryptedAssignment_;
}

const std::vector<std::string>& ServiceSelectionMessage::getRequestIDs() const {
    return requestIDs_;
}

const std::string& ServiceSelectionMessage::getProviderToken() const {
    return providerToken_;
}

const ndn::Buffer& ServiceSelectionMessage::getAssignmentPayload() const {
    return assignmentPayload_;
}

size_t ServiceSelectionMessage::getPolicyEpoch() const {
    return policyEpoch_;
}

bool ServiceSelectionMessage::hasControllerVersion() const { return controllerVersion_.has_value(); }
const ControllerVersion& ServiceSelectionMessage::getControllerVersion() const {
    if (!controllerVersion_) throw std::logic_error("selection has no ControllerVersion");
    return *controllerVersion_;
}

uint64_t ServiceSelectionMessage::getAttempt() const {
    return attempt_;
}

const std::vector<SelectionProviderEntry>& ServiceSelectionMessage::getProviderEntries() const {
    return providerEntries_;
}

void ServiceSelectionMessage::Clear() {
    m_external = {};
    m_input = {};
    requestIDs_.clear();
    providerToken_.clear();
    assignmentPayload_.clear();
    policyEpoch_ = 0;
    controllerVersion_.reset();
    attempt_ = 1;
    m_notSelected = false;
    providerEntries_.clear();
    deploymentPlan_.reset();
    selectionDecision_.reset();
    selectionInputKeyGrant_.reset();
    selectionKeyEnvelope_.reset();
    compactKeyEnvelopeMode_ = false;
    optionalInlineSignedInput_ = false;
    inlineSignedInputData_.reset();
    streamEventKeyGrant_.reset();
    recipientEncryptedAssignment_.reset();
    collaborationDataflowMetadata_.reset();
    m_wire.reset();
}

ndn::Block ServiceSelectionMessage::WireEncode() const {
    if (m_notSelected)
        throw std::logic_error("release requires invocation V3");
    if (m_wire.hasWire()) {
        m_wire.reset();
    }
    ndn::Block block(tlv::ServiceSelectionMessageType);
    for (const auto& id : requestIDs_) {
        block.push_back(ndn::makeStringBlock(tlv::RequestIDType, id));
    }
    if (!providerToken_.empty()) {
        block.push_back(ndn::makeStringBlock(tlv::ProviderTokenType, providerToken_));
    }
    if (!assignmentPayload_.empty()) {
        block.push_back(ndn::makeBinaryBlock(tlv::AssignmentPayloadType,
                                             assignmentPayload_.begin(),
                                             assignmentPayload_.end()));
    }
    if (policyEpoch_ > 0) {
        block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::VersionType, policyEpoch_));
    }
    if (controllerVersion_) block.push_back(controllerVersion_->wireEncode());
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::AttemptType, attempt_));
    for (const auto& entry : providerEntries_) {
        ndn::Block entryBlock(tlv::SelectionProviderEntryType);
        entryBlock.push_back(ndn::makeStringBlock(tlv::ProviderNameType,
                                                  entry.providerName.toUri()));
        if (!entry.providerTokenHash.empty()) {
            entryBlock.push_back(ndn::makeStringBlock(tlv::ProviderTokenType,
                                                      entry.providerTokenHash));
        }
        if (!entry.assignmentPayload.empty()) {
            entryBlock.push_back(ndn::makeBinaryBlock(tlv::AssignmentPayloadType,
                                                      entry.assignmentPayload.begin(),
                                                      entry.assignmentPayload.end()));
        }
        entryBlock.encode();
        block.push_back(entryBlock);
    }
    if (deploymentPlan_) block.push_back(deploymentPlan_->WireEncode());
    if (selectionDecision_) block.push_back(selectionDecision_->WireEncode());
    if (selectionInputKeyGrant_) block.push_back(selectionInputKeyGrant_->WireEncode());
    if (selectionKeyEnvelope_) block.push_back(*selectionKeyEnvelope_);
    if (compactKeyEnvelopeMode_) block.push_back(ndn::makeNonNegativeIntegerBlock(0xF858, 1));
    if (optionalInlineSignedInput_) {
        ndn::Block inlineInput(0xF85A);
        inlineInput.push_back(ndn::makeNonNegativeIntegerBlock(0xF85B, 1));
        if (inlineSignedInputData_) inlineInput.push_back(*inlineSignedInputData_);
        inlineInput.encode();
        block.push_back(inlineInput);
    }
    if (streamEventKeyGrant_) block.push_back(*streamEventKeyGrant_);
    if (recipientEncryptedAssignment_) block.push_back(recipientEncryptedAssignment_->WireEncode());
    if (collaborationDataflowMetadata_) block.push_back(collaborationDataflowMetadata_->wireEncode());
    block.encode();
    m_wire = block;
    return m_wire;
}

bool ServiceSelectionMessage::WireDecode(const ndn::Block& block) {
    Clear(); // 清除已初始化的值

    if (block.type() != tlv::ServiceSelectionMessageType) {
        return false; // 消息类型不匹配
    }

    block.parse();
    for(auto b : block.elements()){
        if (b.type() == tlv::RequestIDType) {
            requestIDs_.push_back(ndn::readString(b));
        }
        else if (b.type() == tlv::ProviderTokenType) {
            providerToken_ = ndn::readString(b);
        }
        else if (b.type() == tlv::AssignmentPayloadType) {
            assignmentPayload_ = ndn::Buffer(b.value(), b.value_size());
        }
        else if (b.type() == tlv::VersionType) {
            policyEpoch_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::ControllerVersionType) {
            if (controllerVersion_) return false;
            ControllerVersion version;
            if (!version.wireDecode(b)) return false;
            controllerVersion_ = std::move(version);
        }
        else if (b.type() == tlv::AttemptType) {
            attempt_ = ndn::readNonNegativeInteger(b);
            if (attempt_ == 0) return false;
        }
        else if (b.type() == tlv::SelectionProviderEntryType) {
            SelectionProviderEntry entry;
            b.parse();
            for (auto e : b.elements()) {
                if (e.type() == tlv::ProviderNameType) {
                    entry.providerName = ndn::Name(ndn::readString(e));
                }
                else if (e.type() == tlv::ProviderTokenType) {
                    entry.providerTokenHash = ndn::readString(e);
                }
                else if (e.type() == tlv::AssignmentPayloadType) {
                    entry.assignmentPayload = ndn::Buffer(e.value(), e.value_size());
                }
            }
            if (!entry.providerName.empty()) {
                providerEntries_.push_back(entry);
            }
        }
        else if (b.type() == tlv::DeploymentPlanType) {
            DeploymentPlan plan;
            if (!plan.WireDecode(b)) return false;
            deploymentPlan_ = std::move(plan);
        }
        else if (b.type() == tlv::SelectionDecisionType) {
            SelectionDecision decision;
            if (!decision.WireDecode(b)) return false;
            selectionDecision_ = std::move(decision);
        }
        else if (b.type() == tlv::SelectionInputKeyGrantType) {
            SelectionInputKeyGrant grant;
            if (!grant.WireDecode(b)) return false;
            selectionInputKeyGrant_ = std::move(grant);
        }
        else if (b.type() == tlv::SelectionKeyEnvelopeType) {
            if (selectionKeyEnvelope_) return false;
            selectionKeyEnvelope_ = cloneOpaqueContainer(
                b, tlv::SelectionKeyEnvelopeType);
        }
        else if (b.type() == 0xF858) {
            if (compactKeyEnvelopeMode_ || b != ndn::makeNonNegativeIntegerBlock(0xF858, 1)) return false;
            compactKeyEnvelopeMode_ = true;
        }
        else if (b.type() == 0xF85A) {
            if (optionalInlineSignedInput_) return false;
            try {
                b.parse();
                const auto& fields = b.elements();
                if ((fields.size() != 1 && fields.size() != 2) ||
                    fields[0] != ndn::makeNonNegativeIntegerBlock(0xF85B, 1)) return false;
                optionalInlineSignedInput_ = true;
                if (fields.size() == 2) setInlineSignedInputData(fields[1]);
            }
            catch (const std::exception&) { Clear(); return false; }
        }
        else if (b.type() == tlv::StreamEventKeyGrantType) {
            b.parse();
            if (b.elements().size() != 1 ||
                b.elements().front().type() != tlv::HybridMessageEnvelopeType) {
                return false;
            }
            HybridMessageEnvelope envelope;
            if (!envelope.WireDecode(b.elements().front())) return false;
            auto wrapper = ndn::Block(tlv::StreamEventKeyGrantType);
            wrapper.push_back(b.elements().front());
            wrapper.encode();
            streamEventKeyGrant_ = std::move(wrapper);
        }
        else if (b.type() == tlv::RecipientEncryptedAssignmentType) {
            RecipientEncryptedAssignment assignment;
            if (!assignment.WireDecode(b)) return false;
            recipientEncryptedAssignment_ = std::move(assignment);
        }
        else if (b.type() == 0xF400) {
            if (collaborationDataflowMetadata_) return false;
            try { collaborationDataflowMetadata_ = CollaborationDataflowMetadataV1::wireDecode(b); }
            catch (const std::exception&) { Clear(); return false; }
        }
    }

    return true;
}

CollaborationDataMessage::CollaborationDataMessage() {}

void CollaborationDataMessage::setKeyScope(const std::string& keyScope) {
    keyScope_ = keyScope;
}

void CollaborationDataMessage::setTopic(const ndn::Name& topic) {
    topic_ = topic;
}

void CollaborationDataMessage::setProducerRole(const std::string& role) {
    producerRole_ = role;
}

void CollaborationDataMessage::setSequence(uint64_t sequence) {
    sequence_ = sequence;
}

void CollaborationDataMessage::setPayload(const ndn::Buffer& payload) {
    payload_ = payload;
}

const std::string& CollaborationDataMessage::getKeyScope() const {
    return keyScope_;
}

const ndn::Name& CollaborationDataMessage::getTopic() const {
    return topic_;
}

const std::string& CollaborationDataMessage::getProducerRole() const {
    return producerRole_;
}

uint64_t CollaborationDataMessage::getSequence() const {
    return sequence_;
}

const ndn::Buffer& CollaborationDataMessage::getPayload() const {
    return payload_;
}

void CollaborationDataMessage::Clear() {
    keyScope_.clear();
    topic_.clear();
    producerRole_.clear();
    sequence_ = 0;
    payload_.clear();
    m_wire.reset();
}

ndn::Block CollaborationDataMessage::WireEncode() const {
    if (m_wire.hasWire()) {
        m_wire.reset();
    }
    ndn::Block block(tlv::CollaborationDataMessageType);
    block.push_back(ndn::makeStringBlock(tlv::KeyScopeType, keyScope_));
    block.push_back(ndn::makeStringBlock(tlv::TopicType, topic_.toUri()));
    block.push_back(ndn::makeStringBlock(tlv::ProducerRoleType, producerRole_));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::SequenceType, sequence_));
    block.push_back(ndn::makeBinaryBlock(tlv::PayloadType,
                                         payload_.begin(),
                                         payload_.end()));
    block.encode();
    m_wire = block;
    return m_wire;
}

bool CollaborationDataMessage::WireDecode(const ndn::Block& block) {
    Clear();
    if (block.type() != tlv::CollaborationDataMessageType) {
        return false;
    }
    block.parse();
    for (auto b : block.elements()) {
        if (b.type() == tlv::KeyScopeType) {
            keyScope_ = ndn::readString(b);
        }
        else if (b.type() == tlv::TopicType) {
            topic_ = ndn::Name(ndn::readString(b));
        }
        else if (b.type() == tlv::ProducerRoleType) {
            producerRole_ = ndn::readString(b);
        }
        else if (b.type() == tlv::SequenceType) {
            sequence_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::PayloadType) {
            payload_ = ndn::Buffer(b.value(), b.value_size());
        }
    }
    return true;
}

HybridMessageEnvelope::HybridMessageEnvelope() {}

void HybridMessageEnvelope::setVersion(size_t version) { version_ = version; }
void HybridMessageEnvelope::setAlgorithm(const std::string& algorithm) { algorithm_ = algorithm; }
void HybridMessageEnvelope::setKeyId(const std::string& keyId) { keyId_ = keyId; }
void HybridMessageEnvelope::setEpochId(const std::string& epochId) { epochId_ = epochId; }
void HybridMessageEnvelope::setMessageType(const std::string& messageType) { messageType_ = messageType; }
void HybridMessageEnvelope::setNonce(const ndn::Buffer& nonce) { nonce_ = nonce; }
void HybridMessageEnvelope::setCipherText(const ndn::Buffer& cipherText) { cipherText_ = cipherText; }
void HybridMessageEnvelope::setCipherText(ndn::Buffer&& cipherText) { cipherText_ = std::move(cipherText); }
void HybridMessageEnvelope::setAuthTag(const ndn::Buffer& authTag) { authTag_ = authTag; }
void HybridMessageEnvelope::setWrappedMessageKey(const ndn::Buffer& wrappedMessageKey) { wrappedMessageKey_ = wrappedMessageKey; }

size_t HybridMessageEnvelope::getVersion() const { return version_; }
const std::string& HybridMessageEnvelope::getAlgorithm() const { return algorithm_; }
const std::string& HybridMessageEnvelope::getKeyId() const { return keyId_; }
const std::string& HybridMessageEnvelope::getEpochId() const { return epochId_; }
const std::string& HybridMessageEnvelope::getMessageType() const { return messageType_; }
const ndn::Buffer& HybridMessageEnvelope::getNonce() const { return nonce_; }
const ndn::Buffer& HybridMessageEnvelope::getCipherText() const { return cipherText_; }
const ndn::Buffer& HybridMessageEnvelope::getAuthTag() const { return authTag_; }
const ndn::Buffer& HybridMessageEnvelope::getWrappedMessageKey() const { return wrappedMessageKey_; }
bool HybridMessageEnvelope::hasWrappedMessageKey() const { return !wrappedMessageKey_.empty(); }

void HybridMessageEnvelope::Clear() {
    version_ = 2;
    algorithm_ = "AES-256-GCM";
    keyId_.clear();
    epochId_.clear();
    messageType_.clear();
    nonce_.clear();
    cipherText_.clear();
    authTag_.clear();
    wrappedMessageKey_.clear();
    m_wire.reset();
}

ndn::Block HybridMessageEnvelope::WireEncode() const {
    if (version_ == 3) {
        ndn::Buffer bytes;
        const bool compact = decodeFixedHex(keyId_, 8, bytes) &&
                             hexEncodeBytes(bytes.data(), 8) == keyId_;
        const bool full = keyId_.size() > 1 && keyId_.front() == '/' &&
                          ndn::Name(keyId_).toUri(ndn::name::UriFormat::CANONICAL) == keyId_;
        if (hybridAlgorithmCode(algorithm_) != 1 || hybridMessageTypeCode(messageType_) == 0 ||
            (!compact && !full) ||
            !decodeFixedHex(epochId_, 8, bytes) || hexEncodeBytes(bytes.data(), 8) != epochId_ ||
            nonce_.size() != HybridMessageCrypto::NONCE_SIZE ||
            authTag_.size() != HybridMessageCrypto::TAG_SIZE || cipherText_.empty()) {
            throw std::invalid_argument("invalid v3 envelope");
        }
    }
    if (m_wire.hasWire()) {
        m_wire.reset();
    }
    ndn::Block block(tlv::HybridMessageEnvelopeType);
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::VersionType, version_));
    if (version_ >= 2 && hybridAlgorithmCode(algorithm_) != 0) {
        block.push_back(ndn::makeNonNegativeIntegerBlock(
            tlv::AlgorithmType, hybridAlgorithmCode(algorithm_)));
    }
    else {
        block.push_back(ndn::makeStringBlock(tlv::AlgorithmType, algorithm_));
    }
    if (version_ >= 2) {
        ndn::Buffer compactKey;
        if (!decodeFixedHex(hybridCompactKeyId(keyId_), 8, compactKey)) {
            compactKey.resize(8, 0);
        }
        block.push_back(ndn::makeBinaryBlock(tlv::KeyIdType,
                                             compactKey.begin(), compactKey.end()));
        ndn::Buffer compactEpoch;
        if (decodeFixedHex(epochId_, 8, compactEpoch)) {
            block.push_back(ndn::makeBinaryBlock(tlv::EpochIdType,
                                                 compactEpoch.begin(), compactEpoch.end()));
        }
        else {
            block.push_back(ndn::makeStringBlock(tlv::EpochIdType, epochId_));
        }
        const auto messageTypeCode = hybridMessageTypeCode(messageType_);
        if (messageTypeCode != 0) {
            block.push_back(ndn::makeNonNegativeIntegerBlock(
                tlv::MessageTypeType, messageTypeCode));
        }
        else {
            block.push_back(ndn::makeStringBlock(tlv::MessageTypeType, messageType_));
        }
    }
    else {
        block.push_back(ndn::makeStringBlock(tlv::KeyIdType, keyId_));
        block.push_back(ndn::makeStringBlock(tlv::EpochIdType, epochId_));
        block.push_back(ndn::makeStringBlock(tlv::MessageTypeType, messageType_));
    }
    // A stream-key grant reuses the HybridMessageEnvelope container for its
    // recipient-wrapped key, but is not an AEAD payload.  Do not manufacture
    // dummy nonce/ciphertext/tag bytes: those fields are required only for an
    // encrypted application message.
    const bool isStreamGrant = messageType_ == "STREAM-GRANT";
    if (!isStreamGrant) {
        block.push_back(ndn::makeBinaryBlock(tlv::NonceType, nonce_.begin(), nonce_.end()));
        block.push_back(ndn::makeBinaryBlock(tlv::CipherTextType, cipherText_.begin(), cipherText_.end()));
        block.push_back(ndn::makeBinaryBlock(tlv::AuthTagType, authTag_.begin(), authTag_.end()));
    }
    if (!wrappedMessageKey_.empty()) {
        block.push_back(ndn::makeBinaryBlock(tlv::WrappedMessageKeyType,
                                             wrappedMessageKey_.begin(),
                                             wrappedMessageKey_.end()));
    }
    block.encode();
    m_wire = block;
    return m_wire;
}

bool
HybridMessageEnvelope::WireDecode(const ndn::Block& block)
{
  return decodeEnvelope(block, false);
}

bool
HybridMessageEnvelope::wireDecodeV3(const ndn::Block& block)
{
  Clear();
  try {
    HybridMessageEnvelope candidate;
    if (!candidate.decodeEnvelope(block, true) || candidate.WireEncode() != block) {
      return false;
    }
    *this = std::move(candidate);
    return true;
  }
  catch (const std::exception&) {
    return false;
  }
}

bool
HybridMessageEnvelope::decodeEnvelope(const ndn::Block& block, bool requireV3)
{
    Clear();
    if (block.type() != tlv::HybridMessageEnvelopeType) {
        return false;
    }
    block.parse();
    bool seenVersion = false;
    for (auto b : block.elements()) {
        if (b.type() == tlv::VersionType) {
            if (seenVersion) return false;
            seenVersion = true;
            version_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::AlgorithmType) {
            if (version_ >= 2 && b.value_size() <= 2 && b.value_size() > 0 &&
                b.value()[0] <= 4) {
                algorithm_ = hybridAlgorithmFromCode(ndn::readNonNegativeInteger(b));
            }
            else {
                algorithm_ = ndn::readString(b);
            }
        }
        else if (b.type() == tlv::KeyIdType) {
            if (version_ >= 2 && b.value_size() == 8) {
                keyId_ = hexEncodeBytes(b.value(), b.value_size());
            }
            else {
                keyId_ = ndn::readString(b);
            }
        }
        else if (b.type() == tlv::EpochIdType) {
            if (version_ >= 2 && b.value_size() == 8) {
                epochId_ = hexEncodeBytes(b.value(), b.value_size());
            }
            else {
                epochId_ = ndn::readString(b);
            }
        }
        else if (b.type() == tlv::MessageTypeType) {
            if (version_ >= 2 && b.value_size() <= 2 && b.value_size() > 0 &&
                b.value()[0] <= 4) {
                messageType_ = hybridMessageTypeFromCode(ndn::readNonNegativeInteger(b));
            }
            else {
                messageType_ = ndn::readString(b);
            }
        }
        else if (b.type() == tlv::NonceType) {
            nonce_ = ndn::Buffer(b.value(), b.value_size());
        }
        else if (b.type() == tlv::CipherTextType) {
            cipherText_ = ndn::Buffer(b.value(), b.value_size());
        }
        else if (b.type() == tlv::AuthTagType) {
            authTag_ = ndn::Buffer(b.value(), b.value_size());
        }
        else if (b.type() == tlv::WrappedMessageKeyType) {
            wrappedMessageKey_ = ndn::Buffer(b.value(), b.value_size());
        }
    }
    const bool isStreamGrant = messageType_ == "STREAM-GRANT";
    const bool common = (requireV3 ? version_ == 3 : (version_ == 1 || version_ == 2)) &&
                        !algorithm_.empty() && !keyId_.empty() &&
                        !epochId_.empty();
    if (isStreamGrant) {
        return common && algorithm_ == "RSA-OAEP" &&
               !wrappedMessageKey_.empty() && nonce_.empty() &&
               cipherText_.empty() && authTag_.empty();
    }
    return common && algorithm_ == "AES-256-GCM" && !nonce_.empty() &&
           !cipherText_.empty() && !authTag_.empty();
}

PermissionEntry::PermissionEntry() {}

void PermissionEntry::setProviderName(const std::string& providerName) {
    providerName_ = providerName;
}

void PermissionEntry::setServiceName(const std::string& serviceName) {
    serviceName_ = serviceName;
}

void PermissionEntry::setToken(const std::string& token) {
    token_ = token;
}

void PermissionEntry::setTtl(size_t ttl) {
    ttl_ = ttl;
}

void PermissionEntry::setVersion(size_t version) {
    version_ = version;
}

const std::string& PermissionEntry::getProviderName() const {
    return providerName_;
}

const std::string& PermissionEntry::getServiceName() const {
    return serviceName_;
}

const std::string& PermissionEntry::getToken() const {
    return token_;
}

size_t PermissionEntry::getTtl() const {
    return ttl_;
}

size_t PermissionEntry::getVersion() const {
    return version_;
}

std::string PermissionEntry::toString() const {
    return "PermissionEntry{providerName=" + providerName_ +
           ", serviceName=" + serviceName_ +
           ", tokenPresent=" + std::to_string(!token_.empty()) +
           ", ttl=" + std::to_string(ttl_) +
           ", version=" + std::to_string(version_) + "}";
}

void PermissionEntry::Clear() {
    providerName_.clear();
    serviceName_.clear();
    token_.clear();
    ttl_ = 0;
    version_ = 1;
    m_wire.reset();
}

ndn::Block PermissionEntry::WireEncode() const {
    if (m_wire.hasWire()) {
        m_wire.reset();
    }

    ndn::Block block(tlv::PermissionEntryType);
    block.push_back(ndn::makeStringBlock(tlv::ProviderNameType, providerName_));
    block.push_back(ndn::makeStringBlock(tlv::ServiceNameType, serviceName_));
    block.push_back(ndn::makeStringBlock(tlv::TokenType, token_));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::TtlType, ttl_));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::VersionType, version_));
    block.encode();
    m_wire = block;
    return m_wire;
}

bool PermissionEntry::WireDecode(const ndn::Block& block) {
    Clear();

    if (block.type() != tlv::PermissionEntryType) {
        return false;
    }

    block.parse();
    for (auto b : block.elements()) {
        if (b.type() == tlv::ProviderNameType) {
            providerName_ = ndn::readString(b);
        }
        else if (b.type() == tlv::ServiceNameType) {
            serviceName_ = ndn::readString(b);
        }
        else if (b.type() == tlv::TokenType) {
            token_ = ndn::readString(b);
        }
        else if (b.type() == tlv::TtlType) {
            ttl_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::VersionType) {
            version_ = ndn::readNonNegativeInteger(b);
        }
    }

    return true;
}

PermissionResponse::PermissionResponse() {}

void PermissionResponse::setTargetIdentity(const std::string& targetIdentity) {
    targetIdentity_ = targetIdentity;
}

void PermissionResponse::setPermissionKind(size_t permissionKind) {
    permissionKind_ = permissionKind;
}

void PermissionResponse::setPolicyEpoch(size_t policyEpoch) {
    policyEpoch_ = policyEpoch;
}

void PermissionResponse::setControllerVersion(const ControllerVersion& version) {
    if (!version.isValid()) {
        throw std::invalid_argument("PermissionResponse requires a non-zero ControllerVersion");
    }
    controllerVersion_ = version;
}

void PermissionResponse::setEntries(const std::vector<PermissionEntry>& entries) {
    entries_ = entries;
}

void PermissionResponse::addEntry(const PermissionEntry& entry) {
    entries_.push_back(entry);
}

const std::string& PermissionResponse::getTargetIdentity() const {
    return targetIdentity_;
}

size_t PermissionResponse::getPermissionKind() const {
    return permissionKind_;
}

size_t PermissionResponse::getPolicyEpoch() const {
    return policyEpoch_;
}

bool PermissionResponse::hasControllerVersion() const {
    return controllerVersion_.has_value();
}

const ControllerVersion& PermissionResponse::getControllerVersion() const {
    if (!controllerVersion_) {
        throw std::logic_error("permission response has no ControllerVersion");
    }
    return *controllerVersion_;
}

const std::vector<PermissionEntry>& PermissionResponse::getEntries() const {
    return entries_;
}

std::string PermissionResponse::toString() const {
    std::string result = "PermissionResponse{targetIdentity=" + targetIdentity_ +
                         ", permissionKind=" + std::to_string(permissionKind_) +
                         ", policyEpoch=" + std::to_string(policyEpoch_) +
                         ", entries=[";
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (i > 0) {
            result += ", ";
        }
        result += entries_[i].toString();
    }
    result += "]}";
    return result;
}

void PermissionResponse::Clear() {
    targetIdentity_.clear();
    permissionKind_ = tlv::UserPermission;
    policyEpoch_ = 1;
    controllerVersion_.reset();
    entries_.clear();
    m_wire.reset();
}

ndn::Block PermissionResponse::WireEncode() const {
    if (m_wire.hasWire()) {
        m_wire.reset();
    }

    ndn::Block block(tlv::PermissionResponseType);
    block.push_back(ndn::makeStringBlock(tlv::TargetIdentityType, targetIdentity_));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::PermissionKindType, permissionKind_));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::VersionType, policyEpoch_));
    if (controllerVersion_) {
        block.push_back(controllerVersion_->wireEncode());
    }
    for (const auto& entry : entries_) {
        block.push_back(entry.WireEncode());
    }
    block.encode();
    m_wire = block;
    return m_wire;
}

bool PermissionResponse::WireDecode(const ndn::Block& block) {
    Clear();

    if (block.type() != tlv::PermissionResponseType) {
        return false;
    }

    block.parse();
    for (auto b : block.elements()) {
        if (b.type() == tlv::TargetIdentityType) {
            targetIdentity_ = ndn::readString(b);
        }
        else if (b.type() == tlv::PermissionKindType) {
            permissionKind_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::VersionType) {
            policyEpoch_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::ControllerVersionType) {
            if (controllerVersion_) return false;
            ControllerVersion version;
            if (!version.wireDecode(b)) return false;
            controllerVersion_ = std::move(version);
        }
        else if (b.type() == tlv::PermissionEntryType) {
            PermissionEntry entry;
            if (entry.WireDecode(b)) {
                entries_.push_back(entry);
            }
        }
    }

    return true;
}

PolicyManifest::PolicyManifest() {}

void PolicyManifest::setPolicyEpoch(size_t policyEpoch) { policyEpoch_ = policyEpoch; }
void PolicyManifest::setControllerVersion(const ControllerVersion& version)
{
    if (!version.isValid()) {
        throw std::invalid_argument("PolicyManifest requires a non-zero ControllerVersion");
    }
    controllerVersion_ = version;
}
void PolicyManifest::setValidFromMs(uint64_t validFromMs) { validFromMs_ = validFromMs; }
void PolicyManifest::setGracePeriodMs(uint64_t gracePeriodMs) { gracePeriodMs_ = gracePeriodMs; }
void PolicyManifest::setRequiredKeyEpoch(size_t requiredKeyEpoch) { requiredKeyEpoch_ = requiredKeyEpoch; }

size_t PolicyManifest::getPolicyEpoch() const { return policyEpoch_; }
bool PolicyManifest::hasControllerVersion() const { return controllerVersion_.has_value(); }
const ControllerVersion& PolicyManifest::getControllerVersion() const
{
    if (!controllerVersion_) {
        throw std::logic_error("policy manifest has no ControllerVersion");
    }
    return *controllerVersion_;
}
uint64_t PolicyManifest::getValidFromMs() const { return validFromMs_; }
uint64_t PolicyManifest::getGracePeriodMs() const { return gracePeriodMs_; }
size_t PolicyManifest::getRequiredKeyEpoch() const { return requiredKeyEpoch_; }

std::string PolicyManifest::toString() const {
    return "PolicyManifest{policyEpoch=" + std::to_string(policyEpoch_) +
           ", validFromMs=" + std::to_string(validFromMs_) +
           ", gracePeriodMs=" + std::to_string(gracePeriodMs_) +
           ", requiredKeyEpoch=" + std::to_string(requiredKeyEpoch_) + "}";
}

void PolicyManifest::Clear() {
    policyEpoch_ = 1;
    validFromMs_ = 0;
    gracePeriodMs_ = 0;
    requiredKeyEpoch_ = 1;
    controllerVersion_.reset();
    m_wire.reset();
}

ndn::Block PolicyManifest::WireEncode() const {
    if (m_wire.hasWire()) {
        m_wire.reset();
    }
    ndn::Block block(tlv::PolicyManifestType);
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::VersionType, policyEpoch_));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::ValidFromType, validFromMs_));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::GracePeriodMsType, gracePeriodMs_));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::RequiredKeyEpochType, requiredKeyEpoch_));
    if (controllerVersion_) {
        block.push_back(controllerVersion_->wireEncode());
    }
    block.encode();
    m_wire = block;
    return m_wire;
}

bool PolicyManifest::WireDecode(const ndn::Block& block) {
    Clear();
    if (block.type() != tlv::PolicyManifestType) {
        return false;
    }
    block.parse();
    for (auto b : block.elements()) {
        if (b.type() == tlv::VersionType) {
            policyEpoch_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::ValidFromType) {
            validFromMs_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::GracePeriodMsType) {
            gracePeriodMs_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::RequiredKeyEpochType) {
            requiredKeyEpoch_ = ndn::readNonNegativeInteger(b);
        }
        else if (b.type() == tlv::ControllerVersionType) {
            if (controllerVersion_) return false;
            ControllerVersion version;
            if (!version.wireDecode(b)) return false;
            controllerVersion_ = std::move(version);
        }
    }
    return policyEpoch_ > 0 && requiredKeyEpoch_ > 0;
}

EncryptedPermissionResponse::EncryptedPermissionResponse() {}

void EncryptedPermissionResponse::setRecipientCertName(const std::string& recipientCertName) {
    recipientCertName_ = recipientCertName;
}

void EncryptedPermissionResponse::setAlgorithm(const std::string& algorithm) {
    algorithm_ = algorithm;
}

void EncryptedPermissionResponse::setEncryptedAesKey(const ndn::Buffer& encryptedAesKey) {
    encryptedAesKey_ = encryptedAesKey;
}

void EncryptedPermissionResponse::setIv(const ndn::Buffer& iv) {
    iv_ = iv;
}

void EncryptedPermissionResponse::setCipherText(const ndn::Buffer& cipherText) {
    cipherText_ = cipherText;
}

const std::string& EncryptedPermissionResponse::getRecipientCertName() const {
    return recipientCertName_;
}

const std::string& EncryptedPermissionResponse::getAlgorithm() const {
    return algorithm_;
}

const ndn::Buffer& EncryptedPermissionResponse::getEncryptedAesKey() const {
    return encryptedAesKey_;
}

const ndn::Buffer& EncryptedPermissionResponse::getIv() const {
    return iv_;
}

const ndn::Buffer& EncryptedPermissionResponse::getCipherText() const {
    return cipherText_;
}

std::string EncryptedPermissionResponse::toString() const {
    return "EncryptedPermissionResponse{recipientCertName=" + recipientCertName_ +
           ", algorithm=" + algorithm_ +
           ", encryptedAesKeySize=" + std::to_string(encryptedAesKey_.size()) +
           ", ivSize=" + std::to_string(iv_.size()) +
           ", cipherTextSize=" + std::to_string(cipherText_.size()) + "}";
}

void EncryptedPermissionResponse::Clear() {
    recipientCertName_.clear();
    algorithm_.clear();
    encryptedAesKey_.clear();
    iv_.clear();
    cipherText_.clear();
    m_wire.reset();
}

ndn::Block EncryptedPermissionResponse::WireEncode() const {
    if (m_wire.hasWire()) {
        m_wire.reset();
    }

    ndn::Block block(tlv::EncryptedPermissionResponseType);
    block.push_back(ndn::makeStringBlock(tlv::RecipientCertNameType, recipientCertName_));
    block.push_back(ndn::makeStringBlock(tlv::AlgorithmType, algorithm_));
    block.push_back(ndn::makeBinaryBlock(tlv::EncryptedAesKeyType,
                                         encryptedAesKey_.begin(),
                                         encryptedAesKey_.end()));
    block.push_back(ndn::makeBinaryBlock(tlv::IvType, iv_.begin(), iv_.end()));
    block.push_back(ndn::makeBinaryBlock(tlv::CipherTextType,
                                         cipherText_.begin(),
                                         cipherText_.end()));
    block.encode();
    m_wire = block;
    return m_wire;
}

bool EncryptedPermissionResponse::WireDecode(const ndn::Block& block) {
    Clear();

    if (block.type() != tlv::EncryptedPermissionResponseType) {
        return false;
    }

    block.parse();
    for (auto b : block.elements()) {
        if (b.type() == tlv::RecipientCertNameType) {
            recipientCertName_ = ndn::readString(b);
        }
        else if (b.type() == tlv::AlgorithmType) {
            algorithm_ = ndn::readString(b);
        }
        else if (b.type() == tlv::EncryptedAesKeyType) {
            encryptedAesKey_ = ndn::Buffer(b.value(), b.value_size());
        }
        else if (b.type() == tlv::IvType) {
            iv_ = ndn::Buffer(b.value(), b.value_size());
        }
        else if (b.type() == tlv::CipherTextType) {
            cipherText_ = ndn::Buffer(b.value(), b.value_size());
        }
    }

    return true;
}

} // namespace ndn_service_framework
