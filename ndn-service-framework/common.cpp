#include "common.hpp"
#include "ServiceProvider.hpp"

#include <mutex>
#include <ndn-cxx/util/logger.hpp>

#include <ndn-cxx/security/transform/public-key.hpp>
#include <ndn-cxx/security/validity-period.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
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
#include <map>
#include <optional>
#include <sstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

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

void
MessageValidator::validateManifestRootWithSessionMac(
  const ndn::Data& data, const SegmentManifestScope& scope,
  const std::vector<std::uint8_t>& sessionKey,
  std::function<void(std::optional<ValidatedManifestRoot>)> completed)
{
  validateManifestRootWithMac(data, scope, sessionKey, CollaborationMemberAuthMode::SessionMac,
                              std::move(completed));
}

void
MessageValidator::validateManifestRootWithMac(
  const ndn::Data& data, const SegmentManifestScope& scope,
  const std::vector<std::uint8_t>& key, CollaborationMemberAuthMode mode,
  std::function<void(std::optional<ValidatedManifestRoot>)> completed)
{
  const auto owner = weak_from_this().lock();
  const bool scopeOk = owner && !scope.producer.empty() &&
    scope.producer.isPrefixOf(scope.objectPrefix) && scope.producer != scope.objectPrefix &&
    data.getName() == scope.rootName() && !data.getFinalBlock() &&
    data.wireEncode().size() <= ndn::MAX_NDN_PACKET_SIZE;
  const bool macOk = scopeOk && ServiceProvider::verifyCollaborationDataMac(data, key, mode);
  if (std::getenv("NDNSF_MANIFEST_ROOT_MAC_DIAG") != nullptr) {
    std::cout << "NDNSF_MANIFEST_ROOT_MAC_DIAG scope_ok=" << scopeOk
              << " mac_ok=" << macOk << " type=" << data.getSignatureType()
              << " name=" << data.getName().toUri() << std::endl;
  }
  if (!scopeOk || !macOk) {
    dispatchValidationCallback("invalid manifest root", completed, std::nullopt);
    return;
  }
  completed(ValidatedManifestRoot(data, scope.producer, [] { return true; }, true));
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
using ChainCertificatesTag = ndn::SimpleTag<std::vector<Certificate>, 0x4e534656>;
struct ManifestRootValidation
{
  std::function<bool()> isCurrent;
};
using ManifestRootValidationTag =
  ndn::SimpleTag<std::shared_ptr<ManifestRootValidation>, 0x4e534655>;


// Compile common Data rules. For other checks, reuse a successful policy
// decision only when all its inputs match. Always verify the new signature.
struct CompiledDataFilter
{
  enum class Kind
  {
    Any,
    ExactComponents,
    FallbackPrefix,
    PrefixComponent,
    PrefixAndContainsComponent,
    CertificateName,
    NameRelation
  };

  Kind kind = Kind::Any;
  std::vector<ndn::name::Component> components;
  ndn::Name relationName;
  std::string relation;

  bool
  matches(const ndn::Name& name) const
  {
    switch (kind) {
      case Kind::Any:
        return true;
      case Kind::FallbackPrefix:
        return relationName.isPrefixOf(name);
      case Kind::ExactComponents:
        if (name.size() != components.size()) {
          return false;
        }
        for (size_t i = 0; i < components.size(); ++i) {
          if (name.get(static_cast<ssize_t>(i)) != components[i]) {
            return false;
          }
        }
        return true;
      case Kind::PrefixComponent:
        return !name.empty() && name.get(0) == components[0];
      case Kind::PrefixAndContainsComponent:
        if (name.size() < 2 || name.get(0) != components[0]) {
          return false;
        }
        for (size_t i = 1; i < name.size(); ++i) {
          if (name.get(static_cast<ssize_t>(i)) == components[1]) {
            return true;
          }
        }
        return false;
      case Kind::CertificateName:
        return name.size() >= 5 &&
               name.get(-4) == ndn::name::Component("KEY");
      case Kind::NameRelation:
        if (relation == "equal") {
          return name == relationName;
        }
        if (relation == "is-prefix-of") {
          return relationName.isPrefixOf(name);
        }
        if (relation == "is-strict-prefix-of") {
          return relationName.isPrefixOf(name) && relationName.size() < name.size();
        }
        return false;
    }
    return false;
  }
};

struct CompiledDataChecker
{
  enum class Kind
  {
    IdentityPrefixOfData,
    FallbackToValidator
  };

  Kind kind = Kind::FallbackToValidator;
  int32_t sigType = -1;
};

struct CompiledDataRule
{
  CompiledDataFilter filter;
  std::vector<CompiledDataChecker> checkers;
  bool locatorOnly = true;

  // One entry per rule, owned by this schema generation on the Face thread.
  // A prefix guard cannot identify which actual rule matched. In that case
  // even a locator-only checker requires the exact original packet name.
  struct PolicyMatch
  {
    ndn::Name locator;
    int32_t sigType;
    std::optional<ndn::Name> exactName;
  };
  std::optional<PolicyMatch> lastMatch;
};

struct CompiledDataPolicy
{
  std::vector<CompiledDataRule> rules;

  void
  remember(const ndn::Data& data)
  {
    if (data.getContentType() == ndn::tlv::ContentType_Key) {
      return;
    }
    for (auto& rule : rules) {
      if (!rule.filter.matches(data.getName())) {
        continue;
      }
      const bool exact = rule.filter.kind == CompiledDataFilter::Kind::FallbackPrefix;
      if (exact || rule.locatorOnly) {
        rule.lastMatch = CompiledDataRule::PolicyMatch{
          data.getSignatureInfo().getKeyLocator().getName(), data.getSignatureType(),
          exact ? std::make_optional(data.getName()) : std::nullopt};
      }
      return;
    }
  }
};

struct PinnedKeyEntry
{
  ndn::security::ValidityPeriod validity;
  std::shared_ptr<const ndn::security::transform::PublicKey> publicKey;
  ndn::KeyType keyType = ndn::KeyType::NONE;
  bool ambiguous = false;
};

struct VerifiedFastKeyEntry
{
  TimePoint notBefore;
  TimePoint expires;
  std::shared_ptr<const ndn::security::transform::PublicKey> publicKey;
  std::vector<uint8_t> spki;
  ndn::KeyType keyType = ndn::KeyType::NONE;
  uint64_t generation = 0;
  bool ambiguous = false;
};

std::optional<ndn::name::Component>
tryParseRegexSingleComponent(const std::string& expr)
{
  // Accept "<literal>" or "<alt1|alt2>" where all alternatives denote the exact
  // same ndn::name::Component (e.g., "ndnsf|8=ndnsf" or "v=3|54=%03") and
  // contain no regex metacharacters.
  if (expr.empty() ||
      expr.find_first_of("*+?[]()\\^$.{}") != std::string::npos) {
    return std::nullopt;
  }
  std::optional<ndn::name::Component> parsed;
  bool matchesUri = false;
  size_t pos = 0;
  while (pos <= expr.size()) {
    const auto bar = expr.find('|', pos);
    const auto token = bar == std::string::npos ? expr.substr(pos) : expr.substr(pos, bar - pos);
    if (token.empty() || token.find('/') != std::string::npos) {
      return std::nullopt;
    }
    try {
      const ndn::Name parsedName("/" + token);
      if (parsedName.size() != 1) {
        return std::nullopt;
      }
      const auto comp = parsedName.get(0);
      matchesUri |= token == comp.toUri();
      if (!parsed) {
        parsed = comp;
      }
      else if (*parsed != comp) {
        return std::nullopt;
      }
    }
    catch (const std::exception&) {
      return std::nullopt;
    }
    if (bar == std::string::npos) {
      break;
    }
    pos = bar + 1;
  }
  // ndn-cxx matches the actual URI spelling, not all parseable aliases.
  return matchesUri ? parsed : std::nullopt;
}

std::optional<CompiledDataFilter>
tryCompileDataFilterRegex(const std::string& regex)
{
  if (regex == "^<>+<KEY|8=KEY><><><>$") {
    CompiledDataFilter filter;
    filter.kind = CompiledDataFilter::Kind::CertificateName;
    return filter;
  }
  if (regex.size() < 2 || regex.front() != '^' || regex.back() != '$') {
    return std::nullopt;
  }
  const std::string body = regex.substr(1, regex.size() - 2);
  // Pattern: ^<c1><>*$
  if (body.size() >= 6 && body.substr(body.size() - 3) == "<>*") {
    const std::string prefix = body.substr(0, body.size() - 3);
    if (prefix.size() >= 3 && prefix.front() == '<' && prefix.back() == '>' &&
        prefix.find('>', 1) == prefix.size() - 1) {
      if (const auto comp = tryParseRegexSingleComponent(prefix.substr(1, prefix.size() - 2))) {
        CompiledDataFilter filter;
        filter.kind = CompiledDataFilter::Kind::PrefixComponent;
        filter.components.push_back(*comp);
        return filter;
      }
    }
  }
  // Pattern: ^<c1><>*<mid><>*$
  {
    const auto firstWild = body.find("<>*");
    if (firstWild != std::string::npos && firstWild >= 3 &&
        body.size() >= firstWild + 6 && body.substr(body.size() - 3) == "<>*") {
      const std::string firstPart = body.substr(0, firstWild);
      const std::string midPart = body.substr(firstWild + 3, body.size() - firstWild - 6);
      if (firstPart.front() == '<' && firstPart.back() == '>' &&
          firstPart.find('>', 1) == firstPart.size() - 1 &&
          midPart.size() >= 3 && midPart.front() == '<' && midPart.back() == '>' &&
          midPart.find('>', 1) == midPart.size() - 1) {
        const auto c1 = tryParseRegexSingleComponent(firstPart.substr(1, firstPart.size() - 2));
        const auto mid = tryParseRegexSingleComponent(midPart.substr(1, midPart.size() - 2));
        if (c1 && mid) {
          CompiledDataFilter filter;
          filter.kind = CompiledDataFilter::Kind::PrefixAndContainsComponent;
          filter.components = {*c1, *mid};
          return filter;
        }
      }
    }
  }
  // Pattern: exact sequence ^<c1><c2>...<cn>$
  std::vector<ndn::name::Component> exact;
  size_t pos = 0;
  while (pos < body.size()) {
    if (body[pos] != '<') {
      return std::nullopt;
    }
    const auto close = body.find('>', pos + 1);
    if (close == std::string::npos || body.find('<', pos + 1) < close) {
      return std::nullopt;
    }
    const auto comp = tryParseRegexSingleComponent(body.substr(pos + 1, close - pos - 1));
    if (!comp) {
      // Each preceding literal was followed immediately by '<', so none can
      // be optional. Only exclude names outside that mandatory prefix.
      if (exact.empty()) {
        return std::nullopt;
      }
      CompiledDataFilter filter;
      filter.kind = CompiledDataFilter::Kind::FallbackPrefix;
      for (const auto& component : exact) {
        filter.relationName.append(component);
      }
      return filter;
    }
    exact.push_back(*comp);
    pos = close + 1;
  }
  if (exact.empty()) {
    return std::nullopt;
  }
  CompiledDataFilter filter;
  filter.kind = CompiledDataFilter::Kind::ExactComponents;
  filter.components = std::move(exact);
  return filter;
}

std::optional<CompiledDataPolicy>
tryCompileDataPolicy(const boost::property_tree::ptree& config)
{
  CompiledDataPolicy policy;
  for (const auto& entry : config) {
    if (!boost::iequals(entry.first, "rule")) {
      continue;
    }
    const auto& ruleTree = entry.second;
    const auto target = ruleTree.get_optional<std::string>("for");
    if (!target) {
      return std::nullopt;
    }
    if (boost::iequals(*target, "interest")) {
      continue;
    }
    if (!boost::iequals(*target, "data")) {
      return std::nullopt;
    }

    CompiledDataRule rule;
    size_t filterCount = 0;
    for (const auto& child : ruleTree) {
      if (boost::iequals(child.first, "filter")) {
        ++filterCount;
        if (filterCount > 1) {
          return std::nullopt;
        }
        const auto type = child.second.get_optional<std::string>("type");
        if (!type || !boost::iequals(*type, "name")) {
          return std::nullopt;
        }
        if (const auto regex = child.second.get_optional<std::string>("regex")) {
          const auto compiledFilter = tryCompileDataFilterRegex(*regex);
          if (!compiledFilter) {
            return std::nullopt;
          }
          rule.filter = *compiledFilter;
        }
        else if (const auto nameStr = child.second.get_optional<std::string>("name")) {
          const auto rel = child.second.get_optional<std::string>("relation");
          if (!rel || (*rel != "equal" && *rel != "is-prefix-of" && *rel != "is-strict-prefix-of")) {
            return std::nullopt;
          }
          rule.filter.kind = CompiledDataFilter::Kind::NameRelation;
          rule.filter.relationName = ndn::Name(*nameStr);
          rule.filter.relation = *rel;
        }
        else {
          return std::nullopt;
        }
      }
      else if (boost::iequals(child.first, "checker")) {
        const auto type = child.second.get_optional<std::string>("type");
        if (!type || !boost::iequals(*type, "customized")) {
          return std::nullopt;
        }
        const auto sigTypeStr = child.second.get_optional<std::string>("sig-type");
        if (!sigTypeStr) {
          return std::nullopt;
        }
        int32_t sigType = -1;
        if (boost::iequals(*sigTypeStr, "rsa-sha256")) {
          sigType = ndn::tlv::SignatureSha256WithRsa;
        }
        else if (boost::iequals(*sigTypeStr, "ecdsa-sha256")) {
          sigType = ndn::tlv::SignatureSha256WithEcdsa;
        }
        else {
          return std::nullopt;
        }
        const auto keyLocator = child.second.get_child_optional("key-locator");
        if (!keyLocator) {
          return std::nullopt;
        }
        const auto klType = keyLocator->get_optional<std::string>("type");
        if (!klType || !boost::iequals(*klType, "name")) {
          return std::nullopt;
        }
        if (const auto hr = keyLocator->get_child_optional("hyper-relation")) {
          rule.locatorOnly = false;
          const auto kRegex = hr->get_optional<std::string>("k-regex");
          const auto kExpand = hr->get_optional<std::string>("k-expand");
          const auto hRel = hr->get_optional<std::string>("h-relation");
          const auto pRegex = hr->get_optional<std::string>("p-regex");
          const auto pExpand = hr->get_optional<std::string>("p-expand");
          if (kRegex && *kRegex == "^(<>*)<KEY|8=KEY><>{1,3}$" &&
              kExpand && *kExpand == "\\1" &&
              hRel && *hRel == "is-prefix-of" &&
              pRegex && *pRegex == "^(<>*)$" &&
              pExpand && *pExpand == "\\1") {
            rule.checkers.push_back({CompiledDataChecker::Kind::IdentityPrefixOfData, sigType});
          }
          else {
            rule.checkers.push_back({CompiledDataChecker::Kind::FallbackToValidator, sigType});
          }
        }
        else if (keyLocator->get_optional<std::string>("regex") ||
                 keyLocator->get_optional<std::string>("name")) {
          rule.checkers.push_back({CompiledDataChecker::Kind::FallbackToValidator, sigType});
        }
        else {
          return std::nullopt;
        }
      }
    }
    if (rule.checkers.empty()) {
      return std::nullopt;
    }
    policy.rules.push_back(std::move(rule));
  }
  if (policy.rules.empty()) {
    return std::nullopt;
  }
  return policy;
}

bool
matchesIdentityPrefixOfData(const ndn::Name& keyLocatorName, const ndn::Name& dataName)
{
  // Exact equivalent of hyper-relation:
  //   k-regex="^(<>*)<KEY|8=KEY><>{1,3}$", k-expand="\\1",
  //   h-relation="is-prefix-of", p-regex="^(<>*)$", p-expand="\\1".
  // Greedy (<>*) matches the rightmost KEY component leaving 1..3 trailing components.
  const size_t n = keyLocatorName.size();
  if (n < 2) {
    return false;
  }
  static const ndn::name::Component kKeyComp("KEY");
  const size_t minIdx = n > 4 ? n - 4 : 0;
  const size_t maxIdx = n - 2;
  for (size_t idx = maxIdx + 1; idx-- > minIdx;) {
    if (keyLocatorName.get(static_cast<ssize_t>(idx)) == kKeyComp) {
      if (idx > dataName.size()) {
        return false;
      }
      for (size_t i = 0; i < idx; ++i) {
        if (keyLocatorName.get(static_cast<ssize_t>(i)) !=
            dataName.get(static_cast<ssize_t>(i))) {
          return false;
        }
      }
      return true;
    }
  }
  return false;
}

// Keep ndn-cxx's schema and chain verification; add lifetime bounds that its
// trusted-certificate cache does not inherit from a certificate's ancestors.
class FixedRootPolicy final : public ndn::security::ValidationPolicyConfig
{
public:
  void
  loadFixed(std::istream& input, const std::string& filename)
  {
    m_rootValidityPeriods.clear();
    m_pinnedKeys.clear();
    m_verifiedFastKeys.clear();
    m_compiledDataPolicy.reset();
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
    auto compiledPolicy = tryCompileDataPolicy(config);
    ndn::security::ValidationPolicyConfig::load(config, filename);
    std::map<ndn::Name, PinnedKeyEntry> pinnedKeys;
    const auto insertPinnedKey = [&pinnedKeys](const ndn::Name& lookupName,
                                               const PinnedKeyEntry& entry) {
      auto [it, inserted] = pinnedKeys.emplace(lookupName, entry);
      if (!inserted) {
        it->second.ambiguous = true;
      }
    };
    for (const auto& root : roots) {
      try {
        auto publicKey = std::make_shared<ndn::security::transform::PublicKey>();
        publicKey->loadPkcs8(root.getPublicKey());
        PinnedKeyEntry entry{
          root.getValidityPeriod(), publicKey, publicKey->getKeyType(), false};
        insertPinnedKey(root.getName(), entry);
        insertPinnedKey(root.getKeyName(), entry);
      }
      catch (const std::exception&) {
        // Any non-standard anchor key simply falls back to ValidationPolicyConfig.
      }
      m_validator->loadAnchor(root.getName().toUri(), Certificate(root));
    }
    // Anchors are pinned until explicit reload. Decode their immutable dates
    // once, but compare both bounds with the current clock on every packet.
    m_rootValidityPeriods = std::move(rootValidityPeriods);
    m_pinnedKeys = std::move(pinnedKeys);
    m_compiledDataPolicy = std::move(compiledPolicy);
  }

  TrustSchemaValidator::FastValidateOutcome
  tryFastValidateData(const ndn::Data& data, ValidationError& error) const
  {
    if (!m_compiledDataPolicy || m_rootValidityPeriods.empty() || m_pinnedKeys.empty() ||
        data.getContentType() == ndn::tlv::ContentType_Key) {
      return TrustSchemaValidator::FastValidateOutcome::Fallback;
    }
    const auto now = ndn::time::system_clock::now();
    auto keyExpires = m_verifiedUntil;
    for (const auto& validity : m_rootValidityPeriods) {
      if (!validity.isValid(now)) {
        // Let the standard path execute resetVerifiedCertificates() and report EXPIRED_CERT.
        return TrustSchemaValidator::FastValidateOutcome::Fallback;
      }
      keyExpires = std::min(keyExpires, validity.getPeriod().second);
    }
    if (now >= m_verifiedUntil) {
      return TrustSchemaValidator::FastValidateOutcome::Fallback;
    }
    const auto& sigInfo = data.getSignatureInfo();
    if (!sigInfo.hasKeyLocator()) {
      return TrustSchemaValidator::FastValidateOutcome::Fallback;
    }
    const auto& keyLocator = sigInfo.getKeyLocator();
    if (keyLocator.getType() != ndn::tlv::Name) {
      return TrustSchemaValidator::FastValidateOutcome::Fallback;
    }
    const auto& keyLocatorName = keyLocator.getName();
    const ndn::security::transform::PublicKey* verifiedKey = nullptr;
    ndn::KeyType verifiedKeyType = ndn::KeyType::NONE;
    const auto currentGen = m_generation->load(std::memory_order_acquire);
    if (const auto pinnedIt = m_pinnedKeys.find(keyLocatorName);
        pinnedIt != m_pinnedKeys.end()) {
      if (pinnedIt->second.ambiguous || !pinnedIt->second.publicKey ||
          !pinnedIt->second.validity.isValid(now)) {
        return TrustSchemaValidator::FastValidateOutcome::Fallback;
      }
      verifiedKey = pinnedIt->second.publicKey.get();
      verifiedKeyType = pinnedIt->second.keyType;
      keyExpires = std::min(keyExpires, pinnedIt->second.validity.getPeriod().second);
    }
    else if (const auto cachedIt = m_verifiedFastKeys.find(keyLocatorName);
             cachedIt != m_verifiedFastKeys.end()) {
      if (cachedIt->second.ambiguous || !cachedIt->second.publicKey ||
          cachedIt->second.generation != currentGen ||
          now < cachedIt->second.notBefore || now >= cachedIt->second.expires) {
        return TrustSchemaValidator::FastValidateOutcome::Fallback;
      }
      verifiedKey = cachedIt->second.publicKey.get();
      verifiedKeyType = cachedIt->second.keyType;
      keyExpires = std::min(keyExpires, cachedIt->second.expires);
    }
    else {
      return TrustSchemaValidator::FastValidateOutcome::Fallback;
    }

    const auto sigType = data.getSignatureType();
    const auto& dataName = data.getName();
    const CompiledDataRule* matchedRule = nullptr;
    for (const auto& rule : m_compiledDataPolicy->rules) {
      if (rule.filter.matches(dataName)) {
        matchedRule = &rule;
        break;
      }
    }
    if (matchedRule == nullptr) {
      error = ValidationError(ValidationError::POLICY_ERROR,
        "No rule matched for data `" + dataName.toUri() + "`");
      return TrustSchemaValidator::FastValidateOutcome::Rejected;
    }

    if (matchedRule->filter.kind == CompiledDataFilter::Kind::FallbackPrefix ||
        matchedRule->locatorOnly) {
      const auto& match = matchedRule->lastMatch;
      if (!match || match->sigType != sigType || match->locator != keyLocatorName ||
          (match->exactName && *match->exactName != dataName)) {
        return TrustSchemaValidator::FastValidateOutcome::Fallback;
      }
    }
    else {
      bool checkerAccepted = false;
      for (const auto& checker : matchedRule->checkers) {
        if (checker.kind == CompiledDataChecker::Kind::FallbackToValidator) {
          return TrustSchemaValidator::FastValidateOutcome::Fallback;
        }
        if (checker.sigType == sigType &&
            checker.kind == CompiledDataChecker::Kind::IdentityPrefixOfData &&
            matchesIdentityPrefixOfData(keyLocatorName, dataName)) {
          checkerAccepted = true;
          break;
        }
      }
      if (!checkerAccepted) {
        error = ValidationError(ValidationError::POLICY_ERROR,
          "Checking of data `" + dataName.toUri() + "` failed");
        return TrustSchemaValidator::FastValidateOutcome::Rejected;
      }
    }

    const bool keyTypeMatches =
      (sigType == ndn::tlv::SignatureSha256WithEcdsa &&
       verifiedKeyType == ndn::KeyType::EC) ||
      (sigType == ndn::tlv::SignatureSha256WithRsa &&
       verifiedKeyType == ndn::KeyType::RSA);
    const auto start = controlTimingEnvEnabled() ? timelineSteadyMicroseconds() : 0;
    if (!keyTypeMatches || !ndn::security::verifySignature(data, *verifiedKey)) {
      error = ValidationError(ValidationError::INVALID_SIGNATURE,
        "Invalid signature of data `" + dataName.toUri() + "`");
      return TrustSchemaValidator::FastValidateOutcome::Rejected;
    }
    if (start != 0) {
      const auto elapsed = timelineSteadyMicroseconds() - start;
      NDN_LOG_TRACE("Signature verified verifyUs=" << elapsed << " name=" << data.getName());
    }
    if (const auto tag = data.getTag<ManifestRootValidationTag>()) {
      std::weak_ptr<const std::atomic<uint64_t>> generation = m_generation;
      tag->get()->isCurrent = [generation, epoch = currentGen,
                               started = now, expires = keyExpires] {
        const auto live = generation.lock();
        const auto current = ndn::time::system_clock::now();
        return live && live->load(std::memory_order_acquire) == epoch &&
               current >= started && current < expires;
      };
    }
    return TrustSchemaValidator::FastValidateOutcome::Accepted;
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
      std::optional<Certificate> parsedCertificate;
      try {
        Certificate certificate(data);
        valid = certificate.isValid();
        expires = certificate.getValidityPeriod().getPeriod().second;
        parsedCertificate.emplace(std::move(certificate));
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
      if (parsedCertificate) {
        std::vector<Certificate> certs;
        if (const auto existing = state->getTag<ChainCertificatesTag>()) {
          certs = existing->get();
        }
        if (certs.size() < 8) {
          certs.push_back(std::move(*parsedCertificate));
          state->setTag(std::make_shared<ChainCertificatesTag>(std::move(certs)));
        }
      }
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
        m_verifiedFastKeys.clear();
        m_validator->resetVerifiedCertificates();
        state->fail({ValidationError::EXPIRED_CERT, "configured trust anchor is outside validity"});
        return false;
      }
      rootExpiry = std::min(rootExpiry, validity.getPeriod().second);
    }
    if (now >= m_verifiedUntil) {
      m_verifiedFastKeys.clear();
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
      const auto* dataState = dynamic_cast<const ndn::security::DataValidationState*>(state.get());
      if (dataState) {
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
          m_verifiedFastKeys.clear();
          m_validator->resetVerifiedCertificates();
        }
        else {
          m_verifiedUntil = std::min(m_verifiedUntil, lifetime.expires);
          if (m_compiledDataPolicy && dataState) {
            m_compiledDataPolicy->remember(dataState->getOriginalData());
          }
          if (const auto chainCerts = state->getTag<ChainCertificatesTag>()) {
            cacheVerifiedChainCertificatesLocked(chainCerts->get(), lifetime);
          }
        }
      }
    };
  }

  void
  cacheVerifiedChainCertificatesLocked(const std::vector<Certificate>& certs,
                                       const ChainLifetime& lifetime)
  {
    constexpr size_t kMaxVerifiedFastKeys = 256;
    const auto insertEntry = [&](const ndn::Name& lookupName,
                                 const VerifiedFastKeyEntry& entry) {
      const auto it = m_verifiedFastKeys.find(lookupName);
      if (it == m_verifiedFastKeys.end()) {
        if (m_verifiedFastKeys.size() < kMaxVerifiedFastKeys) {
          m_verifiedFastKeys.emplace(lookupName, entry);
        }
        return;
      }
      if (it->second.generation != entry.generation) {
        it->second = entry;
      }
      else if (it->second.notBefore != entry.notBefore ||
               it->second.expires != entry.expires ||
               it->second.keyType != entry.keyType ||
               it->second.spki != entry.spki) {
        it->second.ambiguous = true;
      }
    };
    for (const auto& cert : certs) {
      if (m_verifiedFastKeys.size() >= kMaxVerifiedFastKeys) {
        break;
      }
      try {
        const auto pkSpan = cert.getPublicKey();
        auto publicKey = std::make_shared<ndn::security::transform::PublicKey>();
        publicKey->loadPkcs8(pkSpan);
        const auto keyType = publicKey->getKeyType();
        const auto period = cert.getValidityPeriod().getPeriod();
        VerifiedFastKeyEntry entry{
          period.first,
          std::min(period.second, lifetime.expires),
          std::move(publicKey),
          std::vector<uint8_t>(pkSpan.begin(), pkSpan.end()),
          keyType,
          lifetime.generation,
          false};
        insertEntry(cert.getName(), entry);
        insertEntry(cert.getKeyName(), entry);
      }
      catch (const std::exception&) {
        // Non-standard key formats stay on the standard validator path.
      }
    }
  }

  std::vector<ndn::security::ValidityPeriod> m_rootValidityPeriods;
  std::map<ndn::Name, PinnedKeyEntry> m_pinnedKeys;
  std::map<ndn::Name, VerifiedFastKeyEntry> m_verifiedFastKeys;
  std::optional<CompiledDataPolicy> m_compiledDataPolicy;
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

TrustSchemaValidator::FastValidateOutcome
TrustSchemaValidator::tryFastValidateData(const ndn::Data& data,
                                          ndn::security::ValidationError& error) const
{
  auto& mutableSelf = const_cast<TrustSchemaValidator&>(*this);
  const auto& policy =
    static_cast<const FixedRootPolicy&>(mutableSelf.getPolicy().getInnerPolicy().getInnerPolicy());
  return policy.tryFastValidateData(data, error);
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

namespace {

std::optional<ndn::security::Certificate>
findLocalSigner(ndn::KeyChain& keyChain, const ndn::Name& name, ndn::KeyType type)
{
  try {
    const auto identity = keyChain.getPib().getIdentity(name);
    for (const auto& key : identity.getKeys()) {
      // The PIB also contains trusted public keys for which this actor cannot sign.
      if (key.getKeyType() != type || !keyChain.getTpm().hasKey(key.getName()))
        continue;
      try {
        const auto& certificate = key.getDefaultCertificate();
        if (certificate.isValid())
          return certificate;
      }
      catch (const ndn::security::pib::Pib::Error&) {
        // A key without a default certificate is not provisioned for signing.
      }
    }
  }
  catch (const ndn::security::pib::Pib::Error&) {
    // The caller may supply a certificate from a separate KeyChain.
  }
  return std::nullopt;
}

} // namespace

ndn::security::Certificate
getEcdsaSigningCertificateOrFallback(ndn::KeyChain& keyChain,
                                     const ndn::security::Certificate& fallbackCert)
{
  if (const auto* value = std::getenv("NDNSF_DISABLE_SPLIT_SIGNING")) {
    std::string text(value);
    std::transform(text.begin(), text.end(), text.begin(),
                   [] (unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (!text.empty() && text != "0" && text != "false" && text != "no" && text != "off")
      return fallbackCert;
  }
  if (auto cert = findLocalSigner(keyChain, fallbackCert.getIdentity(), ndn::KeyType::EC))
    return *cert;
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
  if (getCertificateKeyType(identityHintCert) == ndn::KeyType::RSA)
    return identityHintCert;
  ndn::KeyChain keyChain;
  return getRsaEncryptionCertificateOrThrow(keyChain, identityHintCert);
}

ndn::security::SigningInfo
makeEcdsaPreferredSigningInfo(ndn::KeyChain& keyChain,
                              const ndn::Name& identityName)
{
  for (const auto type : {ndn::KeyType::EC, ndn::KeyType::RSA}) {
    if (auto cert = findLocalSigner(keyChain, identityName, type))
      return ndn::security::signingByCertificate(*cert);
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
  options.maxApplicationParametersSize = readSizeEnvironment(
    "NDNSF_SVS_MAX_APP_PARAMS_BYTES", applicationBudget);
  // The pinned ndn-svs Experimental revision replaced maxPiggyDataSize with
  // useMappingPiggyback; preserve the framework's former piggyback default.
  options.useMappingPiggyback = true;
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

} // namespace ndn_service_framework
