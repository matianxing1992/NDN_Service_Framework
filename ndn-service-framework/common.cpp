#include "common.hpp"

#include <mutex>
#include <ndn-cxx/util/logger.hpp>

#include <ndn-cxx/security/transform/public-key.hpp>
#include <ndn-cxx/security/validity-period.hpp>
#include <ndn-cxx/util/io.hpp>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/property_tree/info_parser.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <limits>
#include <stdexcept>
#include <string>

NDN_LOG_INIT(ndn_service_framework.common);

namespace ndn_service_framework {

template<typename Result, typename Start>
Result
MessageValidator::validateOriginalWireUntil(const std::vector<uint8_t>& wire,
  std::chrono::steady_clock::time_point deadline, Start&& start)
{
  const auto owner = weak_from_this().lock();
  if (wire.empty() || wire.size() > ndn::MAX_NDN_PACKET_SIZE || !owner ||
      deadline <= std::chrono::steady_clock::now() ||
      (m_callbackIo && m_callbackIo->get_executor().running_in_this_thread())) {
    return {};
  }
  const auto control = m_producerPacketValidationControl;
  auto result = std::make_shared<std::optional<Result>>();
  struct PendingSlot
  {
    std::shared_ptr<ProducerPacketValidationControl> control;
    bool counted = false;

    ~PendingSlot()
    {
      if (!counted) {
        return;
      }
      {
        std::lock_guard<std::mutex> lock(control->mutex);
        --control->outstanding;
      }
      control->wake.notify_all();
    }
  };
  auto slot = std::make_shared<PendingSlot>();
  slot->control = control;
  {
    std::lock_guard<std::mutex> lock(control->mutex);
    constexpr size_t MAX_PENDING_VALIDATIONS = 16;
    if (control->stopping || control->outstanding >= MAX_PENDING_VALIDATIONS) {
      return {};
    }
    ++control->outstanding;
    slot->counted = true;
  }
  try {
    const ndn::Block block(ndn::span<const uint8_t>(wire.data(), wire.size()));
    block.parse();
    const ndn::Data data(block);
    if (data.wireEncode().size() != wire.size()) {
      return {};
    }
    start(owner, data, [control, result, slot](Result validated) {
      {
        std::lock_guard<std::mutex> lock(control->mutex);
        if (!control->stopping) {
          result->emplace(std::move(validated));
        }
      }
      control->wake.notify_all();
    });
  }
  catch (const std::exception&) {
    return {};
  }
  std::unique_lock<std::mutex> lock(control->mutex);
  if (!control->wake.wait_until(lock, deadline, [&] {
        return control->stopping || result->has_value();
      }) || control->stopping || std::chrono::steady_clock::now() > deadline) {
    return {};
  }
  return std::move(result->value());
}

bool
MessageValidator::validateProducerPacketWireUntil(
  const std::vector<uint8_t>& wire, const ndn::Name& producer,
  std::chrono::steady_clock::time_point deadline)
{
  if (producer.empty()) {
    return false;
  }
  return validateOriginalWireUntil<bool>(wire, deadline,
    [&producer](const std::shared_ptr<MessageValidator>& owner, const ndn::Data& data,
                auto complete) {
      if (ndn::security::Certificate::isValidName(data.getName())) {
        const ndn::security::Certificate certificate(data);
        if (certificate.getIdentity() != producer || !certificate.getValidityPeriod().isValid()) {
          complete(false);
          return;
        }
        ndn::security::transform::PublicKey publicKey;
        publicKey.loadPkcs8(certificate.getPublicKey());
      }
      owner->validateWithConfiguredTrustSchema(data,
        [owner, producer, complete](const ndn::Data& validated) {
          bool accepted = false;
          try {
            if (ndn::security::Certificate::isValidName(validated.getName())) {
              ndn::security::Certificate certificate(validated);
              // The configured schema authorizes the issuer; the original Name
              // still binds the certificate subject to the expected Producer.
              accepted = certificate.getIdentity() == producer &&
                         certificate.getValidityPeriod().isValid();
              if (accepted) {
                owner->getConfiguredValidatorForSegmentFetcher()
                  .cacheUnverifiedCert(std::move(certificate));
              }
            }
            else {
              accepted = owner->isProducerSignerAuthorized(validated, producer);
            }
          }
          catch (const std::exception&) {
            accepted = false;
          }
          complete(accepted);
        },
        [complete](const ndn::Data&, const ndn::security::ValidationError&) {
          complete(false);
        });
    });
}

std::optional<ValidatedManifestRoot>
MessageValidator::validateManifestRootUntil(const std::vector<uint8_t>& wire,
  const SegmentManifestScope& scope, std::chrono::steady_clock::time_point deadline)
{
  using Result = std::optional<ValidatedManifestRoot>;
  auto root = validateOriginalWireUntil<Result>(wire, deadline,
    [&scope](const std::shared_ptr<MessageValidator>& owner, const ndn::Data& data,
             auto complete) {
      owner->validateManifestRoot(data, scope, std::move(complete));
    });
  if (!root || !root->isCurrent()) {
    return std::nullopt;
  }
  return root;
}

void
MessageValidator::stopProducerPacketValidation() noexcept
{
  const auto control = m_producerPacketValidationControl;
  {
    std::lock_guard<std::mutex> lock(control->mutex);
    control->stopping = true;
  }
  control->wake.notify_all();
}

class EncapsulatedMessageValidator final : public ndn::svs::BaseValidator
{
public:
  explicit EncapsulatedMessageValidator(std::shared_ptr<MessageValidator> owner)
    : m_owner(std::move(owner)) {}

  void validate(const ndn::Data& data,
                const ndn::security::DataValidationSuccessCallback& success,
                const ndn::security::DataValidationFailureCallback& failure) override
  { m_owner->validateEncapsulatedData(data, success, failure); }

  void validate(const ndn::Interest& interest,
                const ndn::security::InterestValidationSuccessCallback& success,
                const ndn::security::InterestValidationFailureCallback& failure) override
  { m_owner->validate(interest, success, failure); }

private:
  std::shared_ptr<MessageValidator> m_owner;
};

std::shared_ptr<ndn::svs::BaseValidator>
MessageValidator::makeEncapsulatedValidator()
{
  return std::make_shared<EncapsulatedMessageValidator>(shared_from_this());
}

namespace {

using Certificate = ndn::security::Certificate;
using ValidationState = ndn::security::ValidationState;
using ValidationError = ndn::security::ValidationError;
using TimePoint = ndn::time::system_clock::time_point;

struct ChainLifetime
{
  TimePoint expires;
  uint64_t generation;
};
using ChainLifetimeTag = ndn::SimpleTag<ChainLifetime, 0x4e534654>;
struct ManifestRootValidation
{
  std::function<bool()> isCurrent;
};
using ManifestRootValidationTag =
  ndn::SimpleTag<std::shared_ptr<ManifestRootValidation>, 0x4e534655>;


// Keep ndn-cxx's schema and chain verification; add lifetime bounds that its
// trusted-certificate cache does not inherit from a certificate's ancestors.
class FixedRootPolicy final : public ndn::security::ValidationPolicyConfig
{
public:
  void
  loadFixed(std::istream& input, const std::string& filename)
  {
    m_rootValidityPeriods.clear();
    m_generation->fetch_add(1, std::memory_order_release);
    m_verifiedUntil = TimePoint::max();
    m_validator->resetAnchors();
    m_validator->resetVerifiedCertificates();
    auto config = trust_schema_detail::readTrustSchema(input, filename);
    std::vector<Certificate> roots;
    std::vector<ndn::security::ValidityPeriod> rootValidityPeriods;
    for (auto it = config.begin(); it != config.end();) {
      if (!boost::iequals(it->first, "trust-anchor")) {
        ++it;
        continue;
      }
      const auto& anchor = it->second;
      const auto file = trust_schema_detail::fixedAnchorFile(anchor, filename);
      std::shared_ptr<Certificate> certificate;
      if (file) {
        // Pin the bytes loaded here. A file refresh must not silently replace
        // the application's configured root while the validator is running.
        certificate = ndn::io::load<Certificate>(file->string());
      }
      else {
        std::istringstream input(anchor.get<std::string>("base64-string"));
        certificate = ndn::io::load<Certificate>(input);
      }
      if (!certificate) {
        throw std::runtime_error("NDNSF trust anchor is missing, malformed, or outside validity");
      }
      const auto validity = certificate->getValidityPeriod();
      if (!validity.isValid()) {
        throw std::runtime_error("NDNSF trust anchor is missing, malformed, or outside validity");
      }
      rootValidityPeriods.push_back(validity);
      roots.push_back(std::move(*certificate));
      it = config.erase(it);
    }
    if (roots.empty()) {
      throw std::runtime_error("NDNSF trust schema must contain a fixed trust anchor");
    }
    ndn::security::ValidationPolicyConfig::load(config, filename);
    for (const auto& root : roots) {
      m_validator->loadAnchor(root.getName().toUri(), Certificate(root));
    }
    // Anchors are pinned until explicit reload. Decode their immutable dates
    // once, but compare both bounds with the current clock on every packet.
    m_rootValidityPeriods = std::move(rootValidityPeriods);
  }

  void
  checkPolicy(const ndn::Data& data, const std::shared_ptr<ValidationState>& state,
              const ValidationContinuation& continuation) override
  {
    if (!checkLifetime(state)) return;
    if (data.getContentType() == ndn::tlv::ContentType_Key &&
        Certificate::isValidName(data.getName())) {
      bool valid = false;
      TimePoint expires;
      try {
        const Certificate certificate(data);
        valid = certificate.isValid();
        expires = certificate.getValidityPeriod().getPeriod().second;
      }
      catch (const std::exception& error) {
        state->fail({ValidationError::MALFORMED_CERT, error.what()});
        return;
      }
      // Consumer callback exceptions must not be caught as certificate errors
      // or cause a second terminal callback for the same validation state.
      if (!valid) {
        state->fail({ValidationError::EXPIRED_CERT, "certificate is outside its validity period"});
        return;
      }
      auto lifetime = state->getTag<ChainLifetimeTag>()->get();
      lifetime.expires = std::min(lifetime.expires, expires);
      state->setTag(std::make_shared<ChainLifetimeTag>(lifetime));
    }
    ndn::security::ValidationPolicyConfig::checkPolicy(
      data, state, guardContinuation(continuation));
  }

  void
  checkPolicy(const ndn::Interest& interest, const std::shared_ptr<ValidationState>& state,
              const ValidationContinuation& continuation) override
  {
    if (!checkLifetime(state)) return;
    ndn::security::ValidationPolicyConfig::checkPolicy(
      interest, state, guardContinuation(continuation));
  }

private:
  bool
  checkLifetime(const std::shared_ptr<ValidationState>& state)
  {
    const auto now = ndn::time::system_clock::now();
    if (m_rootValidityPeriods.empty()) {
      state->fail({ValidationError::POLICY_ERROR, "no fixed NDNSF trust anchor configured"});
      return false;
    }
    auto rootExpiry = TimePoint::max();
    for (const auto& validity : m_rootValidityPeriods) {
      if (!validity.isValid(now)) {
        m_validator->resetVerifiedCertificates();
        state->fail({ValidationError::EXPIRED_CERT, "configured trust anchor is outside validity"});
        return false;
      }
      rootExpiry = std::min(rootExpiry, validity.getPeriod().second);
    }
    if (now >= m_verifiedUntil) {
      m_validator->resetVerifiedCertificates();
      m_verifiedUntil = TimePoint::max();
    }
    auto tag = state->getTag<ChainLifetimeTag>();
    if (!tag) {
      tag = std::make_shared<ChainLifetimeTag>(
        ChainLifetime{std::min(rootExpiry, m_verifiedUntil), m_generation->load()});
      state->setTag(tag);
    }
    if (tag->get().generation != m_generation->load() || now >= tag->get().expires) {
      state->fail({ValidationError::EXPIRED_CERT, "validation chain expired or trust was reloaded"});
      return false;
    }
    return true;
  }

  ValidationContinuation
  guardContinuation(ValidationContinuation continuation)
  {
    return [this, continuation = std::move(continuation)](
      const std::shared_ptr<ndn::security::CertificateRequest>& request,
      const std::shared_ptr<ValidationState>& state) {
      if (!checkLifetime(state)) return;
      if (!request || request->interest.getName() ==
                        ndn::security::SigningInfo::getDigestSha256Identity()) {
        state->fail({ValidationError::POLICY_ERROR,
                     "NDNSF requires certificate-backed signature validation"});
        return;
      }
      if (const auto* dataState =
            dynamic_cast<const ndn::security::DataValidationState*>(state.get())) {
        if (const auto tag = dataState->getOriginalData().getTag<ManifestRootValidationTag>()) {
          const auto lifetime = state->getTag<ChainLifetimeTag>()->get();
          const auto expires = std::min(lifetime.expires, m_verifiedUntil);
          const auto started = ndn::time::system_clock::now();
          std::weak_ptr<const std::atomic<uint64_t>> generation = m_generation;
          tag->get()->isCurrent = [generation, epoch = lifetime.generation, started, expires] {
            const auto live = generation.lock();
            const auto now = ndn::time::system_clock::now();
            return live && live->load(std::memory_order_acquire) == epoch &&
                   now >= started && now < expires;
          };
        }
      }
      continuation(request, state);
      if (state->getOutcome()) {
        const auto lifetime = state->getTag<ChainLifetimeTag>()->get();
        // ndn-cxx caches the chain after calling the consumer. A consumer may
        // reload trust synchronously; do not retain the old chain afterward.
        if (lifetime.generation != m_generation->load()) {
          m_validator->resetVerifiedCertificates();
        }
        else {
          m_verifiedUntil = std::min(m_verifiedUntil, lifetime.expires);
        }
      }
    };
  }

  std::vector<ndn::security::ValidityPeriod> m_rootValidityPeriods;
  TimePoint m_verifiedUntil = TimePoint::max();
  std::shared_ptr<std::atomic<uint64_t>> m_generation =
    std::make_shared<std::atomic<uint64_t>>(0);
};

std::optional<Certificate>
findPibCertificate(ndn::KeyChain& keyChain, const ndn::Interest& interest)
{
  try {
    const auto identityName = ndn::security::extractIdentityNameFromKeyLocator(interest.getName());
    const auto identity = keyChain.getPib().getIdentity(identityName);
    for (const auto& key : identity.getKeys()) {
      try {
        const auto certificate = key.getDefaultCertificate();
        if (interest.matchesData(certificate)) return certificate;
      }
      catch (const ndn::security::pib::Pib::Error&) {
        // A key without a default certificate may still have other candidates.
      }
      for (const auto& candidate : key.getCertificates()) {
        if (interest.matchesData(candidate)) return candidate;
      }
    }
  }
  catch (const std::exception&) {
    // A local miss remains eligible for ordinary network certificate retrieval.
  }
  return std::nullopt;
}

class PibCertificateFetcher final : public ndn::security::CertificateFetcherFromNetwork
{
public:
  explicit
  PibCertificateFetcher(ndn::Face& face)
    : CertificateFetcherFromNetwork(face)
  {
  }

private:
  void
  doFetch(const std::shared_ptr<ndn::security::CertificateRequest>& request,
          const std::shared_ptr<ValidationState>& state,
          const ValidationContinuation& continuation) override
  {
    auto certificate = findPibCertificate(m_keyChain, request->interest);
    if (certificate) {
      // CertificateFetcher::fetch caches this only as an unverified candidate
      // and then continues ndn-cxx's recursive policy and signature validation.
      continuation(*certificate, state);
      return;
    }
    CertificateFetcherFromNetwork::doFetch(request, state, continuation);
  }

  ndn::KeyChain m_keyChain;
};

size_t
readSizeEnvironment(const char* name, size_t current)
{
  const char* raw = std::getenv(name);
  if (raw == nullptr || *raw == '\0') {
    return current;
  }

  std::string text(raw);
  if (text.empty() || !std::all_of(text.begin(), text.end(),
                                  [] (unsigned char c) { return std::isdigit(c) != 0; })) {
    throw std::invalid_argument(std::string(name) + " must be a positive integer");
  }
  size_t parsed = 0;
  try {
    parsed = static_cast<size_t>(std::stoull(text));
  }
  catch (const std::exception&) {
    throw std::invalid_argument(std::string(name) + " must be a positive integer");
  }
  if (parsed == 0 || parsed > ndn::MAX_NDN_PACKET_SIZE) {
    throw std::invalid_argument(std::string(name) + " exceeds the NDN packet-size bound");
  }
  return parsed;
}

ndn::time::milliseconds
readPositiveMillisecondsEnvironment(const char* name,
                                    ndn::time::milliseconds current)
{
  const char* raw = std::getenv(name);
  if (raw == nullptr || *raw == '\0') {
    return current;
  }

  std::string text(raw);
  if (!std::all_of(text.begin(), text.end(),
                   [] (unsigned char c) { return std::isdigit(c) != 0; })) {
    throw std::invalid_argument(std::string(name) + " must be a positive integer");
  }
  uint64_t parsed = 0;
  try {
    parsed = std::stoull(text);
  }
  catch (const std::exception&) {
    throw std::invalid_argument(std::string(name) + " must be a positive integer");
  }
  constexpr uint64_t MAX_PERIODIC_SYNC_MS = 60ULL * 60ULL * 1000ULL;
  if (parsed == 0 || parsed > MAX_PERIODIC_SYNC_MS) {
    throw std::invalid_argument(
      std::string(name) + " must be between 1 and 3600000 milliseconds");
  }
  return ndn::time::milliseconds(parsed);
}

} // namespace

void
MessageValidator::validateManifestRoot(
  const ndn::Data& data, const SegmentManifestScope& scope,
  std::function<void(std::optional<ValidatedManifestRoot>)> completed)
{
  const auto owner = weak_from_this().lock();
  const auto type = data.getSignatureType();
  if (!owner || scope.producer.empty() || !scope.producer.isPrefixOf(scope.objectPrefix) ||
      scope.producer == scope.objectPrefix || data.getName() != scope.rootName() ||
      data.getFinalBlock() || data.wireEncode().size() > ndn::MAX_NDN_PACKET_SIZE ||
      (type != ndn::tlv::SignatureSha256WithRsa && type != ndn::tlv::SignatureSha256WithEcdsa) ||
      !data.getSignatureInfo().hasKeyLocator()) {
    dispatchValidationCallback("invalid manifest root", completed, std::nullopt);
    return;
  }

  auto tagged = data;
  const auto validation = std::make_shared<ManifestRootValidation>();
  tagged.setTag(std::make_shared<ManifestRootValidationTag>(validation));
  validateWithConfiguredTrustSchema(tagged,
    [owner, validation, producer = scope.producer, completed] (const ndn::Data& validated) {
      if (!validation->isCurrent || !validation->isCurrent() ||
          !owner->isProducerSignerAuthorized(validated, producer)) {
        completed(std::nullopt);
        return;
      }
      auto original = validated;
      original.removeTag<ManifestRootValidationTag>();
      completed(ValidatedManifestRoot(std::move(original), producer, validation->isCurrent));
    },
    [completed] (const ndn::Data&, const ndn::security::ValidationError&) {
      completed(std::nullopt);
    });
}

TrustSchemaValidator::TrustSchemaValidator(
  std::unique_ptr<ndn::security::CertificateFetcher> fetcher,
  const CommandInterestOptions& commandOptions,
  const SignedInterestOptions& signedOptions)
  : ndn::security::Validator(
      std::make_unique<ndn::security::ValidationPolicySignedInterest>(
        std::make_unique<ndn::security::ValidationPolicyCommandInterest>(
          std::make_unique<FixedRootPolicy>(), commandOptions), signedOptions),
      std::move(fetcher))
{
}

TrustSchemaValidator::TrustSchemaValidator(ndn::Face& face,
                                          const CommandInterestOptions& commandOptions,
                                          const SignedInterestOptions& signedOptions)
  : TrustSchemaValidator(std::make_unique<PibCertificateFetcher>(face),
                         commandOptions, signedOptions)
{
}

void
TrustSchemaValidator::load(const std::string& filename)
{
  auto& policy = static_cast<FixedRootPolicy&>(getPolicy().getInnerPolicy().getInnerPolicy());
  std::ifstream input(filename);
  // Pass a failed stream through the same fail-closed reload path.
  policy.loadFixed(input, filename);
}

void
TrustSchemaValidator::load(const std::string& input, const std::string& filename)
{
  auto& policy = static_cast<FixedRootPolicy&>(getPolicy().getInnerPolicy().getInnerPolicy());
  std::istringstream stream(input);
  policy.loadFixed(stream, filename);
}

void
loadTrustSchema(TrustSchemaValidator& validator, const std::string& filename)
{
  validator.load(filename);
}

std::unique_ptr<ndn::security::CertificateFetcher>
MessageValidator::makeCertificateFetcher(ndn::Face& fallbackFace, ndn::Face* callbackFace)
{
  auto& face = callbackFace == nullptr ? fallbackFace : *callbackFace;
  return std::make_unique<PibCertificateFetcher>(face);
}

NDN_LOG_MEMBER_INIT(SerializedWorkerQueue, ndn_service_framework.SerializedWorkerQueue);
NDN_LOG_MEMBER_INIT(BoundedWorkerPool, ndn_service_framework.BoundedWorkerPool);
NDN_LOG_MEMBER_INIT(MessageValidator, ndn_service_framework.MessageValidator);

ndn::KeyType
getCertificateKeyType(const ndn::security::Certificate& cert)
{
  ndn::security::transform::PublicKey publicKey;
  publicKey.loadPkcs8(cert.getPublicKey());
  return publicKey.getKeyType();
}

ndn::security::Certificate
getEcdsaSigningCertificateOrFallback(ndn::KeyChain& keyChain,
                                     const ndn::security::Certificate& fallbackCert)
{
  try {
    auto identity = keyChain.getPib().getIdentity(fallbackCert.getIdentity());
    for (const auto& key : identity.getKeys()) {
      if (key.getKeyType() == ndn::KeyType::EC) {
        try {
          return key.getDefaultCertificate();
        }
        catch (const std::exception&) {
        }
      }
    }
  }
  catch (const std::exception&) {
  }
  return fallbackCert;
}

ndn::security::Certificate
getRsaEncryptionCertificateOrThrow(ndn::KeyChain& keyChain,
                                   const ndn::security::Certificate& identityHintCert)
{
  if (getCertificateKeyType(identityHintCert) == ndn::KeyType::RSA) {
    return identityHintCert;
  }

  try {
    auto identity = keyChain.getPib().getIdentity(identityHintCert.getIdentity());
    for (const auto& key : identity.getKeys()) {
      if (key.getKeyType() == ndn::KeyType::RSA) {
        try {
          return key.getDefaultCertificate();
        }
        catch (const std::exception&) {
        }
      }
    }
  }
  catch (const std::exception&) {
  }

  throw std::invalid_argument("NDNSF requires an RSA encryption certificate for NAC-ABE");
}

ndn::security::Certificate
getRsaEncryptionCertificateOrThrow(const ndn::security::Certificate& identityHintCert)
{
  ndn::KeyChain keyChain;
  return getRsaEncryptionCertificateOrThrow(keyChain, identityHintCert);
}

ndn::security::SigningInfo
makeEcdsaPreferredSigningInfo(ndn::KeyChain& keyChain,
                              const ndn::Name& identityName)
{
  try {
    auto identity = keyChain.getPib().getIdentity(identityName);
    for (const auto& key : identity.getKeys()) {
      if (key.getKeyType() == ndn::KeyType::EC) {
        try {
          return ndn::security::signingByCertificate(key.getDefaultCertificate());
        }
        catch (const std::exception&) {
        }
      }
    }
    for (const auto& key : identity.getKeys()) {
      if (key.getKeyType() == ndn::KeyType::RSA) {
        try {
          return ndn::security::signingByCertificate(key.getDefaultCertificate());
        }
        catch (const std::exception&) {
        }
      }
    }
  }
  catch (const std::exception&) {
  }
  return ndn::security::SigningInfo(ndn::security::SigningInfo::SIGNER_TYPE_ID,
                                    identityName);
}

void
signDataEcdsaPreferred(ndn::KeyChain& keyChain,
                       ndn::Data& data,
                       const ndn::Name& identityName)
{
  keyChain.sign(data, makeEcdsaPreferredSigningInfo(keyChain, identityName));
}

void
configureSvsPubSubOptionsFromEnvironment(ndn::svs::SVSPubSubOptions& options)
{
  // These are transport/resource bounds. They do not alter SVS suppression,
  // retry, or selection semantics; the piggyback value is only a safety
  // margin and oversized publications remain recoverable by name.
  const ndn::svs::SVSPubSubOptions libraryDefaults;
  const auto applicationBudget = options.maxApplicationParametersSize == libraryDefaults.maxApplicationParametersSize ?
      6144 : options.maxApplicationParametersSize;
  const auto piggyBudget = options.maxPiggyDataSize == libraryDefaults.maxPiggyDataSize ?
      4096 : options.maxPiggyDataSize;
  options.maxApplicationParametersSize = readSizeEnvironment(
    "NDNSF_SVS_MAX_APP_PARAMS_BYTES", applicationBudget);
  options.maxPiggyDataSize = readSizeEnvironment(
    "NDNSF_SVS_MAX_PIGGYDATA_BYTES", piggyBudget);
  // Interactive ACK collection cannot recover a lost final announcement by
  // waiting for the library's 30-second refresh. Configure the first timer at
  // construction; preserve explicit options and the existing environment knob.
  options.syncProtocol.periodicTimeout = readPositiveMillisecondsEnvironment(
    "NDNSF_SVS_PERIODIC_SYNC_MS",
    options.syncProtocol.periodicTimeout.value_or(ndn::time::seconds(1)));
}

const char*
selectionExecutionStateToString(SelectionExecutionState state)
{
  switch (state) {
  case SelectionExecutionState::Unknown: return "Unknown";
  case SelectionExecutionState::Received: return "Received";
  case SelectionExecutionState::Queued: return "Queued";
  case SelectionExecutionState::Running: return "Running";
  case SelectionExecutionState::Completed: return "Completed";
  case SelectionExecutionState::Failed: return "Failed";
  case SelectionExecutionState::Rejected: return "Rejected";
  case SelectionExecutionState::Expired: return "Expired";
  case SelectionExecutionState::Cancelled: return "Cancelled";
  }
  return "Unknown";
}

SelectionExecutionState
selectionExecutionStateFromString(const std::string& state)
{
  if (state == "Received") return SelectionExecutionState::Received;
  if (state == "Queued") return SelectionExecutionState::Queued;
  if (state == "Running") return SelectionExecutionState::Running;
  if (state == "Completed") return SelectionExecutionState::Completed;
  if (state == "Failed") return SelectionExecutionState::Failed;
  if (state == "Rejected") return SelectionExecutionState::Rejected;
  if (state == "Expired") return SelectionExecutionState::Expired;
  if (state == "Cancelled") return SelectionExecutionState::Cancelled;
  return SelectionExecutionState::Unknown;
}

bool
nativeInsecurePerfOnlyEnabled()
{
  const char* value = std::getenv("NDNSF_DI_INSECURE_PERF_ONLY");
  const char* ack = std::getenv("NDNSF_DI_INSECURE_PERF_ONLY_ACK");
  if (value == nullptr || ack == nullptr)
    return false;
  const std::string expectedSwitch = "ALLOW_NON_QUALIFYING_DI_TENSOR_PERF_ONLY";
  const std::string expectedAck = "I_UNDERSTAND_THIS_IS_NOT_QUALIFICATION_EVIDENCE";
  if (std::string(value) != expectedSwitch || std::string(ack) != expectedAck)
    return false;
  static std::once_flag warned;
  std::call_once(warned, [] {
    NDN_LOG_WARN("NDNSF_DI_INSECURE_PERF_ONLY is active: DI tensor signing/validation "
                 "are disabled for comparison only; results are NON-QUALIFYING");
  });
  return true;
}

} // namespace ndn_service_framework
