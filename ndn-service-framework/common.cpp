#include "common.hpp"

#include <ndn-cxx/security/transform/public-key.hpp>
#include <ndn-cxx/security/validity-period.hpp>
#include <ndn-cxx/util/io.hpp>
#include <ndn-cxx/util/scope.hpp>

#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <sys/syscall.h>
#include <unistd.h>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/property_tree/info_parser.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

namespace ndn_service_framework {

namespace {

/**
 * Own a Face and its isolated event-loop thread.
 * Callers stop the loop before releasing objects that use the Face.
 */
class SvsFaceLoop
{
public:
  ~SvsFaceLoop()
  {
    stop();
  }

  void
  start(boost::asio::io_context& applicationIo)
  {
    std::lock_guard lock(m_startStopMutex);
    if (!m_active->load() || m_thread.joinable()) {
      return;
    }
    m_thread = std::thread([this, &applicationIo, active = m_active] {
      try {
        io.run();
      }
      catch (...) {
        boost::asio::post(applicationIo, [active, failure = std::current_exception()] {
          if (active->load()) {
            std::rethrow_exception(failure);
          }
        });
      }
    });
  }

  void
  stop()
  {
    std::lock_guard lock(m_startStopMutex);
    m_active->store(false);
    io.stop();
    if (m_thread.joinable()) {
      m_thread.join();
    }
  }

  boost::asio::io_context io;
  ndn::Face face{io};

private:
  boost::asio::executor_work_guard<boost::asio::io_context::executor_type> m_guard{
    boost::asio::make_work_guard(io)};
  const std::shared_ptr<std::atomic_bool> m_active = std::make_shared<std::atomic_bool>(true);
  std::mutex m_startStopMutex;
  std::thread m_thread;
};

bool
readSvsFlag(const char* name)
{
  const char* setting = std::getenv(name);
  if (setting == nullptr || setting[0] == '\0' || std::strcmp(setting, "0") == 0) {
    return false;
  }
  if (std::strcmp(setting, "1") == 0) {
    return true;
  }
  throw std::invalid_argument(std::string(name) + " must be unset, 0, or 1");
}

} // namespace

namespace {

uint64_t
validationClock(clockid_t clock)
{
  timespec value{};
  clock_gettime(clock, &value);
  return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

} // namespace

std::shared_ptr<MessageValidator::ValidationTiming>
MessageValidator::ValidationTiming::make(const ndn::Data& data, const char* role)
{
  static const unsigned interval = [] {
    const char* value = std::getenv("NDNSF_SVS_VALIDATION_TRACE");
    if (value == nullptr || std::strcmp(value, "0") == 0) return 0U;
    if (std::strcmp(value, "1") == 0) return 1U;
    if (std::strcmp(value, "16") == 0) return 16U;
    if (std::strcmp(value, "64") == 0) return 64U;
    throw std::invalid_argument("NDNSF_SVS_VALIDATION_TRACE must be 0, 1, 16, or 64");
  }();
  if (interval == 0) {
    return {};
  }
  static std::atomic<uint64_t> sequence{0};
  const auto id = ++sequence;
  const auto mixed = id * uint64_t{11400714819323198485ULL};
  if ((mixed ^ (mixed >> 32)) % interval != 0) return {};
  auto timing = std::make_shared<ValidationTiming>();
  timing->id = id;
  timing->name = data.getName().toUri();
  {
    // An outer Data and its inner encapsulated Data can share one name, so the record
    // needs something that differs between them. Hash the wire encoding and print it
    // as hex; ndn-cxx offers no hex helper on this path.
    const auto wire = data.wireEncode();
    uint8_t hash[SHA256_DIGEST_LENGTH];
    SHA256(wire.data(), wire.size(), hash);
    static const char* digits = "0123456789abcdef";
    timing->role = role;
    timing->digest.reserve(sizeof(hash) * 2);
    for (const auto byte : hash) {
      timing->digest.push_back(digits[byte >> 4]);
      timing->digest.push_back(digits[byte & 0x0f]);
    }
  }
  timing->queuedNs = validationClock(CLOCK_MONOTONIC);
  return timing;
}

void
MessageValidator::ValidationTiming::entered()
{
  enteredNs = validationClock(CLOCK_MONOTONIC);
  enteredCpuNs = validationClock(CLOCK_THREAD_CPUTIME_ID);
  std::fprintf(stderr, "NDNSF_VALIDATION_STAGE event=entered id=%llu tid=%ld mono_ns=%llu "
               "queue_ns=%llu name=%s digest=%s role=%s\n", static_cast<unsigned long long>(id),
               syscall(SYS_gettid), static_cast<unsigned long long>(enteredNs),
               static_cast<unsigned long long>(enteredNs - queuedNs), name.c_str(),
               digest.c_str(), role);
}

void
MessageValidator::ValidationTiming::returned()
{
  const auto stamp = validationClock(CLOCK_MONOTONIC);
  const auto cpu = validationClock(CLOCK_THREAD_CPUTIME_ID);
  std::fprintf(stderr, "NDNSF_VALIDATION_STAGE event=returned id=%llu tid=%ld mono_ns=%llu "
               "entry_span_ns=%llu entry_cpu_ns=%llu\n", static_cast<unsigned long long>(id),
               syscall(SYS_gettid), static_cast<unsigned long long>(stamp),
               static_cast<unsigned long long>(stamp - enteredNs),
               static_cast<unsigned long long>(cpu - enteredCpuNs));
}

void
MessageValidator::ValidationTiming::finished()
{
  const auto stamp = validationClock(CLOCK_MONOTONIC);
  std::fprintf(stderr, "NDNSF_VALIDATION_STAGE event=finished id=%llu tid=%ld mono_ns=%llu "
               "validation_elapsed_ns=%llu\n", static_cast<unsigned long long>(id),
               syscall(SYS_gettid), static_cast<unsigned long long>(stamp),
               static_cast<unsigned long long>(stamp - enteredNs));
}

ndn::svs::SecurityOptions
makeSvsSigningOptions(ndn::KeyChain& applicationKeys,
                       const ndn::security::Certificate& certificate)
{
  // Each KeyChain owns mutable PIB/TPM caches. Share persistent storage, never
  // the application's handle, with the SDK's serial signing worker.
  const auto pib = applicationKeys.getPib().getPibLocator();
  const auto tpm = applicationKeys.getTpm().getTpmLocator();
  std::unique_ptr<ndn::KeyChain> keys;
  if (pib.compare(0, 11, "pib-memory:") == 0 ||
      tpm.compare(0, 11, "tpm-memory:") == 0) {
    // Memory backends are private to an instance, so transfer this one signing
    // identity before starting the worker. No persistent credentials are changed.
    keys = std::make_unique<ndn::KeyChain>("pib-memory:", "tpm-memory:");
    std::array<unsigned char, 32> password{};
    auto wipe = ndn::make_scope_exit([&] { OPENSSL_cleanse(password.data(), password.size()); });
    if (RAND_bytes(password.data(), password.size()) != 1) {
      throw std::runtime_error("cannot protect the private SVS signing identity");
    }
    const auto* bytes = reinterpret_cast<const char*>(password.data());
    const auto bag = applicationKeys.exportSafeBag(certificate, bytes, password.size());
    keys->importSafeBag(*bag, bytes, password.size());
  }
  else {
    keys = std::make_unique<ndn::KeyChain>(pib, tpm);
  }
  struct Owner
  {
    explicit Owner(std::unique_ptr<ndn::KeyChain> keys)
      : keyChain(std::move(keys)), options(*keyChain)
    {
      options.interestSigner = std::make_shared<CommandInterestSigner>(*keyChain);
    }
    std::unique_ptr<ndn::KeyChain> keyChain;
    ndn::svs::SecurityOptions options;
  };
  auto owner = std::make_shared<Owner>(std::move(keys));
  auto options = owner->options;
  // Aliases retain the private KeyChain until the last SDK signer is released.
  options.interestSigner = {owner, owner->options.interestSigner.get()};
  options.dataSigner = {owner, owner->options.dataSigner.get()};
  options.pubSigner = {owner, owner->options.pubSigner.get()};
  options.interestSigner->signingInfo.setSigningKeyName(certificate.getKeyName());
  for (const auto& signer : {options.interestSigner, options.dataSigner, options.pubSigner}) {
    signer->signingInfo.setSignedInterestFormat(ndn::security::SignedInterestFormat::V03);
  }
  options.dataSigner->signingInfo.setSigningCertName(certificate.getName());
  options.pubSigner->signingInfo.setSigningCertName(certificate.getName());
  return options;
}

std::shared_ptr<ndn::svs::SVSPubSub>
makeSvsTransportPubSub(const ndn::Name& group, const ndn::Name& node, ndn::Face& face,
                       ndn::svs::UpdateCallback onUpdate,
                       const ndn::svs::SVSPubSubOptions& options,
                       const ndn::svs::SecurityOptions& security)
{
  if (!readSvsFlag("NDNSF_SVS_ISOLATED_TRANSPORT")) {
    return std::make_shared<ndn::svs::SVSPubSub>(
      group, node, face, std::move(onUpdate), options, security);
  }

#ifdef NDNSF_SVS_HAS_ISOLATED_TRANSPORT
  auto loop = std::make_shared<SvsFaceLoop>();
  auto& applicationIo = face.getIoContext();
  auto* pubSub = new ndn::svs::SVSPubSub(
    group, node, loop->face, std::move(onUpdate), options, security, applicationIo);
  auto owned = std::shared_ptr<ndn::svs::SVSPubSub>(
    pubSub, [loop] (ndn::svs::SVSPubSub* pubSub) {
      // Stop and join the transport loop before the PubSub or its Face dies.
      loop->stop();
      delete pubSub;
    });
  // Run the private loop only after construction installed all subscriptions.
  boost::asio::post(applicationIo, [weak = std::weak_ptr<SvsFaceLoop>(loop),
                                    &applicationIo] {
    if (auto loop = weak.lock()) {
      loop->start(applicationIo);
    }
  });
  return owned;
#else
  throw std::runtime_error(
    "NDNSF_SVS_ISOLATED_TRANSPORT=1 requires an NDN-SVS library built with the "
    "seven-argument SVSPubSub(..., applicationIo) constructor; reconfigure "
    "against matching NDN-SVS headers and library");
#endif
}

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

#ifdef NDNSF_SVS_HAS_ISOLATED_TRANSPORT
size_t
getSvsValidationLaneCount()
{
  const char* value = std::getenv("NDNSF_SVS_VALIDATION_LANES");
  if (!value)
    return 1;
  const std::string setting(value);
  if (setting != "1" && setting != "2" && setting != "4") {
    throw std::invalid_argument("NDNSF_SVS_VALIDATION_LANES must be 1, 2, or 4");
  }
  return static_cast<size_t>(setting[0] - '0');
}

class IsolatedSvsValidator final : public ndn::svs::BaseValidator
{
private:
  static constexpr size_t MAX_PENDING = 1024;

  struct Admission
  {
    std::atomic_bool closed{false};
    std::atomic_size_t pending{0};
    std::atomic_size_t nextLane{0};
  };

  struct Lane
  {
    Lane(ndn::Face& applicationFace, const std::string& trustSchema)
      : validator(std::make_shared<MessageValidator>(trustSchema, std::nullopt, &loop.face))
    {
      loop.start(applicationFace.getIoContext());
    }

    SvsFaceLoop loop;
    const std::shared_ptr<MessageValidator> validator;
  };

  struct Pending
  {
    Pending(std::shared_ptr<Admission> admission, boost::asio::io_context& io,
            const ndn::Data& packet,
            ndn::security::DataValidationSuccessCallback success,
            ndn::security::DataValidationFailureCallback failure)
      : admission(std::move(admission)), data(packet), success(std::move(success))
      , failure(std::move(failure)), timer(io)
    {
      timer.expires_after(std::chrono::seconds(5));
    }

    ~Pending()
    {
      --admission->pending;
    }

    void
    finish(const ndn::Data* validated, const ndn::security::ValidationError* error)
    {
      // All completions and the timer belong to this lane's executor.
      if (finished) return;
      finished = true;
      timer.cancel();
      if (!admission->closed.load()) {
        if (error != nullptr) {
          if (failure) failure(data, *error);
        }
        else if (std::chrono::steady_clock::now() >= timer.expiry()) {
          if (failure) failure(data, {ndn::security::ValidationError::IMPLEMENTATION_ERROR,
                                     "SVS validation deadline expired"});
        }
        else if (success && validated != nullptr) {
          success(*validated);
        }
      }
      // Release invocation tickets at the terminal callback. The validation's
      // own admission credit remains held until any late certificate work drains.
      success = {};
      failure = {};
    }

    const std::shared_ptr<Admission> admission;
    const ndn::Data data;
    ndn::security::DataValidationSuccessCallback success;
    ndn::security::DataValidationFailureCallback failure;
    boost::asio::steady_timer timer;
    bool finished = false;
  };

public:
  IsolatedSvsValidator(ndn::Face& applicationFace, const std::string& trustSchema,
                       std::shared_ptr<MessageValidator> applicationValidator)
    : m_applicationValidator(std::move(applicationValidator))
  {
    const size_t count = getSvsValidationLaneCount();
    for (size_t i = 0; i < count; ++i) {
      m_lanes.push_back(std::make_unique<Lane>(applicationFace, trustSchema));
    }
  }

  ~IsolatedSvsValidator() override
  {
    m_admission->closed.store(true);
    for (const auto& lane : m_lanes) lane->loop.stop();
  }

  void
  validate(const ndn::Data& data,
           const ndn::security::DataValidationSuccessCallback& success,
           const ndn::security::DataValidationFailureCallback& failure) override
  {
    if (m_admission->closed.load() || data.wireEncode().size() > ndn::MAX_NDN_PACKET_SIZE) {
      failure(data, {ndn::security::ValidationError::IMPLEMENTATION_ERROR,
                     "SVS validation closed or packet exceeds its bound"});
      return;
    }
    if (m_admission->pending.fetch_add(1) >= MAX_PENDING) {
      --m_admission->pending;
      failure(data, {ndn::security::ValidationError::IMPLEMENTATION_ERROR,
                     "SVS validation capacity exhausted"});
      return;
    }
    const auto index = m_admission->nextLane.fetch_add(1) % m_lanes.size();
    const auto& lane = m_lanes[index];
    std::shared_ptr<Pending> pending;
    try {
      pending = std::make_shared<Pending>(m_admission, lane->loop.io, data, success, failure);
    }
    catch (...) {
      --m_admission->pending;
      throw;
    }
    // Arm on the lane before its validation entry. The expiry was fixed before
    // publishing the Pending object, so time spent in either queue still counts.
    boost::asio::post(lane->loop.io, [pending] {
      pending->timer.async_wait([pending](const auto& error) {
        if (!error) {
          const ndn::security::ValidationError expired(
            ndn::security::ValidationError::IMPLEMENTATION_ERROR, "SVS validation deadline expired");
          pending->finish(nullptr, &expired);
        }
      });
    });
    lane->validator->validate(data,
      [pending](const ndn::Data& validated) { pending->finish(&validated, nullptr); },
      [pending](const ndn::Data&, const auto& error) { pending->finish(nullptr, &error); });
  }

  void
  validate(const ndn::Interest& interest,
           const ndn::security::InterestValidationSuccessCallback& success,
           const ndn::security::InterestValidationFailureCallback& failure) override
  {
    m_applicationValidator->validate(interest, success, failure);
  }

private:
  const std::shared_ptr<MessageValidator> m_applicationValidator;
  const std::shared_ptr<Admission> m_admission = std::make_shared<Admission>();
  std::vector<std::unique_ptr<Lane>> m_lanes;
};

class SvsEncapsulatedValidationRouter final : public ndn::svs::BaseValidator
{
public:
  SvsEncapsulatedValidationRouter(std::shared_ptr<ndn::svs::BaseValidator> segmented,
                                  std::shared_ptr<ndn::svs::BaseValidator> unsegmented)
    : m_segmented(std::move(segmented))
    , m_unsegmented(std::move(unsegmented))
  {
  }

  void
  validate(const ndn::Data& data,
           const ndn::security::DataValidationSuccessCallback& success,
           const ndn::security::DataValidationFailureCallback& failure) override
  {
    const auto& name = data.getName();
    const bool segmented = data.getFinalBlock().has_value() ||
                           (!name.empty() && name[-1].isSegment());
    (segmented ? m_segmented : m_unsegmented)->validate(data, success, failure);
  }

  void
  validate(const ndn::Interest& interest,
           const ndn::security::InterestValidationSuccessCallback& success,
           const ndn::security::InterestValidationFailureCallback& failure) override
  {
    m_segmented->validate(interest, success, failure);
  }

private:
  const std::shared_ptr<ndn::svs::BaseValidator> m_segmented;
  const std::shared_ptr<ndn::svs::BaseValidator> m_unsegmented;
};
#endif

} // namespace

void
configureSvsValidation(ndn::svs::SecurityOptions& security, ndn::Face& applicationFace,
                       const std::string& trustSchema,
                       const std::shared_ptr<MessageValidator>& applicationValidator)
{
  security.validator = applicationValidator;
  security.encapsulatedDataValidator = applicationValidator->makeEncapsulatedValidator();
  if (!readSvsFlag("NDNSF_SVS_ISOLATED_VALIDATION")) {
    return;
  }

#ifdef NDNSF_SVS_HAS_ISOLATED_TRANSPORT
  if (!readSvsFlag("NDNSF_SVS_ISOLATED_TRANSPORT")) {
    throw std::invalid_argument(
      "NDNSF_SVS_ISOLATED_VALIDATION=1 requires NDNSF_SVS_ISOLATED_TRANSPORT=1");
  }
  auto isolated = std::make_shared<IsolatedSvsValidator>(
    applicationFace, trustSchema, applicationValidator);
  security.encapsulatedDataValidator = std::make_shared<SvsEncapsulatedValidationRouter>(
    std::move(security.encapsulatedDataValidator), isolated);
  security.validator = std::move(isolated);
#else
  throw std::runtime_error(
    "NDNSF_SVS_ISOLATED_VALIDATION=1 requires the split NDN-SVS transport SDK");
#endif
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
  const bool suppress = readSvsFlag("NDNSF_SVS_SUPPRESS_UNSOLICITED_DATA");
#ifdef NDNSF_SVS_HAS_SUPPRESS_UNSOLICITED_DATA
  options.suppressUnsolicitedData = suppress;
#else
  if (suppress) {
    throw std::invalid_argument("NDNSF_SVS_SUPPRESS_UNSOLICITED_DATA requires SDK support");
  }
#endif
  // Authenticated mappings can include small publications. Named retrieval remains available.
#if defined(NDNSF_SVS_HAS_PARALLEL_INLINE_VALIDATION) && defined(NDNSF_SVS_HAS_ISOLATED_TRANSPORT)
  options.parallelInlineValidation =
    options.syncProtocol.version == ndn::svs::SvsProtocolVersion::V3 &&
    readSvsFlag("NDNSF_SVS_ISOLATED_TRANSPORT") &&
    readSvsFlag("NDNSF_SVS_ISOLATED_VALIDATION") && getSvsValidationLaneCount() > 1;
#endif
#ifdef NDNSF_SVS_HAS_MAPPING_PIGGYBACK_OPTION
  options.useMappingPiggyback = true;
#else
  // The multi-worker NDN-SVS SDK enables piggybacking by default; widen its
  // per-publication eligibility so NDNSF control messages travel inline.
  options.maxPiggyDataSize = readSizeEnvironment("NDNSF_SVS_MAX_PIGGY_BYTES", 8192);
#endif
  const ndn::svs::SVSPubSubOptions libraryDefaults;
  const auto applicationBudget = options.maxApplicationParametersSize == libraryDefaults.maxApplicationParametersSize ?
      6144 : options.maxApplicationParametersSize;
  options.maxApplicationParametersSize = readSizeEnvironment(
    "NDNSF_SVS_MAX_APP_PARAMS_BYTES", applicationBudget);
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
