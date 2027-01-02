#include "NDNSFMessages.hpp"
#include "HybridMessageCrypto.hpp"

#include <ndn-cxx/encoding/block-helpers.hpp>

#include <stdexcept>

namespace ndn_service_framework {
namespace {

void
requireField(bool ok)
{
  if (!ok) {
    throw std::invalid_argument("invalid v3 invocation field");
  }
}

void
appendToken(ndn::Block& block, uint32_t type, const std::string& token)
{
  requireField(token.size() == 32 &&
               token.find_first_not_of("0123456789abcdef") == std::string::npos);
  block.push_back(ndn::makeStringBlock(type, token));
}

void
appendAuthorization(ndn::Block& block, size_t policy,
                    const std::optional<ControllerVersion>& version)
{
  requireField(version && version->isValid());
  if (policy != 0) {
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::VersionType, policy));
  }
  block.push_back(version->wireEncode());
}

void
appendExternal(ndn::Block& block, const ExternalPayload& ref, bool result)
{
  requireField(!ref.name.empty() && ref.key.size() == HybridMessageCrypto::MESSAGE_KEY_SIZE);
  // Name::wireEncode may return the original wire without normalizing its TLV headers.
  const auto canonical = [] (const ndn::Block& b) {
    return b.size() == ndn::tlv::sizeOfVarNumber(b.type()) +
                       ndn::tlv::sizeOfVarNumber(b.value_size()) + b.value_size();
  };
  requireField(canonical(ref.name.wireEncode()));
  for (const auto& component : ref.name) {
    requireField(canonical(component));
  }
  block.push_back(ndn::Block(result ? tlv::ResultNameType : tlv::InputDataNameType,
                             ref.name.wireEncode()));
  block.push_back(ndn::makeBinaryBlock(result ? tlv::ResultEncryptionKeyType :
                                      tlv::InputEncryptionKeyType, ref.key));
}

// Each field is consumed at most once. The final canonical encoding check also
// rejects non-minimal integers and aliases inside nested wire objects.
class Fields
{
public:
  explicit
  Fields(const ndn::Block& block)
    : m_block(block)
  {
    block.parse();
  }

  bool
  has(uint32_t type) const
  {
    return m_index < m_block.elements().size() && m_block.elements()[m_index].type() == type;
  }

  const ndn::Block&
  take(uint32_t type)
  {
    requireField(has(type));
    return m_block.elements()[m_index++];
  }

  uint64_t
  number(uint32_t type)
  {
    return ndn::readNonNegativeInteger(take(type));
  }

  std::string
  token(uint32_t type)
  {
    const auto& b = take(type);
    requireField(b.value_size() == 32);
    return ndn::readString(b);
  }

  ndn::Buffer
  bytes(uint32_t type)
  {
    const auto& b = take(type);
    return ndn::Buffer(b.value(), b.value_size());
  }

  template<typename Message>
  void
  readAuthorization(Message& message)
  {
    if (has(tlv::VersionType)) {
      message.setPolicyEpoch(number(tlv::VersionType));
    }
    ControllerVersion version;
    requireField(version.wireDecode(take(tlv::ControllerVersionType)));
    message.setControllerVersion(version);
  }

  template<typename Message>
  void
  readExternal(Message& message, bool result)
  {
    const auto type = result ? tlv::ResultNameType : tlv::InputDataNameType;
    if (has(type)) {
      const auto& name = take(type);
      const auto& key = take(result ? tlv::ResultEncryptionKeyType : tlv::InputEncryptionKeyType);
      requireField(key.value_size() == HybridMessageCrypto::MESSAGE_KEY_SIZE);
      message.setExternalPayload({ndn::Name(name.blockFromValue()),
                                  ndn::Buffer(key.value(), key.value_size())});
    }
  }

  bool
  done() const
  {
    return m_index == m_block.elements().size();
  }

private:
  const ndn::Block& m_block;
  size_t m_index = 0;
};

template<typename Message, typename Parse>
bool
decode(Message& out, const ndn::Block& block, uint32_t type, Parse parse)
{
  out.Clear();
  try {
    requireField(block.type() == type && block.hasWire());
    Message candidate;
    Fields fields(block);
    parse(candidate, fields);
    requireField(fields.done() && candidate.wireEncodeV3() == block);
    out = candidate;
    return true;
  }
  catch (const std::exception&) {
    out.Clear();
    return false;
  }
}

} // namespace

ndn::Block
RequestMessage::wireEncodeV3() const
{
  requireField(tokens_.empty() && !userEncryptionCertificate_ && !userSecurityProfile_ &&
               !encryptedRequestInput_ && !requestSecurityBinding_ && !streamRequestOptions_);
  const bool targeted = requestMode_ != tlv::NormalRequest;
  requireField(requestMode_ <= tlv::TargetedBootstrapRequest && strategy_ <= tlv::AllSelected &&
               targeted == !targetProvider_.empty() &&
               (requestMode_ == tlv::TargetedRequest) == !providerToken_.empty());
  requireField((targeted || (!payloadBlock_ && !m_external)) && !(payloadBlock_ && m_external));

  ndn::Block block(tlv::RequestMessageType);
  appendToken(block, tlv::UserTokenType, userToken_);
  block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::StrategyType, strategy_));
  if (!providerToken_.empty()) {
    appendToken(block, tlv::ProviderTokenType, providerToken_);
  }
  if (targeted) {
    block.push_back(ndn::makeStringBlock(tlv::ProviderNameType,
                        targetProvider_.toUri(ndn::name::UriFormat::CANONICAL)));
  }
  if (payloadBlock_) {
    block.push_back(ndn::makeBinaryBlock(tlv::InputDataType, payloadBlock_->value_bytes()));
  }
  if (m_external) {
    appendExternal(block, *m_external, false);
  }
  if (m_discoveryPayload) {
    block.push_back(ndn::makeBinaryBlock(tlv::PayloadType, *m_discoveryPayload));
  }
  if (targeted) {
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::RequestModeType, requestMode_));
  }
  appendAuthorization(block, policyEpoch_, controllerVersion_);
  if (deploymentIntent_) {
    block.push_back(deploymentIntent_->WireEncode());
  }
  if (requestCapabilities_) {
    block.push_back(requestCapabilities_->WireEncode());
  }
  if (conversationContinuation_) {
    block.push_back(conversationContinuation_->wireEncode());
  }
  block.encode();
  return block;
}

bool
RequestMessage::wireDecodeV3(const ndn::Block& block)
{
  return decode(*this, block, tlv::RequestMessageType, [] (RequestMessage& m, Fields& f) {
    m.m_invocationV3 = true;
    m.setUserToken(f.token(tlv::UserTokenType));
    m.setStrategy(f.number(tlv::StrategyType));
    if (f.has(tlv::ProviderTokenType)) {
      m.setProviderToken(f.token(tlv::ProviderTokenType));
    }
    if (f.has(tlv::ProviderNameType)) {
      m.setTargetProvider(ndn::Name(ndn::readString(f.take(tlv::ProviderNameType))));
    }
    if (f.has(tlv::InputDataType)) {
      auto input = f.bytes(tlv::InputDataType);
      m.setPayload(input, input.size());
    }
    f.readExternal(m, false);
    if (f.has(tlv::PayloadType)) {
      const auto& data = f.take(tlv::PayloadType);
      requireField(data.value_size() <= MAX_DISCOVERY_PAYLOAD_SIZE);
      m.setDiscoveryPayload(ndn::Buffer(data.value(), data.value_size()));
    }
    if (f.has(tlv::RequestModeType)) {
      m.setRequestMode(f.number(tlv::RequestModeType));
    }
    f.readAuthorization(m);
    if (f.has(tlv::DeploymentIntentType)) {
      DeploymentIntent intent;
      requireField(intent.WireDecode(f.take(tlv::DeploymentIntentType)));
      m.setDeploymentIntent(intent);
    }
    if (f.has(tlv::RequestCapabilitiesType)) {
      RequestCapabilities caps;
      requireField(caps.WireDecode(f.take(tlv::RequestCapabilitiesType)));
      m.setRequestCapabilities(caps);
    }
    if (f.has(tlv::ConversationContinuationType)) {
      ConversationContinuationOptions continuation;
      requireField(continuation.wireDecode(f.take(tlv::ConversationContinuationType)));
      m.setConversationContinuation(continuation);
    }
  });
}

void
RequestAckMessage::setAckMetaData(const ndn::Buffer& data)
{
  setPayloadBlock(ndn::makeBinaryBlock(tlv::PayloadType, data));
}

ndn::Block
RequestAckMessage::wireEncodeV3() const
{
  requireField(status_ && !providerEncryptionCertificate_ && !providerSecurityProfile_ &&
               !selectionInputKeyOffer_);
  ndn::Block block(tlv::RequestAckMessageType);
  appendToken(block, tlv::UserTokenType, userToken_);
  appendToken(block, tlv::ProviderTokenType, providerToken_);
  if (payloadBlock_) {
    block.push_back(*payloadBlock_);
  }
  appendAuthorization(block, policyEpoch_, controllerVersion_);
  if (providerCapabilityOffer_) {
    block.push_back(providerCapabilityOffer_->WireEncode());
  }
  if (reservationLease_) {
    block.push_back(reservationLease_->WireEncode());
  }
  block.encode();
  return block;
}

bool
RequestAckMessage::wireDecodeV3(const ndn::Block& block)
{
  return decode(*this, block, tlv::RequestAckMessageType, [] (RequestAckMessage& m, Fields& f) {
    m.setUserToken(f.token(tlv::UserTokenType));
    m.setProviderToken(f.token(tlv::ProviderTokenType));
    if (f.has(tlv::PayloadType)) {
      m.setPayloadBlock(f.take(tlv::PayloadType));
    }
    f.readAuthorization(m);
    if (f.has(tlv::ProviderCapabilityOfferType)) {
      ProviderCapabilityOffer offer;
      requireField(offer.WireDecode(f.take(tlv::ProviderCapabilityOfferType)));
      m.setProviderCapabilityOffer(offer);
    }
    if (f.has(tlv::ReservationLeaseType)) {
      ReservationLease lease;
      requireField(lease.WireDecode(f.take(tlv::ReservationLeaseType)));
      m.setReservationLease(lease);
    }
    m.setStatus(true);
  });
}

ndn::Block
ServiceSelectionMessage::wireEncodeV3() const
{
  requireField(requestIDs_.size() == 1 && attempt_ > 0 && !(m_input && m_external));
  const ndn::Name id(requestIDs_.front());
  requireField(!id.empty() && id.toUri(ndn::name::UriFormat::CANONICAL) == requestIDs_.front());
  requireField(providerEntries_.empty() && !deploymentPlan_ && !selectionDecision_ &&
               !selectionInputKeyGrant_ && !selectionKeyEnvelope_ && !compactKeyEnvelopeMode_ &&
               !optionalInlineSignedInput_ && !inlineSignedInputData_ && !streamEventKeyGrant_ &&
               !recipientEncryptedAssignment_);
  ndn::Block block(tlv::ServiceSelectionMessageType);
  block.push_back(ndn::makeStringBlock(tlv::RequestIDType, requestIDs_.front()));
  appendToken(block, tlv::ProviderTokenType, providerToken_);
  if (m_notSelected) {
    requireField(!m_input && !m_external && assignmentPayload_.empty() &&
                 !collaborationDataflowMetadata_ && attempt_ == 1);
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::StatusType, 0));
  }
  if (m_input) {
    block.push_back(ndn::makeBinaryBlock(tlv::InputDataType, *m_input));
  }
  if (m_external) {
    appendExternal(block, *m_external, false);
  }
  if (!assignmentPayload_.empty()) {
    block.push_back(ndn::makeBinaryBlock(tlv::AssignmentPayloadType, assignmentPayload_));
  }
  appendAuthorization(block, policyEpoch_, controllerVersion_);
  block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::AttemptType, attempt_));
  if (collaborationDataflowMetadata_) {
    block.push_back(collaborationDataflowMetadata_->wireEncode());
  }
  block.encode();
  return block;
}

bool
ServiceSelectionMessage::wireDecodeV3(const ndn::Block& block)
{
  return decode(*this, block, tlv::ServiceSelectionMessageType,
                [] (ServiceSelectionMessage& m, Fields& f) {
    m.setRequestIDs({ndn::readString(f.take(tlv::RequestIDType))});
    m.setProviderToken(f.token(tlv::ProviderTokenType));
    if (f.has(tlv::StatusType)) {
      requireField(f.number(tlv::StatusType) == 0);
      m.setNotSelected();
    }
    if (f.has(tlv::InputDataType)) {
      m.setInput(f.bytes(tlv::InputDataType));
    }
    f.readExternal(m, false);
    if (f.has(tlv::AssignmentPayloadType)) {
      m.setAssignmentPayload(f.bytes(tlv::AssignmentPayloadType));
    }
    f.readAuthorization(m);
    m.setAttempt(f.number(tlv::AttemptType));
    if (f.has(0xF400)) {
      m.setCollaborationDataflowMetadata(CollaborationDataflowMetadataV1::wireDecode(f.take(0xF400)));
    }
  });
}

ndn::Block
ResponseMessage::wireEncodeV3() const
{
  requireField(tokens_.empty() && !aeadEnvelope_ && !streamCompletion_ &&
               !providerSecurityProfile_ && !(payloadBlock_ && m_external) &&
               (!status_ || errorInfo_.empty()) && m_attempt > 0 &&
               (m_boot == 0) == (m_generation == 0) && (m_boot == 0 || m_attempt == 1));
  ndn::Block block(tlv::ResponseMessageType);
  block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::StatusType, status_));
  appendToken(block, tlv::UserTokenType, userToken_);
  if (payloadBlock_) {
    block.push_back(*payloadBlock_);
  }
  if (m_external) {
    appendExternal(block, *m_external, true);
  }
  if (!errorInfo_.empty()) {
    block.push_back(ndn::makeStringBlock(tlv::ErrorInfoType, errorInfo_));
  }
  if (m_batch) {
    requireField(m_boot != 0 && m_batch->expiresAtMs != 0 &&
                 !m_batch->providerTokens.empty() && m_batch->providerTokens.size() <= 256);
    ndn::Block batch(tlv::ProviderTokenBatchType);
    batch.push_back(ndn::makeNonNegativeIntegerBlock(tlv::ExpiresAtMsType, m_batch->expiresAtMs));
    std::set<std::string> unique;
    for (const auto& token : m_batch->providerTokens) {
      appendToken(batch, tlv::ProviderTokenType, token);
      requireField(unique.insert(token).second);
    }
    batch.encode();
    block.push_back(batch);
  }
  appendAuthorization(block, policyEpoch_, controllerVersion_);
  block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::AttemptType, m_attempt));
  if (m_boot != 0) {
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::ProviderBootEpochType, m_boot));
    block.push_back(ndn::makeNonNegativeIntegerBlock(tlv::RegistrationGenerationType, m_generation));
  }
  block.encode();
  return block;
}

bool
ResponseMessage::wireDecodeV3(const ndn::Block& block)
{
  return decode(*this, block, tlv::ResponseMessageType, [] (ResponseMessage& m, Fields& f) {
    const auto status = f.number(tlv::StatusType);
    requireField(status <= 1);
    m.setStatus(status == 1);
    m.setUserToken(f.token(tlv::UserTokenType));
    if (f.has(tlv::PayloadType)) {
      m.setPayloadBlock(f.take(tlv::PayloadType));
    }
    f.readExternal(m, true);
    if (f.has(tlv::ErrorInfoType)) {
      m.setErrorInfo(ndn::readString(f.take(tlv::ErrorInfoType)));
    }
    if (f.has(tlv::ProviderTokenBatchType)) {
      Fields nested(f.take(tlv::ProviderTokenBatchType));
      ProviderTokenBatch batch;
      batch.expiresAtMs = nested.number(tlv::ExpiresAtMsType);
      while (!nested.done()) {
        requireField(batch.providerTokens.size() < 256);
        batch.providerTokens.push_back(nested.token(tlv::ProviderTokenType));
      }
      m.setProviderTokenBatch(batch);
    }
    f.readAuthorization(m);
    m.setAttempt(f.number(tlv::AttemptType));
    if (f.has(tlv::ProviderBootEpochType)) {
      const auto boot = f.number(tlv::ProviderBootEpochType);
      m.setIssuer(boot, f.number(tlv::RegistrationGenerationType));
    }
  });
}

} // namespace ndn_service_framework
