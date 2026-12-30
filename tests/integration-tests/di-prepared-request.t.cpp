#include "tests/boost-test.hpp"
#include "ndn-service-framework/HybridMessageCrypto.hpp"
#include "ndn-service-framework/common.hpp"
#include "tests/fixtures/spec182/native-qwen-config.hpp"
#include "tests/fixtures/test-resource-paths.hpp"

#include <ndn-cxx/util/io.hpp>

#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeAuthenticatedGrantClient.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV3.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV4.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderReadiness.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ConversationStateBinding.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Runtime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Provider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProtectedRuntime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedProvider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModelPackage.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Conversation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/wan-video-request.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/RuntimeTestAccess.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-whole-region-entry.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeSessionCache.hpp"
#include "ndnsf-distributed-repo/FilesystemRepoStoreBackend.hpp"
#include "ndnsf-distributed-repo/RepoCore.hpp"
#include "ndnsf-distributed-repo/RepoEncryptedLargeDataStore.hpp"
#include "ndnsf-distributed-repo/RepoSourceProvider.hpp"
#include "ndn-service-framework/PolicyStatus.hpp"
#include "ndnsf-integration-fixture.hpp"
#include "fixture-controller-status.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestEnvelope.hpp"
#include "isolated-test-trust.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"
#include "tests/unit-tests/generic-dynamic-api-fixture.hpp"

#include <boost/asio/post.hpp>
#include <boost/test/unit_test.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <ndn-cxx/security/signing-helpers.hpp>

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>
#include <sys/wait.h>

namespace {

using namespace ndnsf::di;
using ndn_service_framework::test::ScopedEnvironmentValue;

std::vector<std::uint8_t>
float32Triplet(float first, float second, float third)
{
  static_assert(sizeof(float) == 4, "fixture requires 32-bit float");
  const std::array<float, 3> values{first, second, third};
  std::vector<std::uint8_t> payload(sizeof(values));
  std::memcpy(payload.data(), values.data(), payload.size());
  return payload;
}

TensorBundle
fixtureTensor(std::string name, float first, float second, float third)
{
  return makeEncodedTensorBundle(name, {
    {name, TensorElementType::Float32, {1, 3}, float32Triplet(first, second, third)}});
}

#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
struct Spec194PlacementCapture
{
  std::mutex mutex;
  bool called = false;
  std::string inputSnapshotDigest;
  std::string proposalSnapshotDigest;
  std::string decisionSnapshotDigest;
  std::string decisionStatus;
  std::string proposalStrategy;
};

class Spec194RecordingV4Placement final : public CooperativePlacementStrategy
{
public:
  explicit Spec194RecordingV4Placement(
    std::shared_ptr<Spec194PlacementCapture> capture)
    : m_capture(std::move(capture))
    , m_delegate(std::make_shared<NativeObservationAwarePlacementV4>())
  {}

  NativeStrategyIdentity identity() const override
  {
    const auto delegate = m_delegate->identity();
    NativeStrategyIdentity result{
      "spec194-recording-observation-aware-v4", delegate.version,
      nativePlanningDigest(nativeCanonicalJson(NativeJson{
        {"delegate_name", delegate.name},
        {"delegate_configuration_digest", delegate.configurationDigest},
        {"recorder", "snapshot-binding-v1"}})), delegate.deterministic};
    result.validate();
    return result;
  }

  NativeRolePlacementProposalV3 proposeRoles(
    const NativeOfferBindingContext& context, const std::string& ackClosedDigest,
    const std::vector<NativeSelectionRoleV3>& roles,
    const std::vector<NativeAdmittedOfferV3>& offers, std::uint64_t nowMs,
    const ExtensionControl& control) const override
  {
    auto proposal = m_delegate->proposeRoles(
      context, ackClosedDigest, roles, offers, nowMs, control);
    proposal.strategy = identity();
    std::lock_guard<std::mutex> lock(m_capture->mutex);
    m_capture->called = true;
    m_capture->inputSnapshotDigest = context.placementObservationSnapshotDigest;
    m_capture->proposalSnapshotDigest =
      proposal.context.placementObservationSnapshotDigest;
    m_capture->proposalStrategy = proposal.strategy.name;
    if (proposal.placementDecisionV4) {
      const auto& decision = *proposal.placementDecisionV4;
      const auto snapshot = decision.find("snapshot_digest");
      if (snapshot != decision.end() && snapshot->is_string())
        m_capture->decisionSnapshotDigest = snapshot->get<std::string>();
      if (decision.contains("status") && decision.at("status").is_string())
        m_capture->decisionStatus = decision.at("status").get<std::string>();
    }
    return proposal;
  }

private:
  std::shared_ptr<Spec194PlacementCapture> m_capture;
  std::shared_ptr<const NativeObservationAwarePlacementV4> m_delegate;
};
#endif

// The C-04 qualification contract gives each native case a 60-second bound.
// Use that same bound for normal and sanitizer selectors: the Runtime drain
// includes native client and Face cleanup, and a busy host must not turn a
// valid lifecycle completion into a five-second scheduling failure. A true
// stuck worker still fails within this explicit qualification deadline.
std::chrono::seconds testDrainTimeout()
{
  return std::chrono::seconds(60);
}

// Keep the conversation result observation independent of libstdc++'s
// std::future shared-state bookkeeping.  The fixture pumps a borrowed Face
// while a native request blocks in another C++ thread; result state is shared
// separately from the thread owner so a worker can never destroy the object
// that owns (and joins) that same worker.
struct ConversationResultState
{
  std::mutex mutex;
  std::optional<Result> value;
  std::exception_ptr error;
  std::atomic<bool> ready{false};
};

struct ConversationResultObservation
{
  RequestHandle handle;
  std::shared_ptr<ConversationResultState> state;
  std::thread worker;

  ~ConversationResultObservation()
    noexcept
  {
    try {
      // A failed pump must actively release the native wait before joining;
      // otherwise cleanup would wait for the full result timeout.  The worker
      // captures only state and handle, never this owner.
      handle.cancel();
    }
    catch (...) {
      // Cleanup must remain non-throwing even if the production cancellation
      // callback reports an already-closing executor.
    }
    if (worker.joinable()) {
      try {
        worker.join();
      }
      catch (...) {
        // A joinable worker is never owned by itself; any join failure is an
        // unrecoverable fixture invariant violation and must not escape a
        // noexcept destructor.
        std::terminate();
      }
    }
  }

  Result get()
  {
    if (worker.joinable())
      worker.join();
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->error)
      std::rethrow_exception(state->error);
    if (!state->value)
      throw std::runtime_error("Di conversation result observation is empty");
    return std::move(*state->value);
  }
};

// Exercise the public blocking User::run() entry point while the
// integration fixture pumps the same borrowed Face used by the native
// requester.  The worker owns only the immutable model/input/options and the
// result state; the observation owner joins it before the fixture can be
// destroyed.  The request deadline bounds cleanup if the production chain
// fails before producing a result.
struct PreparedRunObservation
{
  std::shared_ptr<ConversationResultState> state;
  std::thread worker;

  ~PreparedRunObservation() noexcept
  {
    if (worker.joinable()) {
      try {
        worker.join();
      }
      catch (...) {
        std::terminate();
      }
    }
  }

  Result get()
  {
    if (worker.joinable())
      worker.join();
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->error)
      std::rethrow_exception(state->error);
    if (!state->value)
      throw std::runtime_error("Di prepared run observation is empty");
    return std::move(*state->value);
  }
};

std::shared_ptr<PreparedRunObservation>
startPreparedRunObservation(User user, PreparedModel model, Input input, RequestOptions options)
{
  auto observation = std::make_shared<PreparedRunObservation>();
  observation->state = std::make_shared<ConversationResultState>();
  const auto state = observation->state;
  observation->worker = std::thread([state, user = std::move(user), model = std::move(model),
                                     input = std::move(input), options] () mutable {
    try {
      auto result = user.run(model, input, options);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->value = std::move(result);
      }
    }
    catch (...) {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->error = std::current_exception();
    }
    state->ready.store(true, std::memory_order_release);
  });
  return observation;
}

std::shared_ptr<ConversationResultObservation>
startConversationResultObservation(RequestHandle handle,
                                   std::chrono::seconds timeout)
{
  auto observation = std::make_shared<ConversationResultObservation>();
  observation->handle = handle;
  observation->state = std::make_shared<ConversationResultState>();
  const auto state = observation->state;
  observation->worker = std::thread([state, handle, timeout] {
    try {
      auto result = handle.result(timeout);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->value = std::move(result);
      }
    }
    catch (...) {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->error = std::current_exception();
    }
    state->ready.store(true, std::memory_order_release);
  });
  return observation;
}

// The same explicit state/owner split is used for drain() observations.  It
// removes std::async/future wait bookkeeping from the borrowed-Face fixture
// while retaining a join barrier for every detached native wait.
struct BooleanResultState
{
  std::mutex mutex;
  std::optional<bool> value;
  std::exception_ptr error;
  std::atomic<bool> ready{false};
};

struct BooleanResultObservation
{
  std::shared_ptr<BooleanResultState> state;
  std::thread worker;

  ~BooleanResultObservation() noexcept
  {
    if (worker.joinable()) {
      try {
        worker.join();
      }
      catch (...) {
        std::terminate();
      }
    }
  }

  bool get()
  {
    if (worker.joinable())
      worker.join();
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->error)
      std::rethrow_exception(state->error);
    if (!state->value)
      throw std::runtime_error("Di boolean observation is empty");
    return *state->value;
  }
};

std::shared_ptr<BooleanResultObservation>
startBooleanResultObservation(std::function<bool()> operation)
{
  auto observation = std::make_shared<BooleanResultObservation>();
  observation->state = std::make_shared<BooleanResultState>();
  const auto state = observation->state;
  observation->worker = std::thread([state, operation = std::move(operation)] {
    try {
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->value = operation();
      }
    }
    catch (...) {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->error = std::current_exception();
    }
    state->ready.store(true, std::memory_order_release);
  });
  return observation;
}

void
pumpUntilBooleanResultReady(
  ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
  const std::shared_ptr<BooleanResultObservation>& observation,
  std::chrono::seconds budget)
{
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!observation->state->ready.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    environment.pumpUntil([] { return false; });
  }
  if (!observation->state->ready.load(std::memory_order_acquire))
    throw std::runtime_error("Di boolean result pump deadline expired");
}

struct PreparedModelState
{
  std::mutex mutex;
  std::optional<PreparedModel> value;
  std::exception_ptr error;
  std::atomic<bool> ready{false};
};

struct PreparedModelObservation
{
  std::shared_ptr<Runtime> runtime;
  std::shared_ptr<PreparedModelState> state;
  std::thread worker;

  ~PreparedModelObservation() noexcept
  {
    if (worker.joinable()) {
      try {
        if (runtime)
          runtime->close();
        worker.join();
      }
      catch (...) { std::terminate(); }
    }
  }

  PreparedModel get()
  {
    if (worker.joinable())
      worker.join();
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->error)
      std::rethrow_exception(state->error);
    if (!state->value)
      throw std::runtime_error("Spec189 prepared model observation is empty");
    return std::move(*state->value);
  }
};

std::shared_ptr<PreparedModelObservation>
startPreparedModelObservation(const std::shared_ptr<Runtime>& runtime)
{
  auto observation = std::make_shared<PreparedModelObservation>();
  observation->runtime = runtime;
  observation->state = std::make_shared<PreparedModelState>();
  const auto state = observation->state;
  observation->worker = std::thread([state, runtime] {
    try {
      auto value = runtime->user().prepare();
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->value = std::move(value);
      }
    }
    catch (...) {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->error = std::current_exception();
    }
    state->ready.store(true, std::memory_order_release);
  });
  return observation;
}

void
pumpUntilPreparedModelReady(
  ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
  const std::shared_ptr<PreparedModelObservation>& observation,
  std::chrono::seconds budget)
{
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!observation->state->ready.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline)
    environment.pumpUntil([] { return false; });
  if (!observation->state->ready.load(std::memory_order_acquire)) {
    // A failed pump must release the production preparation wait before the
    // owner joins its worker; otherwise the fixture would hang in destructor.
    if (observation->runtime)
      observation->runtime->close();
    const auto cancelDeadline = std::chrono::steady_clock::now() +
                                std::chrono::seconds(5);
    while (!observation->state->ready.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < cancelDeadline)
      environment.pumpUntil([] { return false; });
  }
  if (!observation->state->ready.load(std::memory_order_acquire))
    throw std::runtime_error("Spec189 prepared model pump deadline expired");
}

void
pumpUntilConversationResultReady(
  ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
  const std::shared_ptr<ConversationResultObservation>& observation,
  std::chrono::seconds budget)
{
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!observation->state->ready.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    // Complete one bounded face-pump chunk before checking the worker flag.
    // Keeping the predicate out of pumpFaces avoids sanitizer-sensitive
    // exception unwinding through a callback that captures test state.
    environment.pumpUntil([] { return false; });
  }
  if (!observation->state->ready.load(std::memory_order_acquire))
    throw std::runtime_error("Di conversation result pump deadline expired");
}

void
pumpUntilRequestTerminal(
  ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
  const RequestHandle& handle, std::chrono::seconds budget)
{
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (handle.status() == RequestStatus::Pending &&
         std::chrono::steady_clock::now() < deadline)
    environment.pumpUntil([] { return false; });
  if (handle.status() == RequestStatus::Pending)
    throw std::runtime_error("Di request terminal pump deadline expired");
}

// Hold a public completion callback while a Conversation failure becomes
// visible. The native terminal hook must open the next turn before this gate
// is released, without adding a production test seam.
struct DelayedConversationCompletion
{
  DelayedConversationCompletion()
    : entered(std::make_shared<std::promise<void>>()),
      enteredFuture(entered->get_future().share()),
      releasePromise(std::make_shared<std::promise<void>>()),
      releaseFuture(releasePromise->get_future().share())
  {
  }

  ~DelayedConversationCompletion() noexcept
  {
    release();
  }

  std::function<void(std::exception_ptr, std::optional<Result>)> callback() const
  {
    const auto enteredPromise = entered;
    const auto release = releaseFuture;
    return [enteredPromise, release](std::exception_ptr,
                                     std::optional<Result>) {
      try { enteredPromise->set_value(); }
      catch (...) {}
      release.wait();
    };
  }

  bool wait(std::chrono::seconds timeout) const
  {
    return enteredFuture.wait_for(timeout) == std::future_status::ready;
  }

  void release() const
  {
    try { releasePromise->set_value(); }
    catch (...) {}
  }

  std::shared_ptr<std::promise<void>> entered;
  std::shared_future<void> enteredFuture;
  std::shared_ptr<std::promise<void>> releasePromise;
  std::shared_future<void> releaseFuture;
};

void
pumpUntilPreparedRunReady(
  ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
  const std::shared_ptr<PreparedRunObservation>& observation,
  std::chrono::seconds budget)
{
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!observation->state->ready.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    environment.pumpUntil([] { return false; });
  }
  if (!observation->state->ready.load(std::memory_order_acquire))
    throw std::runtime_error("Di prepared run pump deadline expired");
}

void
pumpUntilConversationResultsReady(
  ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
  const std::shared_ptr<ConversationResultObservation>& first,
  const std::shared_ptr<ConversationResultObservation>& second,
  std::chrono::seconds budget)
{
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while ((!first->state->ready.load(std::memory_order_acquire) ||
          !second->state->ready.load(std::memory_order_acquire)) &&
         std::chrono::steady_clock::now() < deadline) {
    // Keep the predicate-free bounded pump used by the conversation helper;
    // readiness is observed through explicit C++ state owned outside the
    // worker thread.
    environment.pumpUntil([] { return false; });
  }
  if (!first->state->ready.load(std::memory_order_acquire) ||
      !second->state->ready.load(std::memory_order_acquire))
    throw std::runtime_error("Di conversation result pair pump deadline expired");
}

// Keep the synchronous busy-turn exception boundary out of the large
// integration test frame.  The production Conversation guard remains the
// subject under test; this helper only keeps the expected exception object
// and its unwinding in a small, independently protected C++ frame.
bool conversationRejectsBusyTurn(Conversation& conversation,
                                 const RequestOptions& options)
{
  try {
    (void)conversation.request(Input::inlineBytes({0x09}), options);
  }
  catch (const DiError& error) {
    return error.code() == "CONVERSATION_TURN_IN_PROGRESS";
  }
  return false;
}

void writeEd25519KeyPair(const std::filesystem::path& privatePath,
                         const std::filesystem::path& publicPath)
{
  std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
    EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr), EVP_PKEY_CTX_free);
  if (!context || EVP_PKEY_keygen_init(context.get()) != 1)
    throw std::runtime_error("cannot initialize fixture key generator");
  EVP_PKEY* raw = nullptr;
  if (EVP_PKEY_keygen(context.get(), &raw) != 1)
    throw std::runtime_error("cannot generate fixture key");
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(raw, EVP_PKEY_free);
  std::unique_ptr<BIO, decltype(&BIO_free)> privateBio(
    BIO_new_file(privatePath.c_str(), "wb"), BIO_free);
  std::unique_ptr<BIO, decltype(&BIO_free)> publicBio(
    BIO_new_file(publicPath.c_str(), "wb"), BIO_free);
  if (!privateBio || !publicBio ||
      PEM_write_bio_PrivateKey(privateBio.get(), key.get(), nullptr, nullptr, 0,
                               nullptr, nullptr) != 1 ||
      PEM_write_bio_PUBKEY(publicBio.get(), key.get()) != 1)
    throw std::runtime_error("cannot write fixture key");
  std::filesystem::permissions(privatePath,
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::replace);
}

void writeEd25519PrivateKey(const std::filesystem::path& privatePath,
                            const std::shared_ptr<EVP_PKEY>& key)
{
  std::unique_ptr<BIO, decltype(&BIO_free)> privateBio(
    BIO_new_file(privatePath.c_str(), "wb"), BIO_free);
  if (!privateBio || !key ||
      PEM_write_bio_PrivateKey(privateBio.get(), key.get(), nullptr, nullptr, 0,
                               nullptr, nullptr) != 1)
    throw std::runtime_error("cannot write fixture private key");
  std::filesystem::permissions(privatePath,
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
    std::filesystem::perm_options::replace);
}

std::string publicKeyDigest(const std::filesystem::path& path)
{
  std::ifstream input(path);
  const std::string pem((std::istreambuf_iterator<char>(input)),
                        std::istreambuf_iterator<char>());
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(
    BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
    PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
  if (!key) throw std::runtime_error("cannot read fixture public key");
  std::string raw(32, '\0');
  std::size_t size = raw.size();
  if (EVP_PKEY_get_raw_public_key(key.get(),
        reinterpret_cast<unsigned char*>(raw.data()), &size) != 1 || size != raw.size())
    throw std::runtime_error("fixture public key is not Ed25519");
  return nativePlanningDigest(raw);
}

std::shared_ptr<EVP_PKEY> deterministicEd25519Key(unsigned char seed)
{
  std::array<unsigned char, 32> bytes{};
  bytes.fill(seed);
  auto* raw = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
                                            bytes.data(), bytes.size());
  if (!raw) throw std::runtime_error("cannot create fixture Ed25519 key");
  return {raw, EVP_PKEY_free};
}

std::string rawPublicKey(const std::shared_ptr<EVP_PKEY>& key)
{
  std::string raw(32, '\0');
  std::size_t size = raw.size();
  if (!key || EVP_PKEY_get_raw_public_key(key.get(),
        reinterpret_cast<unsigned char*>(raw.data()), &size) != 1 || size != raw.size())
    throw std::runtime_error("cannot extract fixture Ed25519 public key");
  return raw;
}

std::string publicKeyPem(const std::shared_ptr<EVP_PKEY>& key)
{
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
  if (!bio || PEM_write_bio_PUBKEY(bio.get(), key.get()) != 1)
    throw std::runtime_error("cannot encode fixture Ed25519 public key");
  char* data = nullptr;
  const auto size = BIO_get_mem_data(bio.get(), &data);
  return std::string(data, size > 0 ? static_cast<std::size_t>(size) : 0);
}

std::string signDigest(const std::shared_ptr<EVP_PKEY>& key, const std::string& value)
{
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
    EVP_MD_CTX_new(), EVP_MD_CTX_free);
  if (!context || EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr, key.get()) != 1)
    throw std::runtime_error("cannot initialize fixture offer signer");
  std::array<unsigned char, 64> signature{};
  std::size_t size = signature.size();
  if (EVP_DigestSign(context.get(), signature.data(), &size,
                     reinterpret_cast<const unsigned char*>(value.data()), value.size()) != 1 ||
      size != signature.size())
    throw std::runtime_error("cannot sign fixture provider offer");
  std::array<unsigned char, 89> encoded{};
  if (EVP_EncodeBlock(encoded.data(), signature.data(), static_cast<int>(size)) != 88)
    throw std::runtime_error("cannot encode fixture provider offer signature");
  return std::string(reinterpret_cast<const char*>(encoded.data()), 88);
}

class RuntimeFixture
{
public:
  explicit RuntimeFixture(bool streaming = false, bool qwenStreaming = false,
                          std::size_t maxPayloadBytes = 32, bool onnxHybrid = false,
                          bool full = false)
    : root(std::filesystem::temp_directory_path() /
           ("di-prepared-request-" + std::to_string(::getpid()) + "-" +
            std::to_string(++sequence)))
  {
    std::filesystem::create_directories(root);
    testTrust = std::make_unique<ndn_service_framework::test::IsolatedTestTrust>();
    ndn::KeyChain trustKeyChain{"pib-memory:", "tpm-memory:"};
    const auto controllerCertificate = testTrust->createTestIdentityCertificate(
      trustKeyChain, ndn::Name("/aa"));
    const auto controllerPath = (root / "controller.cert").string();
    ndn::io::save(controllerCertificate, controllerPath);
    controllerEnvironment = std::make_unique<ScopedEnvironmentValue>(
      "NDNSF_CONTROLLER_CERT_FILE", controllerPath.c_str());
    writeEd25519KeyPair(root / "requester.pem", root / "requester-public.pem");
    writeEd25519KeyPair(root / "authority.pem", root / "authority-public.pem");
    writeEd25519KeyPair(root / "offer.pem", root / "offer-public.pem");
    {
      std::ofstream key(root / "conversation.key", std::ios::binary);
      const std::string bytes(32, 'k');
      key.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      key.close();
      std::filesystem::permissions(root / "conversation.key",
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace);
    }

    NativeCanonicalSource source;
    NativeModelDescriptor descriptor;
    NativeJson catalog = NativeJson::object();
    const auto control = NativeAssemblyControl{
      std::chrono::steady_clock::now() + std::chrono::seconds(30), [] {},
      1 << 20, 1 << 20};
    if (qwenStreaming) {
      const auto qwenBytes = fixture::makeQwenNativeConfigOnnxSource();
      source.modelBytes.assign(qwenBytes.begin(), qwenBytes.end());
      const auto sourceIdentity = canonicalOnnxSourceIdentity(source, control);
      const std::string role = "/LLM/Pipeline/Stage/0";
      const std::string manifestDigest = nativePlanningDigest("di-qwen-manifest");
      const std::string protectionEpoch = "epoch-1";
      // The provider fixture's grant publication source intentionally binds the
      // shared fixture profile; keep the Qwen source/model identity distinct
      // while using the same authorized artifact profile at this boundary.
      const std::string artifactProfileDigest = nativePlanningDigest("fixture-profile");
      const std::string qwenGraphDigest =
        "sha256:8f901f484f07440aef844373c95d64b6462bcbc90c0070087b4c85c78a0de2b2";
      descriptor = fixture::completeModel({
        "QwenFixture", nativePlanningDigest("di-qwen-content"),
        nativePlanningDigest("di-qwen-semantics"), qwenGraphDigest,
        "onnx", "float32", "qwen", "1"});
      descriptor.sourceRevision = "pinned-r1";
      const std::string sourceDigest = nativePlanningDigest(
        source.modelBytes.data(), source.modelBytes.size());
      const NativeJson stateInputs = {{role, {{"attention_kv_in", {"attention_kv_in"}},
        {"recurrent_state_in", {"recurrent_state_in"}},
        {"convolution_state_in", {"convolution_state_in"}}}}};
      const NativeJson stateOutputs = {{role, {{"attention_kv_out", {"attention_kv_out"}},
        {"recurrent_state_out", {"recurrent_state_out"}},
        {"convolution_state_out", {"convolution_state_out"}}}}};
      catalog = {
        {"schema", "ndnsf-di-native-request-catalog-v1"},
        {"model", nativeParseJson(descriptor.canonicalJson())},
        {"source", {{"file", "model.onnx"}, {"data_name", "/fixture/qwen/source"},
          {"digest", sourceDigest}, {"model_manifest_digest", manifestDigest},
          {"canonical_graph_digest", sourceIdentity.graphDigest}}},
        {"recipe", {{"artifact_profile_digest", artifactProfileDigest},
          {"assembler_descriptor_digest", nativePlanningDigest("di-qwen-assembler")},
          {"backend_abi", "fixture-abi"}, {"precision", "float32"},
          {"quantization", "none"}, {"layout", "native"}, {"padding", "none"},
          {"protection_epoch", protectionEpoch}, {"max_source_bytes", 1 << 20},
          {"max_assembled_bytes", 1 << 20}, {"max_nodes", 64}}},
        {"publication", {{"artifact_root", "/fixture/qwen/artifacts"}}},
        // The Qwen generation envelope carries tokenizer/state metadata in
        // addition to the inline input; use the maintained native-config
        // bound rather than the compact YOLO fixture's 32-byte probe limit.
        {"input_format", "OPAQUE"}, {"max_payload_bytes", 4096},
        {"conversation_input", {{"kind", "OPAQUE_BYTE_TOKEN_IDS"}}},
        {"splitter", {{"kind", "QWEN"},
          {"layer_ranges", NativeJson::array({NativeJson::array({0, 2})})},
          {"artifact_digests_by_role", {{role, nativePlanningDigest("di-qwen-artifact")}}},
          {"weight_bytes_by_role", {{role, 1}}}, {"roles", {role}},
          {"resources_by_role", {{role, nativeParseJson(NativeRoleResourceRequirement{
            {"onnxruntime"}, 1U << 20, 0, 0, 0, 0, 1.0}.canonicalJson())}}},
          {"tensor_degrees", {1}}, {"input_ingress_role", role},
          {"result_egress_role", role}}},
        {"node_mapping", {{"embedding", {0}}, {"layer-00", {1}},
          {"layer-01", {2}}, {"final-norm-head", {3, 4, 5, 6, 7, 8, 9}}}},
        {"state_inputs", stateInputs}, {"state_outputs", stateOutputs}};
    }
    else if (onnxHybrid) {
      std::ifstream sourceFile(
        ndnsf::test::testFixturePath("spec261/conv-bypass.onnx").string(), std::ios::binary);
      if (!sourceFile.good()) throw std::runtime_error("missing Conv fixture");
      source.modelBytes.assign(std::istreambuf_iterator<char>(sourceFile), {});
      const auto control = NativeAssemblyControl{
        std::chrono::steady_clock::now() + std::chrono::seconds(30), [] {},
        1 << 22, 1 << 22};
      descriptor = fixture::completeModel({
        "ConvBypass", nativePlanningDigest("conv-bypass-content"),
        nativePlanningDigest("conv-bypass-semantics"), nativePlanningDigest("placeholder"),
        "onnx", "float32", "fixture", "1"});
      const auto inspected = inspectNativeOnnxSourceGraph(source, descriptor, control);
      descriptor.graphDigest = inspected.graph.graphDigest;
      const auto identity = canonicalOnnxSourceIdentity(source, control);
      const std::string boundary = inspected.graph.topologicalOrder.at(1);
      catalog = {
        {"schema", "ndnsf-di-native-request-catalog-v1"},
        {"model", nativeParseJson(descriptor.canonicalJson())},
        {"source", {{"file", "model.onnx"}, {"data_name", "/fixture/conv/source"},
          {"digest", nativePlanningDigest(source.modelBytes.data(), source.modelBytes.size())},
          {"model_manifest_digest", nativePlanningDigest("conv-bypass-manifest")},
          {"canonical_graph_digest", identity.graphDigest}}},
        {"recipe", {{"artifact_profile_digest", nativePlanningDigest("fixture-profile")},
          {"assembler_descriptor_digest", nativePlanningDigest("fixture-assembler-v1")},
          {"backend_abi", "fixture-abi"}, {"precision", "float32"},
          {"quantization", "none"}, {"layout", "NCHW"}, {"padding", "none"},
          {"protection_epoch", "epoch-1"}, {"max_source_bytes", 1 << 22},
          {"max_assembled_bytes", 1 << 22}, {"max_nodes", 64}}},
        {"publication", {{"artifact_root", "/fixture/conv/artifacts"}}},
        {"input_format", "OPAQUE"}, {"max_payload_bytes", maxPayloadBytes},
        {"splitter", {{"kind", "ONNX_SOURCE"}, {"selection_mode", "hybrid"},
          {"roles", {"Prefix", "Rank0", "Rank1", "Suffix"}},
          {"boundary_node", boundary}, {"input_ingress_role", "Prefix"},
          {"result_egress_role", "Suffix"}, {"postprocessing", NativeJson::object()},
          {"input_channels", 16}, {"conv_input_axis", "input-channel"},
          {"activation_shape", {1, 16, 8, 8}}, {"partial_shape", {1, 32, 8, 8}},
          {"activation_dtype", "float32"},
          {"conv_input_tensor", "scaled"}, {"conv_weight_initializer", "w_conv"},
          {"conv_bias_initializer", "b_conv"}, {"conv_output_tensor", "conv_out"},
          {"conv_weight_bytes", 18432}, {"conv_bias_bytes", 128},
          {"conv_pads", {1, 1, 1, 1}}, {"conv_strides", {1, 1}},
          {"conv_dilations", {1, 1}}}},
        {"node_mapping", NativeJson::object()},
        {"state_inputs", NativeJson::object()}, {"state_outputs", NativeJson::object()}
      };
    }
    else {
      std::ifstream oracleFile(ndnsf::test::testFixturePath("spec182/yolo-semantic-oracle.json").string());
      if (!oracleFile.good()) throw std::runtime_error("missing YOLO semantic oracle");
      NativeJson oracle;
      oracleFile >> oracle;
      const auto hex = oracle.at("model_hex").get<std::string>();
      for (std::size_t i = 0; i < hex.size(); i += 2)
        source.modelBytes.push_back(static_cast<std::uint8_t>(
          std::stoul(hex.substr(i, 2), nullptr, 16)));
      std::ifstream graphFile(ndnsf::test::testFixturePath("spec182/onnx-planning-graph-oracle.json").string());
      if (!graphFile.good()) throw std::runtime_error("missing ONNX graph oracle");
      NativeJson graphOracles;
      graphFile >> graphOracles;
      NativeJson graphOracle;
      for (const auto& item : graphOracles) {
        if (item.at("model_hex") == hex) {
          graphOracle = item;
          break;
        }
      }
      if (graphOracle.is_null()) throw std::runtime_error("missing matching graph oracle");
      descriptor = fixture::completeModel({
        "yolo26n", nativePlanningDigest("YOLOFixture-content"),
        nativePlanningDigest("YOLOFixture-semantics"), oracle.at("graph_digest"),
        "onnx", "float32", "YOLOFixture", "1"});
      const auto sourceIdentity = canonicalOnnxSourceIdentity(source, control);
      const auto planning = inspectNativeOnnxSourceGraph(source, descriptor, control);
      descriptor.graphDigest = planning.graph.graphDigest;
      if (sourceIdentity.graphDigest != graphOracle.at("canonical_graph_digest"))
        throw std::runtime_error("fixture graph identity differs from oracle");
      catalog["schema"] = "ndnsf-di-native-request-catalog-v1";
      catalog["model"] = nativeParseJson(descriptor.canonicalJson());
      catalog["source"] = {
        {"file", "model.onnx"}, {"data_name", "/fixture/source"},
        {"digest", nativePlanningDigest(source.modelBytes.data(), source.modelBytes.size())},
        {"model_manifest_digest", nativePlanningDigest("fixture-manifest")},
        {"canonical_graph_digest", sourceIdentity.graphDigest} };
      catalog["recipe"] = NativeJson::object();
      catalog["recipe"]["artifact_profile_digest"] = nativePlanningDigest("fixture-profile");
      catalog["recipe"]["assembler_descriptor_digest"] = nativePlanningDigest("fixture-assembler-v1");
      catalog["recipe"]["backend_abi"] = "fixture-abi";
      catalog["recipe"]["precision"] = descriptor.precision;
      catalog["recipe"]["quantization"] = "none";
      catalog["recipe"]["layout"] = "NCHW";
      catalog["recipe"]["padding"] = "none";
      catalog["recipe"]["protection_epoch"] = "epoch-1";
      catalog["recipe"]["max_source_bytes"] = 1 << 20;
      catalog["recipe"]["max_assembled_bytes"] = 1 << 20;
      catalog["recipe"]["max_nodes"] = 100;
      catalog["publication"] = {{"artifact_root", "/fixture/artifacts"}};
      catalog["input_format"] = "OPAQUE";
      catalog["max_payload_bytes"] = maxPayloadBytes;
      catalog["splitter"] = full ? NativeJson{
        {"kind", "ONNX_SOURCE"}, {"selection_mode", "full"}, {"roles", {"FullModel"}},
        {"input_ingress_role", "FullModel"}, {"result_egress_role", "FullModel"}} : NativeJson{
        {"kind", "ONNX_SOURCE"}, {"selection_mode", "component"},
        {"roles", {"Front", "Merge"}}, {"boundary_node", "onnx-node-1"},
        {"input_ingress_role", "Front"}, {"result_egress_role", "Merge"}};
    }

    std::ofstream model(root / "model.onnx", std::ios::binary);
    model.write(reinterpret_cast<const char*>(source.modelBytes.data()),
                static_cast<std::streamsize>(source.modelBytes.size()));
    const auto digest = std::string("sha256:") + std::string(64, 'a');
    const auto offerKeyId = publicKeyDigest(root / "offer-public.pem");
    NativeJson offerAdmission = NativeJson::object();
    offerAdmission["policy"] = NativeJson::object();
    offerAdmission["policy"]["schema"] = "spec180-provider-offer-trust-v1";
    offerAdmission["policy"]["candidateId"] = "candidate";
    offerAdmission["policy"]["candidateDigest"] = digest;
    offerAdmission["policy"]["trustSchema"] = "/group/trust";
    offerAdmission["policy"]["entries"] = NativeJson::array({NativeJson{
      {"provider", "/provider"}, {"service", "/Inference"},
      {"keyLocatorPrefix", "/provider/KEY/offer"}, {"signerKeyId", offerKeyId},
      {"certificateName", "/provider/KEY/offer/ID-CERT"}}});
    offerAdmission["public_key_files"] = NativeJson::object();
    offerAdmission["public_key_files"][offerKeyId] = "offer-public.pem";
    offerAdmission["candidate_digest"] = digest;

    // Sanitizer instrumentation makes the cooperative extension boundary
    // substantially slower on this host.  Keep the normal fixture's strict
    // 100 ms policy budget, but give the instrumented C++ selector enough
    // wall-clock budget to exercise the same authenticated path without
    // turning tool overhead into a deadline failure.
#if defined(__SANITIZE_ADDRESS__)
    constexpr std::uint64_t policyBudgetMs = 5000;
#elif defined(__clang__)
#  if __has_feature(address_sanitizer)
    constexpr std::uint64_t policyBudgetMs = 5000;
#  else
    constexpr std::uint64_t policyBudgetMs = 100;
#  endif
#else
    constexpr std::uint64_t policyBudgetMs = 100;
#endif
    NativeJson request = {
      {"service", "/Inference"}, {"task", "task"},
      {"adapter_composition_digest", digest}, {"task_descriptor_digest", digest},
      {"input_layout_digest", digest}, {"security_policy_digest", digest},
      {"max_candidates", 1}, {"max_policy_ms", policyBudgetMs},
      {"generation_mode", streaming ? "TOKEN_STREAMING" : "TOKEN_DIAGNOSTIC"},
      {"timeout_ms", 30000}, {"ack_timeout_ms", 5000}};
    if (streaming) {
      const auto tokenizerDigest = nativePlanningDigest("di-fixture-tokenizer");
      request["tokenizer_digest"] = tokenizerDigest;
      request["generation_defaults"] = {
        {"useCache", true}, {"outputMode", "TOKEN_STREAMING"},
        {"maxNewTokens", 32}, {"tokenizerDigest", tokenizerDigest},
        {"eosTokenIds", {2}}, {"samplingMode", "Greedy"},
        {"stateInputNames", {"attention_kv_in", "recurrent_state_in", "convolution_state_in"}},
        {"stateOutputNames", {"attention_kv_out", "recurrent_state_out", "convolution_state_out"}}};
    }
    auto config = NativeJson{
      {"schema", "ndnsf-di-native-requester-v1"},
      {"core", {{"requester_identity", "/user"}, {"authority_identity", "/aa"},
        {"group", "/group"}, {"trust_schema_file", testTrust->schemaPath()}}},
      {"catalog", catalog}, {"offer_admission", offerAdmission},
      {"grant", {{"authority_identity", "/aa"}, {"authority_service", "/grant"},
        {"authority_public_key_file", "authority-public.pem"},
        {"requester_private_key_file", "requester.pem"},
        {"protection_epoch", "epoch-1"}}},
      {"limits", {{"bootstrap_ms", 1000}, {"max_source_bytes", 1 << 20},
        {"max_assembled_bytes", 1 << 20}}},
      {"request", request}};
    if (streaming) {
      config["conversation"] = {
        {"schema", "ndnsf-di-native-conversation-v1"},
        {"journal", {{"state_root", "conversation-state"}, {"identity", "runtime"},
          {"keys", NativeJson::array({NativeJson{{"id", "k1"}, {"file", "conversation.key"}}})},
          {"quota_bytes", 1 << 20}, {"test_only_allow_ephemeral_state_root", true}}},
        {"owner", {{"requester_identity", "/user"}, {"service_name", "/Inference"},
          {"security_domain_digest", digest}}}};
    }
    configPath = root / "requester.json";
    std::ofstream output(configPath);
    output << nativeCanonicalJson(config);
  }

  ~RuntimeFixture()
  {
    controllerEnvironment.reset();
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }

  std::filesystem::path write(const std::string& name, const std::string& content)
  {
    const auto path = root / name;
    std::ofstream output(path);
    output << content;
    return path;
  }

  std::filesystem::path root;
  std::filesystem::path configPath;
  std::unique_ptr<ndn_service_framework::test::IsolatedTestTrust> testTrust;
  std::unique_ptr<ScopedEnvironmentValue> controllerEnvironment;
  inline static std::atomic<unsigned> sequence{0};
};

RuntimeConfig runtimeConfig(const RuntimeFixture& fixture)
{
  RuntimeConfig config;
  config.nativeConfigPath = fixture.configPath.string();
  config.maxPreparedBytes = 4 * 1024 * 1024;
  config.maxPreparedEntries = 2;
  config.preparationJobTimeout = std::chrono::seconds(5);
  return config;
}

PreparedModel prepareWithInProcessPump(
  const std::shared_ptr<Runtime>& runtime,
  ndn_service_framework::test::NdnsfIntegrationEnvironment& environment,
  const std::string& modelKey = "default")
{
  if (!runtime)
    throw std::invalid_argument("Di prepared model requires Runtime");
  std::atomic<bool> pumping{true};
  std::thread pump([&] {
    while (pumping.load(std::memory_order_acquire)) {
      environment.pumpUntilWithAttributeAuthority([] { return false; });
    }
  });
  try {
    auto prepared = runtime->user().prepare(modelKey);
    pumping.store(false, std::memory_order_release);
    pump.join();
    return prepared;
  }
  catch (...) {
    pumping.store(false, std::memory_order_release);
    pump.join();
    throw;
  }
}

struct InProcessRuntimeBinding
{
  // Declared before Runtime in each test so the borrowed ServiceUser and Face
  // remain alive through Runtime destruction.
  std::shared_ptr<ndn_service_framework::test::NdnsfIntegrationEnvironment>
    environment;
  std::shared_ptr<ndn_service_framework::ServiceUser> user;
  std::shared_ptr<NativeAuthenticatedGrantClient> grants;
  std::shared_ptr<const NativeOfferAdmission> admission;
};

std::string readTextFile(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input.good())
    throw std::runtime_error("cannot read Di fixture file: " + path.string());
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::shared_ptr<ndn_service_framework::test::NdnsfIntegrationEnvironment>
makeInProcessRuntimeEnvironment(bool productionIngress = true)
{
  ndn_service_framework::test::BootstrapProfile profile;
  profile.groupPrefix = ndn::Name("/group");
  profile.syncPrefix = ndn::Name("/ndnsf/spec185/t013/sync");
  profile.userIdentity = ndn::Name("/user");
  profile.providerIdentity = ndn::Name("/provider");
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = ndn::Name("/aa");
  profile.serviceName = ndn::Name("/Inference");
  profile.providerRoles = {"/Backbone"};
  auto environment = std::make_shared<
    ndn_service_framework::test::NdnsfIntegrationEnvironment>(profile);
  environment->bootstrap();
  if (productionIngress) environment->enableProductionIngressForTest();
  return environment;
}

InProcessRuntimeBinding
bindInProcessRuntime(
  RuntimeFixture& fixture, const std::shared_ptr<Runtime>& runtime,
  std::shared_ptr<ndn_service_framework::test::NdnsfIntegrationEnvironment> environment = nullptr)
{
  if (!runtime)
    throw std::invalid_argument("Di in-process binding requires Runtime");

  if (!environment)
    environment = makeInProcessRuntimeEnvironment();

  // Reuse the exact offer policy and candidate identity frozen in the native
  // requester fixture.  The lifecycle selectors do not need a Provider
  // response, but they must still carry a real immutable admission owner so
  // request construction cannot silently bypass Runtime's validation path.
  const auto config = nativeParseJson(readTextFile(fixture.configPath));
  const auto& offer = config.at("offer_admission");
  std::map<std::string, std::string> publicKeys;
  for (const auto& [keyId, relativePath] : offer.at("public_key_files").items()) {
    publicKeys.emplace(keyId, readTextFile(fixture.root / relativePath.get<std::string>()));
  }
  auto admission = std::make_shared<NativeOfferAdmission>(
    nativeCanonicalJson(offer.at("policy")), std::move(publicKeys),
    offer.at("candidate_digest").get<std::string>());

  // Cancellation and drain cases deliberately stop before ACK/grant
  // acquisition.  Use a real requester-bound grant client with a cancellable
  // transport callback; any accidental late acquisition still observes the
  // production control deadline instead of fabricating a successful grant.
  const auto requesterKey = readTextFile(fixture.root / "requester.pem");
  std::unique_ptr<BIO, decltype(&BIO_free)> requesterBio(
    BIO_new_mem_buf(requesterKey.data(), static_cast<int>(requesterKey.size())), BIO_free);
  std::shared_ptr<EVP_PKEY> requesterPrivate(
    PEM_read_bio_PrivateKey(requesterBio.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
  if (!requesterPrivate)
    throw std::runtime_error("cannot load Di requester fixture key");
  const auto authorityPublicPem = readTextFile(fixture.root / "authority-public.pem");
  std::unique_ptr<BIO, decltype(&BIO_free)> authorityBio(
    BIO_new_mem_buf(authorityPublicPem.data(), static_cast<int>(authorityPublicPem.size())), BIO_free);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> authorityPublic(
    PEM_read_bio_PUBKEY(authorityBio.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
  if (!authorityPublic)
    throw std::runtime_error("cannot load Di authority fixture key");
  std::string authorityPublicRaw(32, '\0');
  std::size_t authorityPublicSize = authorityPublicRaw.size();
  if (EVP_PKEY_get_raw_public_key(
        authorityPublic.get(), reinterpret_cast<unsigned char*>(authorityPublicRaw.data()),
        &authorityPublicSize) != 1 || authorityPublicSize != authorityPublicRaw.size())
    throw std::runtime_error("Di authority fixture key is not Ed25519");
  const auto protectionEpoch = config.at("grant").at("protection_epoch").get<std::string>();
  NativeAuthenticatedGrantClient::Issue issue = [] (
    const NativeSignedGrantRequest&, const std::string&, std::uint64_t,
    const NativeGrantControl& control) {
    control.check();
    return NativeKeyGrant{};
  };
  NativeAuthenticatedGrantClient::Publish publish = [] (
    const std::string& name, const std::string&, const NativeGrantControl& control) {
    control.check();
    return name;
  };
  auto grants = std::make_shared<NativeAuthenticatedGrantClient>(
    environment->user().getName().toUri(), std::move(requesterPrivate),
    environment->profile().attributeAuthority.toUri(), std::move(authorityPublicRaw),
    protectionEpoch, std::move(issue), std::move(publish));

  auto user = std::shared_ptr<ndn_service_framework::ServiceUser>(
    &environment->user(), [] (ndn_service_framework::ServiceUser*) {});
  ndnsf::di::detail::RuntimeTestAccess::bindProviderFixture(
    runtime, user, grants, admission);
  return {std::move(environment), std::move(user), std::move(grants), std::move(admission)};
}

bool drainWithInProcessPump(const InProcessRuntimeBinding& binding,
                            const std::shared_ptr<Runtime>& runtime,
                            std::chrono::seconds timeout)
{
  auto observation = startBooleanResultObservation([runtime, timeout] {
    return runtime->drain(timeout);
  });
  pumpUntilBooleanResultReady(*binding.environment, observation, timeout);
  return observation->get();
}

struct DrainNotificationState
{
  std::mutex mutex;
  std::optional<bool> value;
  std::atomic<bool> ready{false};
};

bool waitForInProcessDrainNotification(
  const InProcessRuntimeBinding& binding, const std::shared_ptr<Runtime>& runtime,
  std::chrono::seconds timeout, Subscription& subscription)
{
  auto state = std::make_shared<DrainNotificationState>();
  subscription = runtime->drainAsync(
    timeout, [state] (std::exception_ptr error, bool drained) {
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->value = !error && drained;
      }
      state->ready.store(true, std::memory_order_release);
    });
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!state->ready.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    binding.environment->pumpUntil([] { return false; });
  }
  if (!state->ready.load(std::memory_order_acquire))
    throw std::runtime_error("Di drainAsync notification pump deadline expired");
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->value.value_or(false);
}

ProviderConfig
preparedProviderConfig(const std::string& providerName, const std::string& serviceName,
                       const std::vector<std::string>& roles,
                       const std::filesystem::path& artifactCacheDir = {},
                       std::size_t workerCount = 1)
{
  std::vector<std::string> values{
    "provider", "--provider", providerName, "--group", "/group",
    "--controller", "/controller", "--trust-schema",
    ndnsf::test::testFixturePath("config-trust.conf").string(),
    "--service", serviceName, "--workers", std::to_string(workerCount)};
  for (const auto& role : roles) {
    values.push_back("--role");
    values.push_back(role);
  }
  if (!artifactCacheDir.empty()) {
    values.push_back("--artifact-cache-dir");
    values.push_back(artifactCacheDir.string());
  }
  std::vector<const char*> argv;
  argv.reserve(values.size());
  for (const auto& value : values)
    argv.push_back(value.c_str());
  return ProviderConfig::fromCommandLine(static_cast<int>(argv.size()), argv.data());
}

#if !defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
ExecutionEvidence
makeResidentServedProviderEvidence(const NativeModelRunnerSpec& spec)
{
  ExecutionEvidence evidence;
  evidence.providerName = spec.metadata.at("provider");
  evidence.providerBootId = spec.metadata.at("boot");
  evidence.evidenceEpoch = 1;
  evidence.runnerKind = RunnerKind::OnnxRuntimeCpu;
  evidence.realCompute = true;
  evidence.deviceKind = "cpu";
  evidence.deviceId = "0";
  evidence.deviceIds = {"0"};
  evidence.runtimeVersion = "spec190-served-provider-resident-gate";
  evidence.modelDigest = spec.metadata.at("artifact");
  evidence.planDigest = spec.metadata.at("plan");
  evidence.artifactDigests[spec.role] = spec.metadata.at("artifact");
  evidence.roles = {spec.role};
  evidence.loadCompleted = true;
  evidence.warmupCompleted = true;
  evidence.createdAtMs = 1;
  evidence.validate();
  return evidence;
}

class ResidentServedProviderRunner final : public NativeModelRunner
{
public:
  ResidentServedProviderRunner(
    OnnxRuntimeSessionCache::Lease lease,
    ExecutionEvidence evidence,
    std::shared_ptr<std::atomic<unsigned>> runs)
    : m_lease(std::move(lease))
    , m_evidence(std::move(evidence))
    , m_runs(std::move(runs))
  {
    if (!m_lease)
      throw std::invalid_argument("resident served-provider test lease is empty");
  }

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& context) final
  {
    m_runs->fetch_add(1, std::memory_order_relaxed);
    if (!context.activeStep)
      throw std::runtime_error("resident fixture requires a prepared component step");
    std::map<std::string, TensorBundle> outputs;
    for (const auto& slot : context.activeStep->outputSlots)
      outputs.emplace(slot.slotId, fixtureTensor(slot.slotId, 1, 2, 3));
    return outputs;
  }

  const std::optional<ExecutionEvidence>&
  executionEvidence() const final
  {
    return m_evidence;
  }

  std::optional<ExecutionEvidence>
  executionEvidenceSnapshot() const final
  {
    return m_evidence;
  }

private:
  OnnxRuntimeSessionCache::Lease m_lease;
  std::optional<ExecutionEvidence> m_evidence;
  std::shared_ptr<std::atomic<unsigned>> m_runs;
};
#endif

#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
void
writeSpec194OrtTrace(const std::string& record)
{
  static std::mutex mutex;
  std::lock_guard<std::mutex> lock(mutex);
  std::cerr << record << '\n';
}

class CountingServedProviderOnnxRunner final : public NativeModelRunner
{
public:
  CountingServedProviderOnnxRunner(
    std::shared_ptr<NativeModelRunner> runner,
    std::shared_ptr<std::atomic<unsigned>> runs,
    std::string role)
    : m_runner(std::move(runner))
    , m_runs(std::move(runs))
    , m_role(std::move(role))
  {}

  std::map<std::string, TensorBundle>
  run(const RoleExecutionContext& ctx) final
  {
    m_runs->fetch_add(1, std::memory_order_relaxed);
    const bool trace = std::getenv("SPEC194_ORT_TRACE") != nullptr;
    if (trace)
      writeSpec194OrtTrace("[SPEC194-ORT] begin role=" + m_role);
    auto outputs = m_runner->run(ctx);
    if (trace) {
      std::ostringstream record;
      record << "[SPEC194-ORT] end role=" << m_role << " outputs=";
      bool first = true;
      for (const auto& output : outputs) {
        record << (first ? "" : ",") << output.first;
        first = false;
      }
      writeSpec194OrtTrace(record.str());
    }
    return outputs;
  }

  const std::optional<ExecutionEvidence>&
  executionEvidence() const final
  {
    return m_runner->executionEvidence();
  }

  std::optional<ExecutionEvidence>
  executionEvidenceSnapshot() const final
  {
    return m_runner->executionEvidenceSnapshot();
  }

  std::optional<NativeRuntimeMetrics>
  runtimeMetricsSnapshot() const final
  {
    return m_runner->runtimeMetricsSnapshot();
  }

private:
  std::shared_ptr<NativeModelRunner> m_runner;
  std::shared_ptr<std::atomic<unsigned>> m_runs;
  std::string m_role;
};
#endif

std::shared_ptr<NativeModelRunnerFactory>
makeResidentServedProviderRunnerFactory(
  std::shared_ptr<OnnxRuntimeSessionCache> cache,
  std::shared_ptr<std::atomic<unsigned>> runs)
{
  class Factory final : public NativeModelRunnerFactory
  {
  public:
    Factory(std::shared_ptr<OnnxRuntimeSessionCache> cache,
            std::shared_ptr<std::atomic<unsigned>> runs)
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
      : m_runs(std::move(runs))
    {
      registerOnnxRuntimeBackend(m_factory, std::move(cache));
    }
#else
      : m_cache(std::move(cache))
      , m_runs(std::move(runs))
    {
    }
#endif

    std::shared_ptr<NativeModelRunner>
    create(const NativeModelRunnerSpec& spec) const final
    {
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
      return std::make_shared<CountingServedProviderOnnxRunner>(
        m_factory.create(spec), m_runs, spec.role);
#else
      // Compatibility cases inject a compact preparation spec with short
      // aliases instead of Provider's production evidence bindings.
      auto servedSpec = spec;
      const auto addAlias = [&servedSpec] (const char* alias, const char* source) {
        if (servedSpec.metadata.count(alias) != 0)
          return;
        const auto found = servedSpec.metadata.find(source);
        if (found != servedSpec.metadata.end())
          servedSpec.metadata.emplace(alias, found->second);
      };
      addAlias("provider", "evidence.providerName");
      addAlias("boot", "evidence.providerBootId");
      addAlias("plan", "evidence.planDigest");
      addAlias("artifact", "artifactDigest");
      const auto identity = std::string("spec190-resident:") + spec.role + ":" +
        servedSpec.backend + ":" + servedSpec.metadata.at("artifact") + ":" +
        servedSpec.metadata.at("recipeDigest");
      auto lease = m_cache->acquire(identity, [] {
        return std::make_shared<std::uint8_t>(0);
      });
      return std::make_shared<ResidentServedProviderRunner>(
        std::move(lease), makeResidentServedProviderEvidence(servedSpec), m_runs);
#endif
    }

  private:
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
    RegistryNativeModelRunnerFactory m_factory;
#else
    std::shared_ptr<OnnxRuntimeSessionCache> m_cache;
#endif
    std::shared_ptr<std::atomic<unsigned>> m_runs;
  };

  return std::make_shared<Factory>(std::move(cache), std::move(runs));
}

NativeProviderHandlerConfig::RunnerPreparationFactory
makePreparedServedProviderPreparation()
{
  return [] (ndn_service_framework::ServiceProvider::CollaborationContext&,
             const NativeSelectionProjectionV3& projection,
             const std::shared_ptr<ProtectedRuntime>& protectedRuntime) {
    if (!protectedRuntime ||
        protectedRuntime->state() != ProtectedRuntimeState::GrantVerified)
      throw std::runtime_error("Di served Provider did not verify grant");
    const auto& assembly = projection.assemblyContract();
    NativeModelRunnerSpec spec;
    spec.role = assembly.selectedRole;
    spec.metadata["provider"] = projection.provider;
    spec.metadata["boot"] = protectedRuntime->binding().providerBootId;
    spec.metadata["plan"] = projection.planDigest;
    spec.metadata["artifact"] = assembly.artifactDigest;
    spec.metadata["fragmentDigest"] = assembly.artifactDigest;
    spec.metadata["recipeDigest"] = assembly.recipeDigest;
    spec.kind = "onnx-model";
    spec.backend = assembly.backend;
    spec.path = (std::filesystem::temp_directory_path() / "model.onnx").string();
    spec.metadata["modelManifestDigest"] = assembly.modelManifestDigest;
    spec.metadata["artifactProfileDigest"] = assembly.artifactProfileDigest;
    spec.metadata["graphDigest"] = assembly.graphDigest;
    spec.metadata["canonicalInitializerDigest"] = assembly.canonicalInitializerDigest;
    spec.metadata["adapterDescriptorDigest"] = assembly.adapterDescriptorDigest;
    spec.metadata["assemblerDescriptorDigest"] = assembly.assemblerDescriptorDigest;
    spec.metadata["backendAbi"] = assembly.backendAbi;
    spec.metadata["precision"] = assembly.precision;
    spec.metadata["quantization"] = assembly.quantization;
    spec.metadata["layout"] = assembly.layout;
    spec.metadata["padding"] = assembly.padding;
    spec.metadata["maxSourceBytes"] = std::to_string(assembly.maxSourceBytes);
    spec.metadata["maxAssembledBytes"] = std::to_string(assembly.maxAssembledBytes);
    spec.metadata["maxNodes"] = std::to_string(assembly.maxNodes);
    spec.metadata["assembledModelDigest"] = assembly.artifactDigest;
    if (!detail::bindNativeWholeRegionEntry(projection, spec)) {
      throw std::runtime_error("resident served-provider fixture requires a component entry");
    }
    return spec;
  };
}

} // namespace

namespace ndnsf::di {

struct DiPreparedModelTestAccess
{
  static NativeApplicationInput
  encodeInput(const PreparedModel& model, const Input& input)
  {
    return model.encodeInput(input);
  }

  static std::shared_ptr<const PreparedModelPackage>
  package(const PreparedModel& model)
  {
    return model.m_package;
  }

  static std::weak_ptr<const NativeCanonicalSource>
  source(const PreparedModel& model)
  {
    return model.m_package->catalog.preparation->sourceLifetimeForTest(
      model.m_package->catalog.model.descriptor);
  }

  static RequestHandle
  request(const PreparedModel& model, Input input, const RequestOptions& options = {})
  {
    return model.requestInternal(std::move(input), options);
  }

  static PreparedModel
  requestBoundary(std::function<std::shared_ptr<NativeInferenceClient>(
                    const std::shared_ptr<const PreparedModelPackage>&)> factory)
  {
    auto package = std::make_shared<PreparedModelPackage>();
    package->capabilities.inputKinds = {"INLINE_BYTES"};
    return PreparedModel(std::move(package), {}, {}, std::move(factory));
  }

  static PreparedModel
  bind(const PreparedModel& model,
       std::function<std::shared_ptr<NativeInferenceClient>(
         const std::shared_ptr<const PreparedModelPackage>&)> factory)
  {
    return PreparedModel(model.m_package, model.m_receipt, model.m_lease,
                         std::move(factory));
  }

  static PreparedModel
  withConversationTurn(const PreparedModel& model, const NativeJson& turn)
  {
    // Corrupted configuration probes only; these clones never execute inference.
    auto registration = std::make_shared<FrozenPreparationRegistration>(*model.m_package->registration);
    auto config = nativeParseJson(registration->configurationJson);
    config["conversation"]["turn"] = turn;
    registration->configurationJson = nativeCanonicalJson(config);
    registration->configurationDigest = nativePlanningDigest(registration->configurationJson);
    auto package = std::make_shared<PreparedModelPackage>(*model.m_package);
    package->registration = std::move(registration);
    return PreparedModel(package, model.m_receipt, model.m_lease, model.m_clientFactory);
  }
};

} // namespace ndnsf::di

#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
BOOST_AUTO_TEST_SUITE(Spec194PlacementComposition)
#elif defined(SPEC188_YOLO_SELECTOR)
BOOST_AUTO_TEST_SUITE(Spec188YoloRepeat)
#elif defined(SPEC187_YOLO_SELECTOR)
BOOST_AUTO_TEST_SUITE(Spec187YoloMiniNdn)
#else
BOOST_AUTO_TEST_SUITE(DiPreparedRequest)
#endif

#if defined(SPEC187_YOLO_SELECTOR) || defined(SPEC188_YOLO_SELECTOR)
namespace {

std::filesystem::path
spec187RequiredPath(const char* name)
{
  const auto* value = std::getenv(name);
  BOOST_REQUIRE_MESSAGE(value != nullptr && *value != '\0',
                        std::string("missing Spec187 environment: ") + name);
  const auto path = std::filesystem::absolute(value).lexically_normal();
  BOOST_REQUIRE_MESSAGE(std::filesystem::is_regular_file(path),
                        std::string("Spec187 file is unavailable: ") + path.string());
  return path;
}

std::vector<std::uint8_t>
spec187ReadInput(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  BOOST_REQUIRE_MESSAGE(input.good(), "Spec187 input cannot be opened");
  const auto size = input.tellg();
  // The maintained YOLO contract is [1,3,640,640] float32 NCHW: 4,915,200
  // payload bytes before the tensor-bundle envelope.  Keep a bounded margin
  // for that real input while still rejecting unbounded request files.
  BOOST_REQUIRE_MESSAGE(size >= 0 && size <= static_cast<std::streamoff>(16 * 1024 * 1024),
                        "Spec187 input exceeds the bounded request size");
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  input.seekg(0);
  BOOST_REQUIRE_MESSAGE(bytes.empty() || input.read(
    reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())),
    "Spec187 input read failed");
  return bytes;
}

std::optional<std::uint64_t>
spec187FieldPosition(const std::string& line, const std::string& field)
{
  std::size_t position = line.find(field);
  while (position != std::string::npos) {
    const bool before = position == 0 || std::isspace(
      static_cast<unsigned char>(line[position - 1])) ||
      line[position - 1] == '{' || line[position - 1] == ',';
    const auto afterPosition = position + field.size();
    // Most evidence fields are exact tokens.  The Spec187 stage checks use
    // `provider=/` as a bounded prefix because the selected provider name is
    // part of the request-bound value; require at least one non-delimiter
    // identity component after that prefix without weakening exact fields.
    const bool prefix = !field.empty() && field.back() == '/';
    const bool after = prefix ?
      (afterPosition < line.size() &&
       !std::isspace(static_cast<unsigned char>(line[afterPosition])) &&
       line[afterPosition] != ',' && line[afterPosition] != '}') :
      (afterPosition == line.size() ||
       std::isspace(static_cast<unsigned char>(line[afterPosition])) ||
       line[afterPosition] == ',' || line[afterPosition] == '}');
    if (before && after)
      return position;
    position = line.find(field, position + 1);
  }
  return std::nullopt;
}

std::optional<std::uint64_t>
spec187FindStage(const std::filesystem::path& directory,
                const std::string& filePrefix,
                const std::string& marker,
                const std::vector<std::string>& fields)
{
  std::error_code error;
  for (std::filesystem::directory_iterator it(directory, error), end;
       !error && it != end; it.increment(error)) {
    if (!it->is_regular_file(error))
      continue;
    const auto name = it->path().filename().string();
    if (name.rfind(filePrefix, 0) != 0 || it->path().extension() != ".log")
      continue;
    std::ifstream input(it->path(), std::ios::binary);
    if (!input.good())
      continue;
    const std::string text{std::istreambuf_iterator<char>(input),
                           std::istreambuf_iterator<char>()};
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
      if (line.find(marker) == std::string::npos)
        continue;
      if (!std::all_of(fields.begin(), fields.end(), [&line] (const auto& field) {
            return spec187FieldPosition(line, field).has_value();
          }))
        continue;
      const auto epochPosition = line.find("epochMs=");
      if (epochPosition == std::string::npos)
        continue;
      const auto first = epochPosition + std::string("epochMs=").size();
      const auto last = line.find_first_of(" \t\r\n", first);
      try {
        return std::stoull(line.substr(first, last - first));
      }
      catch (...) {
        continue;
      }
    }
  }
  return std::nullopt;
}

std::uint64_t
spec187RequireStage(const std::filesystem::path& directory,
                    const std::string& filePrefix,
                    const std::string& marker,
                    std::vector<std::string> fields)
{
  // The native result can reach the User immediately after the Provider
  // emits its terminal marker.  The launcher keeps each child's log file
  // open until teardown, so the marker may become visible a few scheduling
  // ticks after result() returns.  Poll this evidence boundary briefly rather
  // than treating normal pipe/file flush latency as a missing protocol stage.
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(5);
  std::optional<std::uint64_t> observed;
  do {
    observed = spec187FindStage(directory, filePrefix, marker, fields);
    if (observed.has_value())
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  while (std::chrono::steady_clock::now() < deadline);
  BOOST_REQUIRE_MESSAGE(observed.has_value(),
                        "missing correlated Spec187 stage evidence '" + marker +
                        "' under " + directory.string());
  return *observed;
}

#if defined(SPEC188_YOLO_SELECTOR)
struct Spec188RepoOwnerFixture
{
  std::filesystem::path root;
  std::string objectName;
  std::shared_ptr<ndnsf_distributed_repo::RepoCore> repo;
  std::shared_ptr<const ndnsf::di::RepositorySourceProvider> provider;
  bool ownsRoot = false;

  Spec188RepoOwnerFixture() = default;
  Spec188RepoOwnerFixture(const Spec188RepoOwnerFixture&) = delete;
  Spec188RepoOwnerFixture& operator=(const Spec188RepoOwnerFixture&) = delete;

  Spec188RepoOwnerFixture(Spec188RepoOwnerFixture&& other) noexcept
    : root(std::move(other.root)), objectName(std::move(other.objectName)),
      repo(std::move(other.repo)), provider(std::move(other.provider)),
      ownsRoot(other.ownsRoot)
  {
    other.ownsRoot = false;
  }

  Spec188RepoOwnerFixture& operator=(Spec188RepoOwnerFixture&&) = delete;

  ~Spec188RepoOwnerFixture()
  {
    if (!ownsRoot)
      return;
    provider.reset();
    repo.reset();
    std::error_code error;
    std::filesystem::remove_all(root, error);
    BOOST_CHECK_MESSAGE(!error,
                        "Spec188 Repo fixture root cleanup failed: " + error.message());
    error.clear();
    std::filesystem::remove(root.string() + ".authority.lock", error);
    BOOST_CHECK_MESSAGE(!error,
                        "Spec188 Repo fixture lock cleanup failed: " + error.message());
  }
};

Spec188RepoOwnerFixture
spec188RepoOwner(const std::filesystem::path& configPath,
                 const std::filesystem::path& outputDirectory)
{
  const auto config = nativeParseJson(readTextFile(configPath));
  const auto& source = config.at("catalog").at("source");
  const auto sourceName = source.at("data_name").get<std::string>();
  BOOST_REQUIRE_MESSAGE(!sourceName.empty(),
                        "Spec188 catalog source data_name is empty");
  const auto sourceFile = source.value("file", std::string{});
  BOOST_REQUIRE_MESSAGE(!sourceFile.empty(),
                        "Spec188 candidate has no local source fallback");
  const auto sourcePath = (configPath.parent_path() / sourceFile).lexically_normal();
  BOOST_REQUIRE_MESSAGE(std::filesystem::is_regular_file(sourcePath),
                        "Spec188 candidate source fallback is unavailable: " +
                        sourcePath.string());

  Spec188RepoOwnerFixture fixture;
  fixture.root = outputDirectory / ("repo-source-" + std::to_string(::getpid()));
  fixture.ownsRoot = true;
  std::filesystem::create_directories(fixture.root);
  fixture.objectName = sourceName;

  ndnsf_distributed_repo::StorageCapability capability;
  capability.repoNode = "/spec188/local-repo";
  capability.freeBytes = 64U * 1024U * 1024U;
  capability.repoMode = "persistent";
  auto store = ndnsf_distributed_repo::makeFilesystemRepoStore(
    fixture.root.string(), 16U * 1024U * 1024U, 1U * 1024U * 1024U,
    "spec188-yolo");
  fixture.repo = std::make_shared<ndnsf_distributed_repo::RepoCore>(
    std::move(capability), std::move(store));
  fixture.provider = std::make_shared<ndnsf_distributed_repo::RepoSourceProvider>(
    fixture.repo);
  return fixture;
}
#endif

bool
spec187HasExecutionEvidence(const std::filesystem::path& directory,
                            const std::string& requestId,
                            const std::string& planDigest)
{
  std::error_code error;
  for (std::filesystem::directory_iterator it(directory, error), end;
       !error && it != end; it.increment(error)) {
    if (!it->is_regular_file(error))
      continue;
    const auto name = it->path().filename().string();
    if (name.rfind("provider-", 0) != 0 || it->path().extension() != ".log")
      continue;
    std::ifstream input(it->path(), std::ios::binary);
    if (!input.good())
      continue;
    std::istringstream lines(std::string{std::istreambuf_iterator<char>(input),
                                         std::istreambuf_iterator<char>()});
    std::string line;
    while (std::getline(lines, line)) {
      const auto markerPosition = line.find("NDNSF_DI_EXECUTION_EVIDENCE_OBSERVED");
      if (markerPosition == std::string::npos)
        continue;
      const auto jsonPosition = line.find('{', markerPosition);
      if (jsonPosition == std::string::npos)
        continue;
      boost::property_tree::ptree evidence;
      std::istringstream json(line.substr(jsonPosition));
      try {
        boost::property_tree::read_json(json, evidence);
      }
      catch (const boost::property_tree::json_parser_error&) {
        continue;
      }
      // ExecutionEvidence is currently emitted through property_tree, so
      // scalar values may be encoded either as JSON strings or native JSON
      // numbers/booleans.  Compare their semantic text values instead of
      // requiring one serialization spelling in this C++ selector.
      if (evidence.get<std::string>("requestId", "") == requestId &&
          evidence.get<std::string>("attemptEpoch", "") == "1" &&
          evidence.get<std::string>("planDigest", "") == planDigest &&
          evidence.get<std::string>("executionCompleted", "") == "true")
        return true;
    }
  }
  return false;
}

} // namespace

BOOST_AUTO_TEST_CASE(NativeRequesterThroughMiniNdn)
{
  const auto configPath = spec187RequiredPath("SPEC187_NATIVE_REQUEST_CONFIG");
  const auto inputPath = spec187RequiredPath("SPEC187_NATIVE_REQUEST_INPUT");
  const auto* outputValue = std::getenv("SPEC187_NATIVE_REQUEST_OUTPUT");
  BOOST_REQUIRE_MESSAGE(outputValue != nullptr && *outputValue != '\0',
                        "missing Spec187 environment: SPEC187_NATIVE_REQUEST_OUTPUT");
  const auto outputPath = std::filesystem::absolute(outputValue).lexically_normal();
  BOOST_REQUIRE_MESSAGE(!std::filesystem::exists(outputPath),
                        "Spec187 output already exists");
  BOOST_REQUIRE_MESSAGE(std::filesystem::is_directory(outputPath.parent_path()),
                        "Spec187 output parent is unavailable");

  RuntimeConfig config;
  config.nativeConfigPath = configPath.string();
#if defined(SPEC188_YOLO_SELECTOR)
  auto repoOwner = spec188RepoOwner(configPath, outputPath.parent_path());
  config.repositorySourceProvider = repoOwner.provider;
#endif
  auto runtime = Runtime::open(std::move(config));
  auto prepared = runtime->user().prepare();
#if defined(SPEC188_YOLO_SELECTOR)
  const auto repoProvider =
    std::dynamic_pointer_cast<const ndnsf_distributed_repo::RepoSourceProvider>(
      repoOwner.provider);
  BOOST_REQUIRE(repoProvider != nullptr);
  const auto prepareStats = repoProvider->stats();
  BOOST_REQUIRE_EQUAL(prepareStats.lookups, 1U);
  BOOST_REQUIRE_EQUAL(prepareStats.missIngests, 1U);
  BOOST_REQUIRE_MESSAGE(repoOwner.repo->has(repoOwner.objectName),
                        "Spec188 prepare did not persist the candidate source");
  const auto prepareManifest = repoOwner.repo->getManifest(repoOwner.objectName);
  BOOST_REQUIRE_EQUAL(prepareManifest.objectName, repoOwner.objectName);
  BOOST_REQUIRE_MESSAGE(prepareManifest.size > 0,
                        "Spec188 prepared source manifest is empty");
  const auto sourceLifetime =
    ndnsf::di::DiPreparedModelTestAccess::source(prepared);
  BOOST_REQUIRE_MESSAGE(sourceLifetime.expired(),
                        "Spec188 receipt-backed prepare retained canonical source bytes");
#endif
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(60000);
  options.ackTimeout = std::chrono::milliseconds(1500);
  options.placement = runtime->placementStrategy("native-observation-aware-v4");
  const auto handle = runtime->user().request(prepared, Input::inlineBytes(spec187ReadInput(inputPath)), options);
  const auto result = handle.result(options.timeout);
#if defined(SPEC188_YOLO_SELECTOR)
  // Reuse the same prepared handle for a second real request.  This is the
  // production reference-only repeat oracle: request identity and attempt
  // state must be new, while the canonical source must not be looked up or
  // published again.
  const auto secondHandle =
    runtime->user().request(prepared, Input::inlineBytes(spec187ReadInput(inputPath)), options);
  const auto secondResult = secondHandle.result(options.timeout);
#endif
#if defined(SPEC188_YOLO_SELECTOR)
  const auto requestStats = repoProvider->stats();
  BOOST_REQUIRE_EQUAL(requestStats.lookups, prepareStats.lookups);
  BOOST_REQUIRE_EQUAL(requestStats.missIngests, prepareStats.missIngests);
#endif
  BOOST_REQUIRE_MESSAGE(!result.payload.empty(), "Spec187 native result payload is empty");
  BOOST_REQUIRE_MESSAGE(!result.planDigest.empty(), "Spec187 result has no plan digest");
  BOOST_REQUIRE_MESSAGE(!result.modelDigest.empty(), "Spec187 result has no model digest");
#if defined(SPEC188_YOLO_SELECTOR)
  BOOST_REQUIRE_MESSAGE(!secondHandle.id().empty(),
                        "Spec188 same-handle repeat has no request id");
  BOOST_REQUIRE_MESSAGE(!secondResult.payload.empty(),
                        "Spec188 same-handle repeat result payload is empty");
  BOOST_REQUIRE_MESSAGE(!secondResult.planDigest.empty(),
                        "Spec188 same-handle repeat has no plan digest");
  BOOST_REQUIRE_MESSAGE(!secondResult.modelDigest.empty(),
                        "Spec188 same-handle repeat has no model digest");
  BOOST_REQUIRE_MESSAGE(secondHandle.id() != handle.id(),
                        "Spec188 same-handle repeat reused request identity");
  BOOST_REQUIRE_MESSAGE(secondResult.modelDigest == result.modelDigest,
                        "Spec188 same-handle repeat changed model identity");
#endif

  const auto evidenceDirectory = outputPath.parent_path();
  const auto requestId = handle.id();
  const auto attempt = std::string("attemptEpoch=1");
  const auto ackEpoch = spec187RequireStage(
    evidenceDirectory, "user", "NDNSF_DI_NATIVE_ACK_CLOSED",
    {"requestId=" + requestId, attempt});
  const auto selectionCommitEpoch = spec187RequireStage(
    evidenceDirectory, "user", "NDNSF_DI_NATIVE_SELECTION_COMMITTED",
    {"requestId=" + requestId, attempt, "planDigest=" + result.planDigest});
  const auto selectionAcceptedEpoch = spec187RequireStage(
    evidenceDirectory, "provider-", "NDNSF_DI_NATIVE_SELECTION_ACCEPTED",
    {"requestId=" + requestId, attempt, "provider=/",
     "planDigest=" + result.planDigest});
  const auto executionCompletedEpoch = spec187RequireStage(
    evidenceDirectory, "provider-", "NDNSF_DI_NATIVE_PROVIDER_EXECUTION_COMPLETED",
    {"requestId=" + requestId, "attemptEpoch=1", "provider=/",
     "planDigest=" + result.planDigest});
  BOOST_REQUIRE_MESSAGE(ackEpoch <= selectionCommitEpoch &&
                        selectionCommitEpoch <= selectionAcceptedEpoch &&
                        selectionAcceptedEpoch <= executionCompletedEpoch,
                        "Spec187 native stage evidence is out of order");
  const auto observed = spec187HasExecutionEvidence(
    evidenceDirectory, requestId, result.planDigest);
  BOOST_REQUIRE_MESSAGE(observed,
                        "missing correlated Spec187 execution evidence under " +
                        evidenceDirectory.string());

#if defined(SPEC188_YOLO_SELECTOR)
  const auto secondRequestId = secondHandle.id();
  const auto secondAckEpoch = spec187RequireStage(
    evidenceDirectory, "user", "NDNSF_DI_NATIVE_ACK_CLOSED",
    {"requestId=" + secondRequestId, attempt});
  const auto secondSelectionCommitEpoch = spec187RequireStage(
    evidenceDirectory, "user", "NDNSF_DI_NATIVE_SELECTION_COMMITTED",
    {"requestId=" + secondRequestId, attempt,
     "planDigest=" + secondResult.planDigest});
  const auto secondSelectionAcceptedEpoch = spec187RequireStage(
    evidenceDirectory, "provider-", "NDNSF_DI_NATIVE_SELECTION_ACCEPTED",
    {"requestId=" + secondRequestId, attempt, "provider=/",
     "planDigest=" + secondResult.planDigest});
  const auto secondExecutionCompletedEpoch = spec187RequireStage(
    evidenceDirectory, "provider-", "NDNSF_DI_NATIVE_PROVIDER_EXECUTION_COMPLETED",
    {"requestId=" + secondRequestId, "attemptEpoch=1", "provider=/",
     "planDigest=" + secondResult.planDigest});
  BOOST_REQUIRE_MESSAGE(
    secondAckEpoch <= secondSelectionCommitEpoch &&
      secondSelectionCommitEpoch <= secondSelectionAcceptedEpoch &&
      secondSelectionAcceptedEpoch <= secondExecutionCompletedEpoch,
    "Spec188 same-handle repeat stages are out of order");
  BOOST_REQUIRE_MESSAGE(
    spec187HasExecutionEvidence(evidenceDirectory, secondRequestId,
                                 secondResult.planDigest),
    "missing correlated same-handle repeat execution evidence under " +
      evidenceDirectory.string());
#endif

  std::ofstream output(outputPath, std::ios::binary | std::ios::trunc);
  BOOST_REQUIRE_MESSAGE(output.good(), "Spec187 output cannot be opened");
  BOOST_REQUIRE_MESSAGE(output.write(reinterpret_cast<const char*>(result.payload.data()),
                                     static_cast<std::streamsize>(result.payload.size())),
                        "Spec187 result output write failed");
  std::cout << "SPEC187_NATIVE_REQUEST_PASS request=" << handle.id()
            << " plan=" << result.planDigest << " model=" << result.modelDigest << '\n';
  runtime->close();
  BOOST_REQUIRE(runtime->drain(std::chrono::seconds(60)));
}
#endif

BOOST_AUTO_TEST_CASE(PlacementAdviceRejectsIncompatibleRuntimeBeforeSubmission)
{
  RuntimeFixture fixture;
  auto config = nativeParseJson(readTextFile(fixture.configPath));
  auto& request = config.at("request");
  request["placement_strategy"] = "native-observation-aware-v4";
  request["placement_score_mode"] = "request-cost";
  request["placement_advisor"] = "online";
  request["independent_requests"] = true;
  const auto launch = [&] {
    std::ofstream(fixture.configPath) << nativeCanonicalJson(config);
    return Runtime::open(runtimeConfig(fixture));
  };
  const auto invalid = [](const std::invalid_argument& error) {
    return std::string(error.what()) == "incompatible placement advice request";
  };
  BOOST_CHECK_EXCEPTION(launch(), std::invalid_argument, invalid);
  request["max_candidates"] = 2U;
  request["independent_requests"] = false;
  BOOST_CHECK_EXCEPTION(launch(), std::invalid_argument, invalid);
  request["independent_requests"] = true;
  request["placement_score_mode"] = "network-only";
  BOOST_CHECK_EXCEPTION(launch(), std::invalid_argument, invalid);
}

BOOST_AUTO_TEST_CASE(PreparedRequestsSharePackageButAllocateIndependentIds)
{
  RuntimeFixture fixture;
  InProcessRuntimeBinding binding;
  auto runtime = Runtime::open(runtimeConfig(fixture));
  binding = bindInProcessRuntime(fixture, runtime);
  auto user = runtime->user();
  auto prepared = prepareWithInProcessPump(runtime, *binding.environment);
  BOOST_CHECK_EQUAL(prepared.serviceName(), "/Inference");
  // This request goes through Runtime::prepare's production client factory;
  // the immediate cancellation keeps this identity probe independent of a
  // Provider response while still using the fixture-owned real Face.
  const auto bytes = Input::inlineBytes({0x01, 0x02, 0x03});
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(500);
  options.ackTimeout = std::chrono::milliseconds(50);
  auto first = user.request(prepared, bytes, options);
  auto second = user.request(prepared, bytes, options);
  const auto progress = first.progress();
  BOOST_CHECK(!progress.completed);
  BOOST_CHECK(!progress.total);
  BOOST_REQUIRE(!first.id().empty());
  BOOST_REQUIRE(!second.id().empty());
  BOOST_CHECK(first.id() != second.id());
  BOOST_CHECK(first.status() == RequestStatus::Pending ||
              first.status() == RequestStatus::Failed);
  BOOST_CHECK(second.status() == RequestStatus::Pending ||
              second.status() == RequestStatus::Failed);
  RequestOptions unsupportedMode;
  unsupportedMode.timeout = std::chrono::milliseconds(500);
  unsupportedMode.ackTimeout = std::chrono::milliseconds(50);
  unsupportedMode.outputMode = "TOKEN_STREAMING";
  BOOST_CHECK_EXCEPTION(user.request(prepared, bytes, unsupportedMode), DiError,
                        [] (const DiError& error) {
                          return error.code() == "UNSUPPORTED_CAPABILITY";
                        });

  auto otherRuntime = Runtime::open(runtimeConfig(fixture));
  auto otherUser = otherRuntime->user();
  BOOST_CHECK_EXCEPTION(otherUser.request(prepared, bytes, options), DiError,
                        [] (const DiError& error) {
                          return error.code() == "MODEL_RUNTIME_MISMATCH" &&
                                 error.boundary() == "request";
                        });
  otherRuntime->close();
  BOOST_REQUIRE(otherRuntime->drain(std::chrono::seconds(2)));

  first.cancel();
  second.cancel();
  BOOST_CHECK(first.status() == RequestStatus::Cancelled ||
              first.status() == RequestStatus::Failed);
  BOOST_CHECK(second.status() == RequestStatus::Cancelled ||
              second.status() == RequestStatus::Failed);
  runtime->close();
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, testDrainTimeout()));
}

BOOST_AUTO_TEST_CASE(VideoUsesTheRuntimeBoundRequestHandle)
{
  RuntimeFixture fixture;
  auto runtime = Runtime::open(runtimeConfig(fixture));
  auto binding = bindInProcessRuntime(fixture, runtime);
  const auto model = prepareWithInProcessPump(runtime, *binding.environment);
  using namespace std::chrono_literals;
  wan::WanGenerationOptions options;
  options.generationId = "invalid-toy-video";
  options.deadline = std::chrono::steady_clock::now() + 3s;
  const auto destination = fixture.root / "invalid-toy-clip";
  const wan::VideoRequest request{model, model, model, {}, {}, options, destination};
  auto foreign = Runtime::open(runtimeConfig(fixture));
  BOOST_CHECK_EXCEPTION(foreign->user().request(request), DiError, [] (const DiError& error) {
    return error.code() == "MODEL_RUNTIME_MISMATCH";
  });
  foreign->close();
  BOOST_REQUIRE(foreign->drain(2s));

  const auto handle = runtime->user().request(request);
  BOOST_CHECK_EQUAL(handle.id(), options.generationId);
  BOOST_CHECK_EXCEPTION(handle.result(2s), DiError, [] (const DiError& error) {
    return error.code() == "WAN_GENERATION_FAILED" && error.boundary() == "wan-generation";
  });
  BOOST_CHECK(handle.status() == RequestStatus::Failed);
  BOOST_CHECK(handle.progress().phase == RequestPhase::FAILED);
  BOOST_CHECK(!std::filesystem::exists(destination));
  handle.cancel();
  BOOST_CHECK(handle.status() == RequestStatus::Failed);
  runtime->close();
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, testDrainTimeout()));
}

// Stream lifecycle tests use the local Core stream API. Production invocation
// v3 rejects stream admission before creating a reader.
BOOST_AUTO_TEST_CASE(StreamingRequestReaderPreservesTerminalEventAcrossCancel)
{
  RuntimeFixture fixture(true);
  InProcessRuntimeBinding binding;
  auto runtime = Runtime::open(runtimeConfig(fixture));
  binding = bindInProcessRuntime(fixture, runtime, makeInProcessRuntimeEnvironment(false));
  auto prepared = prepareWithInProcessPump(runtime, *binding.environment);
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(500);
  options.ackTimeout = std::chrono::milliseconds(50);
  options.stream = StreamOptions{true};
  auto handle = runtime->user().request(prepared, Input::inlineBytes({0x01, 0x02, 0x03}), options);
  const auto pending = handle.progress();
  BOOST_REQUIRE(pending.completed);
  BOOST_REQUIRE(pending.total);
  BOOST_CHECK_EQUAL(*pending.completed, 0U);
  BOOST_CHECK_EQUAL(*pending.total, 32U);
  BOOST_CHECK(pending.failureCode.empty());
  auto reader = handle.events();
  BOOST_CHECK_EXCEPTION(reader.next(std::chrono::milliseconds(0)), DiError,
                        [] (const DiError& error) {
                          return error.code() == "WAIT_TIMEOUT" &&
                                 error.boundary() == "wait";
                        });
  auto cancelledCallbacks = std::make_shared<std::atomic<unsigned>>(0);
  auto pendingRead = reader.nextAsync(
    std::chrono::seconds(2),
    [cancelledCallbacks] (std::exception_ptr, std::optional<Event>) {
      cancelledCallbacks->fetch_add(1, std::memory_order_relaxed);
    });
  BOOST_CHECK_EXCEPTION(
    reader.nextAsync(std::chrono::seconds(2),
      [] (std::exception_ptr, std::optional<Event>) {}),
    DiError,
    [] (const DiError& error) {
      return error.code() == "READ_IN_PROGRESS" && error.boundary() == "events";
    });
  pendingRead.unsubscribe();
  auto movedReader = std::move(reader);
  BOOST_CHECK_EXCEPTION(reader.next(std::chrono::milliseconds(0)), DiError,
                        [] (const DiError& error) {
                          return error.code() == "READER_CLOSED" &&
                                 error.boundary() == "events";
                        });
  handle.cancel();
  const auto terminal = movedReader.next(std::chrono::seconds(2));
  BOOST_REQUIRE(terminal);
  BOOST_CHECK(terminal->terminal);
  BOOST_CHECK_EQUAL(terminal->requestId, handle.id());
  BOOST_CHECK_EQUAL(terminal->sequence, 1U);
  const auto cancelled = handle.progress();
  BOOST_CHECK(cancelled.phase == RequestPhase::CANCELLED);
  BOOST_CHECK_EQUAL(cancelled.failureCode, "CANCELLED");
  BOOST_CHECK_EQUAL(cancelled.failureBoundary, "request");
  BOOST_CHECK_EQUAL(cancelledCallbacks->load(std::memory_order_relaxed), 0U);
  BOOST_CHECK_EXCEPTION(movedReader.next(std::chrono::milliseconds(0)), DiError,
                        [] (const DiError& error) {
                          return error.code() == "CANCELLED" &&
                                 error.boundary() == "request";
                        });
  movedReader.close();
  // Release the reader and request state before draining the owning Runtime.
  // Keeping either handle alive here retains the factory-created native client
  // and its external Face while later tests run in the same process.
  pendingRead = Subscription{};
  movedReader = EventReader{};
  handle = RequestHandle{};
  runtime->close();
  // Runtime close includes the native client and Face cleanup boundary used
  // by C-04; use the qualification budget instead of a shorter fixture-only
  // bound so a valid cancellation drain cannot be rejected under load.
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, testDrainTimeout()));
}

BOOST_AUTO_TEST_CASE(VerifiedStreamingDefaultsMaterializeWithoutExplicitOptions)
{
  RuntimeFixture fixture(true);
  InProcessRuntimeBinding binding;
  auto runtime = Runtime::open(runtimeConfig(fixture));
  binding = bindInProcessRuntime(fixture, runtime, makeInProcessRuntimeEnvironment(false));
  auto prepared = prepareWithInProcessPump(runtime, *binding.environment);
  BOOST_REQUIRE(prepared.capabilities().streaming);
  BOOST_CHECK(std::find(prepared.capabilities().outputModes.begin(),
                        prepared.capabilities().outputModes.end(),
                        "TOKEN_STREAMING") != prepared.capabilities().outputModes.end());
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(500);
  options.ackTimeout = std::chrono::milliseconds(50);
  // The verified task contract supplies stream and generation defaults; an
  // ordinary caller need not duplicate those operator-owned fields.
  auto handle = runtime->user().request(prepared, Input::inlineBytes({0x01, 0x02, 0x03}), options);
  BOOST_REQUIRE(!handle.id().empty());
  handle.cancel();
  BOOST_CHECK(handle.status() == RequestStatus::Cancelled ||
              handle.status() == RequestStatus::Failed);
  runtime->close();
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, testDrainTimeout()));
}

BOOST_AUTO_TEST_CASE(InvocationV3RejectsStreamingBeforeSubmission)
{
  RuntimeFixture fixture(true);
  InProcessRuntimeBinding binding;
  auto runtime = Runtime::open(runtimeConfig(fixture));
  binding = bindInProcessRuntime(fixture, runtime);
  auto prepared = prepareWithInProcessPump(runtime, *binding.environment);
  BOOST_CHECK_EXCEPTION(runtime->user().request(prepared, Input::inlineBytes({0x01}), RequestOptions{}),
                        DiError, [] (const auto& error) {
                          return error.code() == "UNSUPPORTED_FEATURE";
                        });
  runtime->close();
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, testDrainTimeout()));
}

BOOST_AUTO_TEST_CASE(FinalGenerationUsesVerifiedDefaultsAndBoundedOverride)
{
  RuntimeFixture fixture(true);
  NativeJson config;
  std::ifstream(fixture.configPath) >> config;
  auto& request = config.at("request");
  request["generation_mode"] = "TOKEN_FINAL";
  request["generation_defaults"]["outputMode"] = "FULL";
  config.erase("conversation");
  std::ofstream(fixture.configPath) << nativeCanonicalJson(config);
  InProcessRuntimeBinding binding;
  auto runtime = Runtime::open(runtimeConfig(fixture));
  binding = bindInProcessRuntime(fixture, runtime);
  auto prepared = prepareWithInProcessPump(runtime, *binding.environment);
  BOOST_CHECK(!prepared.capabilities().streaming);
  RequestOptions options;
  options.timeout = std::chrono::seconds(2);
  options.ackTimeout = std::chrono::milliseconds(100);
  const auto input = Input::inlineBytes({0x01, 0x02, 0x03});
  for (const auto budget : {32U, 4U}) {
    if (budget == 4) options.generation = GenerationOptions{budget};
    auto handle = runtime->user().request(prepared, input, options);
    const auto pending = handle.progress();
    BOOST_CHECK(!pending.completed);
    BOOST_REQUIRE(pending.total);
    BOOST_CHECK_EQUAL(*pending.total, budget);
    handle.cancel();
    BOOST_CHECK(handle.progress().phase == RequestPhase::CANCELLED);
  }
  options.stream = StreamOptions{true};
  BOOST_CHECK_EXCEPTION(runtime->user().request(prepared, input, options), DiError,
    [] (const auto& error) { return error.code() == "UNSUPPORTED_CAPABILITY"; });
  runtime->close();
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, testDrainTimeout()));
}

BOOST_AUTO_TEST_CASE(OnnxSourceHybridPreparesThroughRuntime)
{
  // The generic source planner must reach Runtime preparation with a real
  // four-role hybrid candidate: prefix, two channel ranks and suffix.
  RuntimeFixture fixture(false, false, 4096, true);
  InProcessRuntimeBinding binding;
  auto runtime = Runtime::open(runtimeConfig(fixture));
  binding = bindInProcessRuntime(fixture, runtime);
  auto prepared = prepareWithInProcessPump(runtime, *binding.environment);
  const auto package = ndnsf::di::DiPreparedModelTestAccess::package(prepared);
  BOOST_REQUIRE(package);
  BOOST_REQUIRE(package->catalog.cooperativeSplitter);
  const auto candidates = package->catalog.cooperativeSplitter->enumerate(
    package->catalog.model.descriptor, package->catalog.model.graph, NativeCandidateBudget{1, 1000, 1},
    ExtensionControl{std::chrono::steady_clock::time_point::max(), {}});
  BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
  BOOST_CHECK_EQUAL(candidates.front().executionPlan.roles.size(), 4U);
  BOOST_CHECK_EQUAL(candidates.front().sourceTransformByRole.size(), 3U);
  runtime->close();
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, testDrainTimeout()));
}

BOOST_AUTO_TEST_CASE(PreparedRequestCompletesThroughCoreCollaborationFixture)
{
  RuntimeFixture fixture;
  ndn_service_framework::test::BootstrapProfile profile;
  // Match the operator-pinned Runtime identity/group so the production
  // factory's frozen request contract and the fixture ServiceUser are the
  // same principal after the internal transport override.
  profile.groupPrefix = ndn::Name("/group");
  profile.syncPrefix = ndn::Name("/ndnsf/spec185/t005/sync");
  profile.userIdentity = ndn::Name("/user");
  profile.providerIdentity = ndn::Name("/provider");
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = ndn::Name("/aa");
  profile.serviceName = ndn::Name("/Inference");
  auto environment = std::make_shared<
    ndn_service_framework::test::NdnsfIntegrationEnvironment>(profile);
  environment->bootstrap();

  const auto serviceName = environment->profile().serviceName.toUri();
  const auto requesterName = environment->user().getName().toUri();
  const auto providerName = environment->provider().getName().toUri();
  const auto offerKey = deterministicEd25519Key(0x31);
  const auto offerKeyId = nativePlanningDigest(rawPublicKey(offerKey));
  const auto candidatePolicyDigest = nativePlanningDigest("di-t005-provider-policy");
  const auto policy = nativeCanonicalJson(NativeJson{
    {"schema", "spec180-provider-offer-trust-v1"},
    {"candidateId", "di-t005"}, {"candidateDigest", candidatePolicyDigest},
    {"trustSchema", "/spec185/t005/trust"},
    {"entries", NativeJson::array({NativeJson{
      {"provider", providerName}, {"service", serviceName},
      {"keyLocatorPrefix", environment->provider().getSigningKeyName().toUri()},
      {"signerKeyId", offerKeyId},
      {"certificateName", environment->provider().getSigningCertificateName().toUri()}}})}});
  auto admission = std::make_shared<NativeOfferAdmission>(
    policy, std::map<std::string, std::string>{{offerKeyId, publicKeyPem(offerKey)}},
    candidatePolicyDigest);

  // Preparation publishes the canonical encrypted material before the first
  // request.  Bind the same LocalMock Core user and a request-independent
  // grant client before prepare(), then replace only the grant client after
  // the package supplies the manifest-bound grant inputs below.
  const auto requesterKey = deterministicEd25519Key(0x41);
  const auto authorityKey = deterministicEd25519Key(0x51);
  const auto authorityName = environment->profile().attributeAuthority.toUri();
  const std::string protectionEpoch = "epoch-1";
  NativeAuthenticatedGrantClient::Issue earlyIssue = [] (
    const NativeSignedGrantRequest&, const std::string&, std::uint64_t,
    const NativeGrantControl& control) {
    control.check();
    return NativeKeyGrant{};
  };
  NativeAuthenticatedGrantClient::Publish earlyPublish = [] (
    const std::string& name, const std::string&, const NativeGrantControl& control) {
    control.check();
    return name;
  };
  auto earlyGrants = std::make_shared<NativeAuthenticatedGrantClient>(
    requesterName, requesterKey, authorityName, rawPublicKey(authorityKey),
    protectionEpoch, std::move(earlyIssue), std::move(earlyPublish));

  // Construct the fixture before Runtime so the borrowed test transport
  // remains alive until the Runtime owner has completed its drain fence.
  auto runtime = Runtime::open(runtimeConfig(fixture));
  auto environmentUser = std::shared_ptr<ndn_service_framework::ServiceUser>(
    &environment->user(), [] (ndn_service_framework::ServiceUser*) {});
  ndnsf::di::detail::RuntimeTestAccess::bindProviderFixture(
    runtime, environmentUser, earlyGrants, admission);
  auto prepared = prepareWithInProcessPump(runtime, *environment);
  const auto package = ndnsf::di::DiPreparedModelTestAccess::package(prepared);

  const auto model = package->catalog.model.descriptor;
  const auto candidates = package->catalog.cooperativeSplitter->enumerate(
    model, package->catalog.model.graph, NativeCandidateBudget{1, 1000, 1},
    ExtensionControl{std::chrono::steady_clock::time_point::max(), {}});
  BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
  const auto roles = candidates.front().executionPlan.roles;
  BOOST_REQUIRE(!roles.empty());

  NativeProviderOfferV3Config offerConfig;
  offerConfig.provider = providerName;
  offerConfig.service = serviceName;
  offerConfig.bootEpoch = providerName + ":" + environment->provider().getProviderBootEpoch();
  offerConfig.signerKeyId = offerKeyId;
  offerConfig.acceptedRoles = roles;
  offerConfig.backends = {"onnxruntime-cpu"};
  // The Core-only handler below simulates the result of this V2 component plan.
  offerConfig.capabilities = {NATIVE_STEP_PLAN_CAPABILITY_V2};
  offerConfig.hasModel = true;
  offerConfig.signDigest = [offerKey] (const std::string& value) {
    return signDigest(offerKey, value);
  };
  const auto recipientKey = deterministicEd25519Key(0x61);
  const auto registration = nativeParseJson(package->registration->configurationJson);
  BOOST_REQUIRE_EQUAL(registration.at("grant").at("protection_epoch").get<std::string>(),
                      protectionEpoch);
  NativeGrantIssuerConfig issuerConfig;
  issuerConfig.authorityIdentity = authorityName;
  issuerConfig.requesterIdentity = requesterName;
  issuerConfig.protectionEpoch = protectionEpoch;
  issuerConfig.keyId = "di-t005-grant-key";
  issuerConfig.authorityPrivateKey = authorityKey;
  issuerConfig.requesterPublicKey = requesterKey;
  issuerConfig.allowedModelManifests = {package->catalog.model.modelManifestDigest};
  // The requester grants against the request-scoped published root digest;
  // authorize that root to resolve back to the package's immutable source.
  issuerConfig.publicationSources.emplace(
    package->catalog.model.modelManifestDigest,
    NativeGrantPublicationSource{
      package->catalog.model.descriptor.modelName,
      package->catalog.model.descriptor.contentDigest,
      package->catalog.model.canonicalSourceDigest,
      package->catalog.model.canonicalInitializerObjectDigest,
      nativePlanningDigest("fixture-profile")});
  issuerConfig.recipientPublicKeys = {{providerName, recipientKey}};
  issuerConfig.contentKey = [] (const auto&, const auto&) {
    return std::vector<std::uint8_t>(32, 0x77);
  };
  auto grantIssuer = std::make_shared<NativeArtifactGrantIssuer>(std::move(issuerConfig));
  NativeAuthenticatedGrantClient::Issue issue = [grantIssuer] (
    const NativeSignedGrantRequest& request, const std::string& publishedManifest,
    std::uint64_t expiresAtMs, const NativeGrantControl& control) {
    control.check();
    const auto nowMs = static_cast<std::uint64_t>(std::chrono::duration_cast<
      std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    return grantIssuer->issue(request, nowMs, expiresAtMs, publishedManifest);
  };
  NativeAuthenticatedGrantClient::Publish publish = [] (
    const std::string& name, const std::string&, const NativeGrantControl& control) {
    control.check();
    return name;
  };
  auto grants = std::make_shared<NativeAuthenticatedGrantClient>(
    requesterName, requesterKey, authorityName, rawPublicKey(authorityKey),
    protectionEpoch, std::move(issue), std::move(publish));

  auto ackCount = std::make_shared<std::atomic<unsigned>>(0);
  auto responseCount = std::make_shared<std::atomic<unsigned>>(0);
  auto wrongDigestRejected = std::make_shared<std::atomic<bool>>(false);
  auto protectedInputFetched = std::make_shared<std::atomic<bool>>(false);
  const std::string protectedInput = "request-level-protected-input";
  const auto protectedInputDigest = nativePlanningDigest(protectedInput);
  auto observationMutex = std::make_shared<std::mutex>();
  auto ackRequestIds = std::make_shared<std::set<std::string>>();
  auto selectionByRequest = std::make_shared<std::map<std::string, std::string>>();
  auto grantRequestIds = std::make_shared<std::map<std::string, std::set<std::string>>>();
  const auto acceptedRepositoryDigest = nativePlanningDigest("di-t005-repository-ciphertext");
  environment->provider().addCollaborationHandler(
    ndn::Name(serviceName),
    [offerConfig, acceptedRepositoryDigest, wrongDigestRejected, protectedInputDigest, ackCount,
     observationMutex, ackRequestIds] (
      const ndn_service_framework::RequestMessage& request) {
      ackCount->fetch_add(1, std::memory_order_relaxed);
      const auto payload = request.getPayload();
      try {
        const auto root = nativeParseJson(std::string(payload.begin(), payload.end()));
        const auto requestId = root.value("request_id", std::string{});
        if (root.value("input_transport", std::string{}) == "REPO_REF") {
          const auto reference = root.value("input_reference", NativeJson::object());
          if (reference.value("plaintextDigest", std::string{}) != protectedInputDigest &&
              reference.value("ciphertextDigest", std::string{}) != acceptedRepositoryDigest) {
            wrongDigestRejected->store(true, std::memory_order_release);
            ndn_service_framework::ServiceProvider::AckDecision decision;
            decision.message = "DI_INPUT_DIGEST_REJECTED";
            return decision;
          }
        }
        if (!requestId.empty()) {
          std::lock_guard<std::mutex> lock(*observationMutex);
          ackRequestIds->insert(requestId);
        }
      }
      catch (...) {
        // The production offer parser below remains authoritative.
      }
      const auto issued = issueNativeProviderOfferV3(
        std::vector<std::uint8_t>(payload.begin(), payload.end()), offerConfig,
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count()));
      ndn_service_framework::ServiceProvider::AckDecision decision;
      if (!issued || !issued->status) {
        decision.message = issued ? issued->message : "DI_NATIVE_REQUEST_NOT_V3";
        return decision;
      }
      decision.status = true;
      decision.message = issued->message;
      decision.payload = ndn::Buffer(issued->payload.begin(), issued->payload.end());
      decision.pendingStateTtlMs = issued->pendingStateTtlMs;
      return decision;
    },
    [responseCount, observationMutex, selectionByRequest, grantRequestIds,
     protectedInputFetched, protectedInput]
      (ndn_service_framework::ServiceProvider::CollaborationContext& context,
       const ndn_service_framework::RequestMessage& request) {
      const auto wire = request.getPayload();
      const auto requestJson = nativeParseJson(std::string(wire.begin(), wire.end()));
      if (requestJson.value("input_transport", "") == "REPO_REF") {
        // The fixture co-hosts the component roles. Only its ingress owns
        // the initial input, and must complete the probe before it responds.
        if (context.assignment().role != "Front") return;
        const auto& reference = requestJson.at("input_reference");
        const ndn::Name name(reference.at("dataName").get<std::string>());
        const auto deadline = context.assignment().workDeadline;
        if (context.fetchEncryptedLargeDataCurrent(name, ndn::Name("/wrong-owner"), deadline))
          throw std::runtime_error("protected input admitted a different Producer");
        const auto plaintext = context.fetchEncryptedLargeDataCurrent(
          name, context.requesterName(), deadline);
        if (!plaintext || std::string(plaintext->begin(), plaintext->end()) != protectedInput ||
            reference.at("plaintextSize") != plaintext->size())
          throw std::runtime_error("protected request input bytes differ from the original");
        protectedInputFetched->store(true, std::memory_order_release);
      }
      const auto assignment = context.assignment().assignmentPayload;
      const auto root = nativeParseJson(std::string(assignment.begin(), assignment.end()));
      const auto requestId = root.value("request_id", std::string{});
      const auto selectionDigest = context.assignment().selectionDigest;
      const auto grant = root.value("grant_binding", NativeJson::object());
      const auto grantRequestId = grant.value("request_id", std::string{});
      bool firstResponseForRequest = false;
      {
        std::lock_guard<std::mutex> lock(*observationMutex);
        firstResponseForRequest = selectionByRequest->emplace(requestId, selectionDigest).second;
        (*grantRequestIds)[requestId].insert(grantRequestId);
      }
      const std::string responseText = "di-provider-response";
      const ndn::Buffer payload(reinterpret_cast<const std::uint8_t*>(responseText.data()),
                                responseText.size());
      context.publishFinalResponse(payload);
      if (firstResponseForRequest)
        responseCount->fetch_add(1, std::memory_order_relaxed);
    });

  environment->enableProductionIngressForTest();
  environment->provider().markHybridResponseKeyWrappedForTest(serviceName);
  const auto ackKey = environment->provider().prepareHybridSendKeyForTest(serviceName, "ACK");
  const auto responseKey = environment->provider().prepareHybridSendKeyForTest(serviceName, "RESPONSE");
  environment->user().cacheHybridReceiveKeyForTest(ackKey.keyId, ackKey.epochId, ackKey.key);
  environment->user().cacheHybridReceiveKeyForTest(responseKey.keyId, responseKey.epochId, responseKey.key);
  const auto selectionKey = environment->user().prepareHybridSendKeyForTest(serviceName, "SELECTION");
  environment->provider().cacheHybridReceiveKeyForTest(selectionKey.keyId, selectionKey.epochId, selectionKey.key);

  // Keep the Provider fixture's transport and grant owner, but invoke the
  // production Runtime::makeRuntimeClient factory through the prepared
  // package's frozen clientFactory.  This test-only override is internal and
  // never changes the public Runtime/PreparedModel API or its owner registry.
  ndnsf::di::detail::RuntimeTestAccess::bindProviderFixture(
    runtime, environmentUser, grants, admission);
  auto providerPrepared = prepared;

  RequestOptions options;
  // Concurrent selections externalize multiple assignment payloads;
  // keep the fixture's ACK budget above that observed transport work while
  // retaining a bounded request deadline for the negative paths below.
  options.timeout = std::chrono::seconds(10);
  options.ackTimeout = std::chrono::seconds(5);
  auto first = runtime->user().request(providerPrepared, Input::inlineBytes({0x01, 0x02, 0x03}), options);
  auto second = runtime->user().request(providerPrepared, Input::inlineBytes({0x04, 0x05, 0x06}), options);
  BOOST_REQUIRE_NE(first.id(), second.id());
  const auto firstId = first.id();
  BOOST_REQUIRE(first.status() == RequestStatus::Pending);
  BOOST_CHECK_EXCEPTION(first.events(), DiError,
                        [] (const DiError& error) {
                          return error.code() == "UNSUPPORTED_CAPABILITY" &&
                                 error.boundary() == "events";
                        });
  BOOST_CHECK_EXCEPTION(first.result(std::chrono::milliseconds(0)), DiError,
                        [] (const DiError& error) {
                          return error.code() == "LOCAL_WAIT_TIMEOUT" &&
                                 error.boundary() == "wait";
                        });

  auto observedTerminals = std::make_shared<std::atomic<unsigned>>(0);
  auto cancelledObservations = std::make_shared<std::atomic<unsigned>>(0);
  auto observation = first.observe(
    [observedTerminals, firstId] (const Event& event) {
      if (event.terminal && event.requestId == firstId)
        observedTerminals->fetch_add(1, std::memory_order_relaxed);
    });
  auto cancelledObservation = first.observe(
    [cancelledObservations] (const Event&) {
      cancelledObservations->fetch_add(1, std::memory_order_relaxed);
    });
  cancelledObservation.unsubscribe();
  auto completionPromise = std::make_shared<std::promise<bool>>();
  auto completionSet = std::make_shared<std::atomic<bool>>(false);
  auto completionSubscription = first.onCompletion(
    [completionPromise, completionSet, firstId]
    (std::exception_ptr error, std::optional<Result> result) {
      if (!completionSet->exchange(true, std::memory_order_acq_rel))
        completionPromise->set_value(!error && result && result->requestId == firstId);
    });
  auto resultAsyncPromise = std::make_shared<std::promise<bool>>();
  auto resultAsyncSet = std::make_shared<std::atomic<bool>>(false);
  auto resultAsyncSubscription = first.resultAsync(
    std::chrono::seconds(10),
    [resultAsyncPromise, resultAsyncSet, firstId]
    (std::exception_ptr error, std::optional<Result> result) {
      if (!resultAsyncSet->exchange(true, std::memory_order_acq_rel))
        resultAsyncPromise->set_value(!error && result && result->requestId == firstId);
    });
  auto timedWaitPromise = std::make_shared<std::promise<bool>>();
  auto timedWaitSet = std::make_shared<std::atomic<bool>>(false);
  auto timedWaitSubscription = second.resultAsync(
    std::chrono::milliseconds(1),
    [timedWaitPromise, timedWaitSet]
    (std::exception_ptr error, std::optional<Result> result) {
      if (timedWaitSet->exchange(true, std::memory_order_acq_rel))
        return;
      bool timedOut = !result;
      try {
        if (error) std::rethrow_exception(error);
      }
      catch (const DiError& value) {
        timedOut = timedOut && value.code() == "WAIT_TIMEOUT" &&
          value.boundary() == "wait";
      }
      catch (...) {
        timedOut = false;
      }
      timedWaitPromise->set_value(timedOut);
    });
  // Completion and timed-result waiters share one bounded native slot pool.
  // Release one slot and prove that a new subscription can reuse it.
  std::vector<Subscription> extraSubscriptions;
  extraSubscriptions.reserve(61);
  for (unsigned index = 0; index < 61; ++index) {
    extraSubscriptions.push_back(first.onCompletion(
      [] (std::exception_ptr, std::optional<Result>) {}));
  }
  BOOST_CHECK_EXCEPTION(
    first.onCompletion([] (std::exception_ptr, std::optional<Result>) {}), DiError,
    [] (const DiError& error) {
      return error.code() == "SUBSCRIPTION_LIMIT" && error.boundary() == "completion";
    });
  extraSubscriptions.back().unsubscribe();
  auto recycledSubscription = first.onCompletion(
    [] (std::exception_ptr, std::optional<Result>) {});

  auto firstObservation = startConversationResultObservation(first, std::chrono::seconds(10));
  auto secondObservation = startConversationResultObservation(second, std::chrono::seconds(10));
  // pumpUntil is intentionally bounded so setup-only callers cannot spin
  // forever.  A deferred collaboration's ACK window may expire at the end of
  // one bounded pump, so continue with another bounded pump before joining
  // the workers.  This keeps the test driver alive through the real Face
  // scheduler boundary without relying on std::future's shared state.
  pumpUntilConversationResultsReady(*environment, firstObservation, secondObservation,
                                    std::chrono::seconds(10));
  const auto firstResult = firstObservation->get();
  const auto secondResult = secondObservation->get();
  auto completionReady = completionPromise->get_future();
  auto resultAsyncReady = resultAsyncPromise->get_future();
  auto timedWaitReady = timedWaitPromise->get_future();
  BOOST_REQUIRE(completionReady.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  BOOST_REQUIRE(resultAsyncReady.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  BOOST_REQUIRE(timedWaitReady.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  BOOST_CHECK(completionReady.get());
  BOOST_CHECK(resultAsyncReady.get());
  BOOST_CHECK(timedWaitReady.get());
  BOOST_CHECK_EQUAL(observedTerminals->load(std::memory_order_relaxed), 1U);
  BOOST_CHECK_EQUAL(cancelledObservations->load(std::memory_order_relaxed), 0U);
  BOOST_CHECK_EQUAL(std::string(firstResult.payload.begin(), firstResult.payload.end()),
                    "di-provider-response");
  BOOST_CHECK_EQUAL(firstResult.requestId, firstId);
  BOOST_CHECK_EQUAL(firstResult.modelDigest, model.intentDigest());
  BOOST_CHECK(!firstResult.planDigest.empty());
  BOOST_CHECK_EQUAL(std::string(secondResult.payload.begin(), secondResult.payload.end()),
                    "di-provider-response");
  BOOST_CHECK_EQUAL(secondResult.modelDigest, model.intentDigest());
  BOOST_CHECK(!secondResult.planDigest.empty());
  BOOST_CHECK_EQUAL(ackCount->load(std::memory_order_relaxed), 2U);
  BOOST_CHECK_EQUAL(responseCount->load(std::memory_order_relaxed), 2U);
  {
    std::lock_guard<std::mutex> lock(*observationMutex);
    BOOST_CHECK_EQUAL(ackRequestIds->size(), 2U);
    BOOST_CHECK_EQUAL(selectionByRequest->size(), 2U);
    BOOST_CHECK_EQUAL(grantRequestIds->size(), 2U);
    for (const auto& item : *grantRequestIds) {
      BOOST_CHECK_EQUAL(item.second.size(), 1U);
      BOOST_CHECK_EQUAL(*item.second.begin(), item.first);
      BOOST_CHECK(!selectionByRequest->at(item.first).empty());
    }
  }

  // The public blocking API must traverse the same production requester,
  // authenticated ACK/Selection, Provider execution, response decoding and
  // Runtime-owned client lifetime as request().  Run it in a C++ worker while
  // this fixture pumps the real Face; a local fake client would miss the
  // scheduling and transport boundaries that this regression protects.
  auto runObservation = startPreparedRunObservation(
    runtime->user(), providerPrepared, Input::inlineBytes({0x0a, 0x0b, 0x0c}), options);
  pumpUntilPreparedRunReady(*environment, runObservation, std::chrono::seconds(10));
  const auto runResult = runObservation->get();
  BOOST_CHECK_EQUAL(std::string(runResult.payload.begin(), runResult.payload.end()),
                    "di-provider-response");
  BOOST_REQUIRE(!runResult.requestId.empty());
  BOOST_CHECK_EQUAL(runResult.modelDigest, model.intentDigest());
  BOOST_CHECK(!runResult.planDigest.empty());
  BOOST_CHECK_EQUAL(ackCount->load(std::memory_order_relaxed), 3U);
  BOOST_CHECK_EQUAL(responseCount->load(std::memory_order_relaxed), 3U);
  {
    std::lock_guard<std::mutex> lock(*observationMutex);
    BOOST_CHECK_EQUAL(ackRequestIds->size(), 3U);
    BOOST_CHECK_EQUAL(selectionByRequest->size(), 3U);
    BOOST_CHECK_EQUAL(grantRequestIds->size(), 3U);
    BOOST_CHECK(grantRequestIds->count(runResult.requestId) == 1U);
    BOOST_CHECK(selectionByRequest->count(runResult.requestId) == 1U);
  }

  auto protectedOptions = options;
  protectedOptions.maxInlineInputBytes = 1;
  auto protectedHandle = runtime->user().request(providerPrepared,
    Input::inlineBytes({protectedInput.begin(), protectedInput.end()}), protectedOptions);
  auto protectedObservation = startConversationResultObservation(
    protectedHandle, std::chrono::seconds(10));
  pumpUntilConversationResultReady(*environment, protectedObservation, std::chrono::seconds(10));
  const auto protectedResult = protectedObservation->get();
  BOOST_CHECK_EQUAL(protectedResult.modelDigest, providerPrepared.modelIntentDigest());
  BOOST_CHECK(protectedInputFetched->load(std::memory_order_acquire));

  // A repository reference keeps its complete canonical metadata on the
  // request wire.  The Provider fixture applies the same authenticated
  // content-digest gate used by its data owner and must reject a hot request
  // whose ciphertext digest does not match the object bound to this service.
  const NativeJson wrongReference = {
    {"authorizationScope", "/group/di"},
    {"ciphertextDigest", "sha256:" + std::string(64, 'b')},
    {"dataName", "/group/data/di-t005"}, {"encrypted", true},
    {"manifestDigest", "sha256:" + std::string(64, 'c')},
    {"plaintextSize", 3}, {"protectionEpoch", "fixture-epoch"} };
  auto wrongDigestRequest = runtime->user().request(providerPrepared,
    Input::repository(DataRef::fromPublishedMetadata(nativeCanonicalJson(wrongReference))), options);
  auto wrongDigestObservation = startConversationResultObservation(
    wrongDigestRequest, std::chrono::seconds(5));
  pumpUntilConversationResultReady(*environment, wrongDigestObservation,
                                   std::chrono::seconds(5));
  bool wrongDigestFailed = false;
  try {
    (void)wrongDigestObservation->get();
  }
  catch (const std::exception&) {
    wrongDigestFailed = true;
  }
  BOOST_CHECK(wrongDigestFailed);
  BOOST_CHECK(wrongDigestRejected->load(std::memory_order_acquire));

  // Advance the installed Controller status after the grant/response keys
  // are already hot.  A subsequent request must fail closed instead of
  // reusing the cached authorization material for a revoked identity.
  const auto now = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  const auto currentVersion = environment->user().getControllerVersion();
  const auto nextEpoch = currentVersion ? currentVersion->controllerEpoch + 1 : 2;
  ndn_service_framework::PolicyStatusData revokedStatus;
  revokedStatus.setServiceName(ndn::Name(serviceName));
  revokedStatus.setControllerVersion(ndn_service_framework::ControllerVersion{now, nextEpoch});
  revokedStatus.setValidity(now - 1000, now + 120000);
  revokedStatus.setPolicyDigest("sha256:" + std::string(64, '0'));
  revokedStatus.setControllerCertificate(ndn::Name("/spec185/t005/controller"));
  ndn_service_framework::RevocationTarget revokedUser;
  revokedUser.kind = ndn_service_framework::RevocationKind::IDENTITY;
  revokedUser.targetIdentity = ndn::Name(requesterName);
  revokedStatus.addRevocation(revokedUser);
  BOOST_REQUIRE(environment->user().installControllerStatus(revokedStatus));

  auto revokedRequest = runtime->user().request(providerPrepared, Input::inlineBytes({0x06, 0x07, 0x08}), options);
  auto revokedObservation = startConversationResultObservation(
    revokedRequest, std::chrono::seconds(5));
  pumpUntilConversationResultReady(*environment, revokedObservation,
                                   std::chrono::seconds(5));
  bool revokedFailed = false;
  try {
    (void)revokedObservation->get();
  }
  catch (const std::exception&) {
    revokedFailed = true;
  }
  BOOST_CHECK(revokedFailed);
  BOOST_CHECK(revokedRequest.status() == RequestStatus::Failed ||
              revokedRequest.status() == RequestStatus::Cancelled);

  // The status advance intentionally re-arms the fixture User's NAC DKEY
  // fetch.  Finish that real AA/User exchange before destroying the borrowed
  // Face; otherwise SegmentFetcher retains pending interests into the
  // sanitizer exit path even though the request itself is terminal.
  bool userReadyAfterRevocation = false;
  environment->pumpUntilWithAttributeAuthority([&] {
    userReadyAfterRevocation = environment->user().isNacConsumerReadyForTest();
    return userReadyAfterRevocation;
  });
  BOOST_CHECK(userReadyAfterRevocation);

  runtime->close();
  // This test-only binding borrows the integration environment's Face.  Run
  // the Runtime drain concurrently while pumping that borrowed transport so
  // terminal collaboration cleanup reaches the same external I/O owner.
  auto drainObservation = startBooleanResultObservation([runtime] {
    return runtime->drain(std::chrono::seconds(2));
  });
  pumpUntilBooleanResultReady(*environment, drainObservation, std::chrono::seconds(2));
  BOOST_CHECK(drainObservation->get());
}

#if defined(SPEC189_REQUEST_SELECTOR) || defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
struct LocalRepoOwnerFixture
{
  std::filesystem::path root;
  std::string objectName;
  std::shared_ptr<ndnsf_distributed_repo::RepoCore> repo;
  std::shared_ptr<const ndnsf_distributed_repo::RepoSourceProvider> concreteProvider;
  std::shared_ptr<const ndnsf::di::RepositorySourceProvider> sourceProvider;

  LocalRepoOwnerFixture() = default;
  LocalRepoOwnerFixture(const LocalRepoOwnerFixture&) = delete;
  LocalRepoOwnerFixture& operator=(const LocalRepoOwnerFixture&) = delete;
  LocalRepoOwnerFixture(LocalRepoOwnerFixture&& other) noexcept
    : root(std::move(other.root)), objectName(std::move(other.objectName)),
      repo(std::move(other.repo)), concreteProvider(std::move(other.concreteProvider)),
      sourceProvider(std::move(other.sourceProvider))
  {
    other.root.clear();
  }
  LocalRepoOwnerFixture& operator=(LocalRepoOwnerFixture&&) = delete;

  ~LocalRepoOwnerFixture()
  {
    sourceProvider.reset();
    concreteProvider.reset();
    repo.reset();
    std::error_code error;
    if (!root.empty()) {
      std::filesystem::remove_all(root, error);
      BOOST_CHECK_MESSAGE(!error,
                          "local Repo fixture root cleanup failed: " + error.message());
      error.clear();
      std::filesystem::remove(root.string() + ".authority.lock", error);
      BOOST_CHECK_MESSAGE(!error,
                          "local Repo fixture lock cleanup failed: " + error.message());
    }
  }
};

LocalRepoOwnerFixture
makeLocalRepoOwner(const RuntimeFixture& fixture,
                   const std::filesystem::path& fixedRoot = {})
{
  const auto config = nativeParseJson(readTextFile(fixture.configPath));
  const auto& source = config.at("catalog").at("source");
  const auto sourceName = source.at("data_name").get<std::string>();
  const auto sourceFile = source.value("file", std::string{});
  if (sourceName.empty() || sourceFile.empty())
    throw std::runtime_error("local Repo fixture source identity is incomplete");
  const auto sourcePath = (fixture.configPath.parent_path() / sourceFile).lexically_normal();
  if (!std::filesystem::is_regular_file(sourcePath))
    throw std::runtime_error("local Repo fixture source fallback is unavailable: " +
                             sourcePath.string());

  LocalRepoOwnerFixture owner;
  owner.root = fixedRoot.empty() ? fixture.root / ("repo-source-" + std::to_string(::getpid()))
                                 : fixedRoot;
  std::filesystem::create_directories(owner.root);
  std::error_code permissionsError;
  std::filesystem::permissions(owner.root, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace,
                               permissionsError);
  if (permissionsError)
    throw std::runtime_error("local Repo fixture permissions failed: " +
                             permissionsError.message());
  owner.objectName = sourceName;
  ndnsf_distributed_repo::StorageCapability capability;
  capability.repoNode = "/ndnsf/local-repo";
  capability.freeBytes = 64U * 1024U * 1024U;
  capability.repoMode = "persistent";
  auto store = ndnsf_distributed_repo::makeFilesystemRepoStore(
    owner.root.string(), 16U * 1024U * 1024U, 1U * 1024U * 1024U,
    "ndnsf-local");
  owner.repo = std::make_shared<ndnsf_distributed_repo::RepoCore>(
    std::move(capability), std::move(store));
  owner.concreteProvider = std::make_shared<ndnsf_distributed_repo::RepoSourceProvider>(
    owner.repo);
  owner.sourceProvider = owner.concreteProvider;
  return owner;
}
#endif

static void
runServedProvider(bool full, bool split = false, bool ownerRecovery = false, bool staleBoot = false)
{
  // This is the production-chain counterpart to the Core collaboration
  // fixture above. Use the maintained compact ONNX oracle so the selector does
  // not depend on an ignored, locally supplied Qwen model file. The selected
  // request still traverses Provider::serve and its native assembly/runner
  // pipeline; Spec194 also binds the signed V4 offer to the placement proposal.
  // The terminal float32 TensorBundle includes codec metadata beyond its
  // twelve-byte tensor payload.
  RuntimeFixture fixture(false, false, 4096, false, full);
  ndn_service_framework::test::BootstrapProfile profile;
  profile.groupPrefix = ndn::Name("/group");
  profile.syncPrefix = ndn::Name("/ndnsf/spec185/served-provider/sync");
  profile.userIdentity = ndn::Name("/user");
  profile.providerIdentity = ndn::Name("/provider");
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = ndn::Name("/aa");
  profile.serviceName = ndn::Name("/Inference");
  profile.providerRoles = full ? std::vector<std::string>{"/FullModel"} :
                                 std::vector<std::string>{"/Front", "/Merge"};
  if (full)
    profile.additionalServices.emplace_back(EXECUTION_LEASE_SERVICE_NAME);
  profile.providerCount = split ? 2 : 1;
  profile.deferBridgeDelivery = true;
  profile.providerFacesHaveDedicatedIoWorkers = true;
  profile.providerFacesUseIndependentIoContexts = true;
  auto environment = std::make_shared<
    ndn_service_framework::test::NdnsfIntegrationEnvironment>(profile);
  environment->bootstrap();
  const auto version = installSignedFixtureStatus(*environment);
  if (full)
    installSignedFixtureStatus(*environment, std::nullopt, profile.additionalServices.front(), version);

  // When both roles are co-located, give each
  // role a ServiceProvider handler thread and a NativeProviderHandler worker,
  // so a consumer readiness wait cannot queue its local producer behind itself.
  const auto providerRoleWorkerCount = split ? 1U : profile.providerRoles.size();
  environment->provider().setHandlerThreads(providerRoleWorkerCount);
  BOOST_REQUIRE_EQUAL(environment->provider().getHandlerThreads(),
                      providerRoleWorkerCount);

  const auto serviceName = environment->profile().serviceName.toUri();
  const auto requesterName = environment->user().getName().toUri();
  NativeJson trusted = NativeJson::array();
  std::map<std::string, std::string> signingKeys;
  std::vector<std::string> providers;
  for (std::size_t i = 0; i < profile.providerCount; ++i) {
    auto& actor = environment->provider(i);
    providers.push_back(actor.getName().toUri());
    const auto key = deterministicEd25519Key(0x31 + i);
    const auto id = nativePlanningDigest(rawPublicKey(key));
    signingKeys.emplace(id, publicKeyPem(key));
    trusted.push_back({{"provider", providers.back()}, {"service", serviceName},
      {"keyLocatorPrefix", actor.getSigningKeyName().toUri()}, {"signerKeyId", id},
      {"certificateName", actor.getSigningCertificateName().toUri()}});
  }
  const auto candidatePolicyDigest = nativePlanningDigest(
    "di-served-provider-policy");
  const auto policy = nativeCanonicalJson(NativeJson{
    {"schema", "spec180-provider-offer-trust-v1"},
    {"candidateId", "di-served-provider"},
    {"candidateDigest", candidatePolicyDigest},
    {"trustSchema", "/group/trust"},
    {"entries", trusted}});
  auto admission = std::make_shared<NativeOfferAdmission>(policy, signingKeys,
    candidatePolicyDigest);

  // Bind the prepared model to the same LocalMock ServiceUser that has a
  // routed Attribute Authority.  Runtime::open is intentionally metadata-only;
  // a pre-bind avoids constructing an unroutable production ServiceUser just
  // to publish the model before the provider fixture is installed.
  const auto earlyRequesterKey = deterministicEd25519Key(0x41);
  const auto earlyAuthorityKey = deterministicEd25519Key(0x51);
  NativeAuthenticatedGrantClient::Issue earlyIssue = [] (
    const NativeSignedGrantRequest&, const std::string&, std::uint64_t,
    const NativeGrantControl& control) {
    control.check();
    return NativeKeyGrant{};
  };
  NativeAuthenticatedGrantClient::Publish earlyPublish = [] (
    const std::string& name, const std::string&, const NativeGrantControl& control) {
    control.check();
    return name;
  };
  auto earlyGrants = std::make_shared<NativeAuthenticatedGrantClient>(
    requesterName, earlyRequesterKey, profile.attributeAuthority.toUri(),
    rawPublicKey(earlyAuthorityKey), "epoch-1", std::move(earlyIssue),
    std::move(earlyPublish));
  auto environmentUser = std::shared_ptr<ndn_service_framework::ServiceUser>(
    &environment->user(), [] (ndn_service_framework::ServiceUser*) {});

#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  auto placementCapture = std::make_shared<Spec194PlacementCapture>();
  auto repoOwner = makeLocalRepoOwner(fixture);
  auto encryptedRangeStore = std::make_shared<
    ndnsf_distributed_repo::RepoEncryptedLargeDataStore>(repoOwner.repo);
  auto runtimeConfiguration = runtimeConfig(fixture);
  runtimeConfiguration.repositorySourceProvider = repoOwner.sourceProvider;
  // Durable owner recovery needs a recipient key table. The stateless case
  // uses the normal transient Core model publication with the same source.
  if (ownerRecovery)
    runtimeConfiguration.encryptedRangeStore = encryptedRangeStore;
  runtimeConfiguration.fixedPlacementStrategy =
    std::make_shared<Spec194RecordingV4Placement>(placementCapture);
  auto runtime = Runtime::open(std::move(runtimeConfiguration));
#else
  auto runtime = Runtime::open(runtimeConfig(fixture));
#endif
  ndnsf::di::detail::RuntimeTestAccess::bindProviderFixture(
    runtime, environmentUser, earlyGrants, admission);
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  if (ownerRecovery)
    environmentUser->setEncryptedLargeDataRangeStore(encryptedRangeStore);
#endif
  auto prepared = prepareWithInProcessPump(runtime, *environment);
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  const auto repoStats = repoOwner.concreteProvider->stats();
  BOOST_CHECK_GT(repoStats.lookups, 0U);
  BOOST_CHECK_GT(repoStats.missIngests, 0U);
  if (ownerRecovery) {
    const auto encryptedRepoObjects = repoOwner.repo->list();
    BOOST_CHECK(std::any_of(encryptedRepoObjects.begin(), encryptedRepoObjects.end(),
      [] (const auto& manifest) {
        return manifest.objectType == "original-packet-set" && !manifest.publicationIdentity.empty();
      }));
  }
#endif
  const auto package = ndnsf::di::DiPreparedModelTestAccess::package(prepared);
  const auto model = package->catalog.model.descriptor;
  const auto candidates = package->catalog.cooperativeSplitter->enumerate(
    model, package->catalog.model.graph, NativeCandidateBudget{1, 1000, 1},
    ExtensionControl{std::chrono::steady_clock::time_point::max(), {}});
  BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
  const auto roles = candidates.front().executionPlan.roles;
  BOOST_REQUIRE(!roles.empty());
  const auto& providerRoleNames = profile.providerRoles;
  BOOST_REQUIRE_EQUAL(providerRoleNames.size(), roles.size());
  for (std::size_t i = 0; i < roles.size(); ++i) {
    ndn::Name expectedProviderRole;
    expectedProviderRole.append(roles[i]);
    BOOST_REQUIRE_EQUAL(providerRoleNames[i], expectedProviderRole.toUri());
  }

  const auto requesterKey = deterministicEd25519Key(0x41);
  const auto authorityKey = deterministicEd25519Key(0x51);
  const auto registration = nativeParseJson(package->registration->configurationJson);
  const auto protectionEpoch = registration.at("grant").at(
    "protection_epoch").get<std::string>();
  const auto authorityName = environment->profile().attributeAuthority.toUri();
  NativeGrantIssuerConfig issuerConfig;
  issuerConfig.authorityIdentity = authorityName;
  issuerConfig.requesterIdentity = requesterName;
  issuerConfig.protectionEpoch = protectionEpoch;
  issuerConfig.keyId = "di-served-provider-grant";
  issuerConfig.authorityPrivateKey = authorityKey;
  issuerConfig.requesterPublicKey = requesterKey;
  issuerConfig.allowedModelManifests = {package->catalog.model.modelManifestDigest};
  issuerConfig.publicationSources.emplace(
    package->catalog.model.modelManifestDigest,
    NativeGrantPublicationSource{
      package->catalog.model.descriptor.modelName,
      package->catalog.model.descriptor.contentDigest,
      package->catalog.model.canonicalSourceDigest,
      package->catalog.model.canonicalInitializerObjectDigest,
      nativePlanningDigest("fixture-profile")});
  for (std::size_t i = 0; i < providers.size(); ++i)
    issuerConfig.recipientPublicKeys.emplace(providers[i], deterministicEd25519Key(0x61 + i));
  issuerConfig.contentKey = [] (const auto&, const auto&) {
    return std::vector<std::uint8_t>(32, 0x77);
  };
  auto grantIssuer = std::make_shared<NativeArtifactGrantIssuer>(std::move(issuerConfig));
  auto publishedGrantWires = std::make_shared<std::map<ndn::Name, std::string>>();
  auto publishedGrantWiresMutex = std::make_shared<std::mutex>();
  auto grantPublications = std::make_shared<std::atomic<unsigned>>(0);
  NativeAuthenticatedGrantClient::Issue issue = [grantIssuer] (
    const NativeSignedGrantRequest& request, const std::string& publishedManifest,
    std::uint64_t expiresAtMs, const NativeGrantControl& control) {
    control.check();
    const auto nowMs = static_cast<std::uint64_t>(std::chrono::duration_cast<
      std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    auto grant = grantIssuer->issue(request, nowMs, expiresAtMs, publishedManifest);
    return grant;
  };
  NativeAuthenticatedGrantClient::Publish publish = [publishedGrantWires,
                                                       publishedGrantWiresMutex,
                                                       grantPublications] (
    const std::string& name, const std::string& wire, const NativeGrantControl& control) {
    control.check();
    {
      std::lock_guard<std::mutex> lock(*publishedGrantWiresMutex);
      (*publishedGrantWires)[ndn::Name(name)] = wire;
    }
    grantPublications->fetch_add(1, std::memory_order_relaxed);
    return name;
  };
  auto grants = std::make_shared<NativeAuthenticatedGrantClient>(
    requesterName, requesterKey, authorityName, rawPublicKey(authorityKey),
    protectionEpoch, std::move(issue), std::move(publish));

  const auto authorityIdentity = environment->keyChain().getPib().getIdentity(
    environment->profile().attributeAuthority);
  const auto authorityCertificate = authorityIdentity.getDefaultKey().getDefaultCertificate();
  auto runs = std::make_shared<std::atomic<unsigned>>(0);
  OnnxRuntimeSessionCache::Config sessionConfig;
  // Each non-terminal runner retains its session across both requests,
  // but the next output group requires a separately bound runner.
  sessionConfig.maxEntries = providerRoleWorkerCount + (full ? 0U : 1U);
  auto sessionCache = std::make_shared<OnnxRuntimeSessionCache>(sessionConfig);
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  NativeProviderHandlerConfig::RunnerPreparationFactory preparation;
#else
  auto preparation = makePreparedServedProviderPreparation();
#endif
  const auto credentialsRoot = fixture.root / "served-provider-protected-credentials";
  std::filesystem::create_directories(credentialsRoot / "trust");
  const auto authorityPem = publicKeyPem(authorityKey);
  {
    std::ofstream output(credentialsRoot / "authority.pub");
    output << authorityPem;
  }
  boost::property_tree::ptree registry;
  registry.put("schemaVersion", 1);
  registry.put("status", "CONFIGURED");
  auto& protectedPolicy = registry.put_child("artifactPolicyAuthority", {});
  protectedPolicy.put("publicKeyAlgorithm", "ed25519");
  protectedPolicy.put("signatureAlgorithm", "ed25519");
  protectedPolicy.put("grantSchema", "ndnsf-di-key-grant-v1");
  protectedPolicy.put("publicKeyPath", "authority.pub");
  protectedPolicy.put("publicKeySha256", nativePlanningDigest(authorityPem));
  protectedPolicy.put("authorityId", authorityName);
  protectedPolicy.put("keyId", authorityName + "/KEY/1");
  boost::property_tree::ptree acceptedFamilies, familyValue;
  // This fixture intentionally serves without --plan, so Provider::serve
  // applies its production fallback model family before installing the
  // default protected-grant factory.
  familyValue.put_value(nativeProtectedModelFamily("provider-runtime"));
  acceptedFamilies.push_back({"", familyValue});
  protectedPolicy.put_child("acceptedModelFamilies", acceptedFamilies);
  boost::property_tree::ptree epochs, epochValue;
  epochValue.put_value(protectionEpoch);
  epochs.push_back({"", epochValue});
  protectedPolicy.put_child("protectionEpochs", epochs);
  boost::property_tree::write_json(
    (credentialsRoot / "trust/trust-root-registry-v1.json").string(), registry);
  boost::property_tree::ptree recipientMap, recipientPath;
  for (std::size_t i = 0; i < providers.size(); ++i) {
    const auto path = credentialsRoot / ("recipient-" + std::to_string(i) + ".pem");
    writeEd25519PrivateKey(path, deterministicEd25519Key(0x61 + i));
    recipientPath.put_value(path.string());
    recipientMap.push_back({providers[i], recipientPath});
  }
  boost::property_tree::write_json(
    (credentialsRoot / "recipients.json").string(), recipientMap);
  ScopedEnvironmentValue authoritySetting(
    "SPEC181_GRANT_AUTHORITY_PUBLIC_KEY",
    (credentialsRoot / "trust/authority.pub").c_str());
  ScopedEnvironmentValue recipientSetting(
    "SPEC181_PROVIDER_RECIPIENT_KEY_MAP",
    (credentialsRoot / "recipients.json").c_str());
  auto exactGrantFetches = std::make_shared<std::atomic<unsigned>>(0);
  auto grantDataFetches = std::make_shared<std::atomic<unsigned>>(0);
  auto grantInterestSignals = std::make_shared<std::atomic<unsigned>>(0);
  auto grantFetchDispatches = std::make_shared<std::atomic<unsigned>>(0);
  auto ackHandlerInvocations = std::make_shared<std::atomic<unsigned>>(0);
  std::vector<ndn::signal::ScopedConnection> grantRelays;
  NativeProviderHandlerConfig::ProtectedGrantFetcher protectedGrantFetcherProbe;
  std::vector<Provider> actors;
  std::vector<ServiceDefinition> services;
  std::vector<ProviderRegistration> registrations;
  auto peerRuns = std::make_shared<std::atomic<unsigned>>(0);
  for (std::size_t i = 0; i < providers.size(); ++i) {
    const auto& providerName = providers[i];
    const auto offerKey = deterministicEd25519Key(0x31 + i);
    const auto offerKeyId = nativePlanningDigest(rawPublicKey(offerKey));
    const auto localRoles = split ? std::vector<std::string>{providerRoleNames[i]} :
                                    providerRoleNames;
    const auto localRuns = i == 0 ? runs : peerRuns;
    auto localCache = i == 0 ? sessionCache : std::make_shared<OnnxRuntimeSessionCache>(sessionConfig);
    const auto providerBootId = environment->provider(i).getProviderBootEpoch();
    NativeProviderOfferV3Config offerConfig;
    offerConfig.provider = providerName;
    offerConfig.service = serviceName;
    offerConfig.bootEpoch = staleBoot ? "previous-boot" : providerBootId;
    offerConfig.signerKeyId = offerKeyId;
    offerConfig.acceptedRoles = split ? std::vector<std::string>{roles[i]} : roles;
    offerConfig.backends = {"onnxruntime-cpu"};
    offerConfig.capabilities = {NATIVE_STEP_PLAN_CAPABILITY_V2};
    if (full) {
      offerConfig.acceptedRoles.clear();
      offerConfig.canProvision = true;
      offerConfig.capabilities.emplace_back(NATIVE_SELECTION_ROLE_PREPARATION_V1);
      offerConfig.capabilities.emplace_back(NATIVE_EXECUTION_LEASE_CAPABILITY);
    }
    offerConfig.hasModel = true;
    offerConfig.signDigest = [offerKey] (const std::string& value) {
      return signDigest(offerKey, value);
    };
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
    NativeProviderOfferV4Config offerV4Config;
    offerV4Config.provider = providerName;
    offerV4Config.service = serviceName;
    offerV4Config.bootEpoch = offerConfig.bootEpoch;
    offerV4Config.signerKeyId = offerKeyId;
    offerV4Config.signDigest = offerConfig.signDigest;
#endif
    const auto providerIdentity = environment->keyChain().getPib().getIdentity(
      environment->provider(i).getName());
    const auto providerCertificate = providerIdentity.getDefaultKey().getDefaultCertificate();
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
    const auto providerConfig = preparedProviderConfig(
      providerName, serviceName, localRoles,
      std::filesystem::absolute(fixture.root / ("served-provider-" + std::to_string(i))),
      providerRoleWorkerCount);
#else
    const auto providerConfig = preparedProviderConfig(providerName, serviceName, localRoles);
#endif
    // Publish the grant through the Provider's actual borrowed Face and make
    // the factory fetch it with an exact Interest.  Provider::startIo owns this
    // Face's io_context, so both the producer relay and expressInterest are
    // dispatched onto that owner instead of racing the handler worker.
    grantRelays.emplace_back(environment->providerFace(i).onSendInterest.connect(
      [environment, i, authorityCertificate, publishedGrantWires, publishedGrantWiresMutex, grantDataFetches,
       grantInterestSignals]
      (const ndn::Interest& interest) {
        std::string wire;
        {
          std::lock_guard<std::mutex> lock(*publishedGrantWiresMutex);
          const auto found = publishedGrantWires->find(interest.getName());
          if (found == publishedGrantWires->end())
            return;
          wire = found->second;
        }
        grantInterestSignals->fetch_add(1, std::memory_order_relaxed);
        ndn::Data data(interest.getName());
        data.setFreshnessPeriod(ndn::time::milliseconds(60'000));
        data.setContent(ndn::Buffer(wire.begin(), wire.end()));
        environment->keyChain().sign(data, ndn::security::signingByCertificate(
          authorityCertificate.getName()));
        grantDataFetches->fetch_add(1, std::memory_order_relaxed);
        boost::asio::post(environment->providerFace(i).getIoContext(),
          [environment, i, data = std::move(data)] {
            environment->providerFace(i).receive(data);
          });
      }));
    auto protectedGrantFetcher = [environment, i, exactGrantFetches, grantFetchDispatches,
                                  grantPublications, grantInterestSignals, grantDataFetches] (
      const std::string& name, int timeoutMs, const std::function<bool()>& cancelled) {
      struct FetchState
      {
        std::mutex mutex;
        std::condition_variable condition;
        bool done = false;
        bool received = false;
        std::string payload;
        ndn::PendingInterestHandle pending;
      };
      auto state = std::make_shared<FetchState>();
      auto* face = &environment->providerFace(i);
      const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(std::max(1, timeoutMs));
      grantFetchDispatches->fetch_add(1, std::memory_order_relaxed);
      boost::asio::post(face->getIoContext(), [state, face, name] {
        ndn::Interest interest{ndn::Name(name)};
        interest.setCanBePrefix(false);
        interest.setMustBeFresh(false);
        interest.setInterestLifetime(ndn::time::milliseconds(500));
        state->pending = face->expressInterest(interest,
          [state, name] (const ndn::Interest&, const ndn::Data& data) {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (data.getName() == ndn::Name(name) && data.getContent().value_size() <= 65536) {
              state->payload.assign(reinterpret_cast<const char*>(data.getContent().value()),
                                    data.getContent().value_size());
              state->received = true;
            }
            state->done = true;
            state->condition.notify_all();
          },
          [state] (const ndn::Interest&, const ndn::lp::Nack&) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->done = true;
            state->condition.notify_all();
          },
          [state] (const ndn::Interest&) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->done = true;
            state->condition.notify_all();
          });
      });
      std::unique_lock<std::mutex> lock(state->mutex);
      while (!state->done) {
        if (cancelled && cancelled()) {
          boost::asio::post(face->getIoContext(), [state] { state->pending.cancel(); });
          throw std::runtime_error("Di served Provider grant fetch cancelled");
        }
        if (state->condition.wait_until(lock, deadline) == std::cv_status::timeout)
          break;
      }
      if (!state->done || !state->received) {
        boost::asio::post(face->getIoContext(), [state] { state->pending.cancel(); });
        throw std::runtime_error(
          "Di served Provider exact grant Data fetch failed" +
          std::string(" publications=") + std::to_string(
            grantPublications->load(std::memory_order_relaxed)) +
          " dispatches=" + std::to_string(
            grantFetchDispatches->load(std::memory_order_relaxed)) +
          " exactInterests=" + std::to_string(
            grantInterestSignals->load(std::memory_order_relaxed)) +
          " data=" + std::to_string(
            grantDataFetches->load(std::memory_order_relaxed)));
      }
      exactGrantFetches->fetch_add(1, std::memory_order_relaxed);
      return state->payload;
    };
    // Provider::fromServiceProviderForTest takes ownership of the production
    // callback below. Keep a copy for the explicit missing-object probe so the
    // probe exercises the same Face-backed fetcher rather than a moved-from
    // lambda with empty captures.
    if (i == 0) protectedGrantFetcherProbe = protectedGrantFetcher;
    const auto recipientCert = ndn_service_framework::getRsaEncryptionCertificateOrThrow(
      environment->keyChain(), providerCertificate);
    const auto& certWire = recipientCert.wireEncode();
    const auto recipientWire = ndn_service_framework::selectionGatedHex(
      ndn::span<const uint8_t>(certWire.data(), certWire.size()));
    auto ackHandler =
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
      [offerConfig, offerV4Config, ackHandlerInvocations, recipientWire]
#else
      [offerConfig, ackHandlerInvocations, recipientWire]
#endif
      (const ndn_service_framework::RequestMessage& request) {
      ackHandlerInvocations->fetch_add(1, std::memory_order_relaxed);
      const auto payload = request.getPayload();
      if (request.isInvocationV3()) {
        const auto summary = parseNativeRequestOffer(std::string(payload.begin(), payload.end()));
        if (!summary || summary->contains("input_payload_b64") || summary->contains("input_reference") ||
            summary->contains("options_payload_b64") || !summary->contains("request_contract_digest"))
          throw std::runtime_error("unsafe participation descriptor");
      }
      const auto nowMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
      const auto issued = issueNativeProviderOfferV3(
        std::vector<std::uint8_t>(payload.begin(), payload.end()), offerConfig,
        nowMs, request.isInvocationV3() && request.hasRequestCapabilities() &&
          request.getRequestCapabilities().hasField(NATIVE_TENSOR_RECIPIENT_V1)
          ? recipientWire : std::string{});
      ndn_service_framework::ServiceProvider::AckDecision decision;
      if (!issued || !issued->status) {
        decision.message = issued ? issued->message : "DI_NATIVE_REQUEST_NOT_V3";
        return decision;
      }
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
      NativeProviderTelemetrySnapshot telemetry;
      telemetry.sampledAtMs = static_cast<std::int64_t>(nowMs);
      telemetry.sequence = 1;
      telemetry.capacity.workerCount = 1;
      telemetry.capacity.readyQueueCapacity = 1;
      const auto observation = issueNativeProviderOfferV4(
        std::vector<std::uint8_t>(payload.begin(), payload.end()), offerV4Config,
        telemetry, nowMs);
      if (!observation) {
        decision.message = "SPEC194_V4_OFFER_UNAVAILABLE";
        return decision;
      }
      decision.providerCapabilityFields[NATIVE_PROVIDER_OFFER_V4_FIELD] =
        observation->capabilityFieldValue;
      for (const auto& fallback : observation->fallbackCapabilityFieldValues) {
        decision.providerCapabilityFieldFallbacks.push_back({
          {NATIVE_PROVIDER_OFFER_V4_FIELD, fallback}});
      }
      decision.providerCapabilityFieldFallbacks.emplace_back();
#endif
      decision.status = true;
      decision.message = issued->message;
      decision.payload = ndn::Buffer(issued->payload.begin(), issued->payload.end());
      decision.pendingStateTtlMs = issued->pendingStateTtlMs;
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
      if (observation->pendingStateTtlMs != 0) {
        decision.pendingStateTtlMs = decision.pendingStateTtlMs == 0
          ? observation->pendingStateTtlMs
          : std::min(decision.pendingStateTtlMs,
                     observation->pendingStateTtlMs);
      }
#endif
      return decision;
    };
    auto facade = Provider::fromServiceProviderForTest(
      environment->providerFace(i), environment->provider(i), environment->keyChain(),
      providerCertificate, authorityCertificate, providerConfig,
      makeResidentServedProviderRunnerFactory(localCache, localRuns),
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
      {},
#else
      std::move(preparation),
#endif
      {}, std::move(ackHandler), std::move(protectedGrantFetcher));
    actors.push_back(std::move(facade));
    services.push_back({serviceName, full ? std::vector<std::string>{} : localRoles});
  }
  // Ingress installs filters and refreshes NAC on all borrowed Faces.
  // Finish that work before serve() hands each Face to its IO thread.
  environment->enableProductionIngressForTest();
  for (std::size_t i = 0; i < actors.size(); ++i) {
    registrations.push_back(actors[i].serve(services[i]));
    BOOST_REQUIRE(registrations.back().valid());
  }
  auto& facade = actors.front();
  auto& served = registrations.front();
  InProcessRuntimeBinding binding;
  binding.environment = environment;
  binding.user = environmentUser;
  binding.grants = grants;
  binding.admission = admission;
  ndnsf::di::detail::RuntimeTestAccess::bindProviderFixture(
    runtime, environmentUser, grants, admission);

  RequestOptions options;
  options.timeout = std::chrono::seconds(10);
  const auto requestResultTimeout = std::chrono::seconds(10);
  options.ackTimeout = std::chrono::seconds(5);
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  options.providerNames = providers;
  options.placement = runtime->placementStrategy(
    "spec194-recording-observation-aware-v4");
#endif
  if (full) {
    BOOST_CHECK_EXCEPTION(runtime->user().publishInput(prepared, {1}), DiError,
                          [] (const DiError& error) { return error.code() == "UNSUPPORTED_FEATURE"; });
    BOOST_CHECK_EQUAL(ackHandlerInvocations->load(), 0U);
  }
  auto handle = runtime->user().request(prepared,
    Input::inlineBytes(fixtureTensor("images", 1, 2, 3).payload), options);
  auto observation = startConversationResultObservation(handle, requestResultTimeout);
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  if (ownerRecovery || staleBoot) {
    pumpUntilConversationResultReady(*environment, observation, requestResultTimeout);
    BOOST_CHECK_EXCEPTION(observation->get(), DiError, [staleBoot] (const DiError& error) {
      if (staleBoot)
        return std::string(error.what()).find("DI_PROVIDER_BOOT_MISMATCH") != std::string::npos;
      return error.code() == "UNSUPPORTED_FEATURE" &&
             std::string(error.what()).find("model key distribution") != std::string::npos;
    });
    BOOST_CHECK_EQUAL(runs->load(), 0U);
    runtime->close();
    BOOST_REQUIRE(drainWithInProcessPump(binding, runtime, testDrainTimeout()));
    registrations.front().close();
    facade.stop();
    BOOST_CHECK(facade.drain(std::chrono::seconds(2)));
    return;
  }
  const auto result = [&] {
    try {
      pumpUntilConversationResultReady(*environment, observation, requestResultTimeout);
      return observation->get();
    }
    catch (const std::exception& error) {
      bool placementCalled = false;
      {
        std::lock_guard<std::mutex> lock(placementCapture->mutex);
        placementCalled = placementCapture->called;
      }
      const auto providerProgress = facade.counters();
      std::ostringstream progress;
      progress << "[SPEC194-PROGRESS-a1b2] result_wait_error=" << error.what()
               << " ack_handler_calls=" << ackHandlerInvocations->load(std::memory_order_relaxed)
               << " placement_called=" << placementCalled
               << " grant_fetch_dispatches=" << grantFetchDispatches->load(std::memory_order_relaxed)
               << " grant_data_fetches=" << grantDataFetches->load(std::memory_order_relaxed)
               << " exact_grant_fetches=" << exactGrantFetches->load(std::memory_order_relaxed)
               << " provider_source_fetches=" << providerProgress.sourceFetches
               << " provider_assemblies=" << providerProgress.assemblies
               << " provider_runners_created=" << providerProgress.runnersCreated
               << " runner_calls=" << runs->load(std::memory_order_relaxed);
      std::cerr << progress.str() << '\n';
      BOOST_TEST_MESSAGE(progress.str());
      throw;
    }
  }();
#else
  pumpUntilConversationResultReady(*environment, observation, requestResultTimeout);
  const auto result = observation->get();
#endif
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  // The fixture computes 2 * (images + bias) for these positive inputs.
  const auto expected = fixtureTensor("predictions", 4, 8, 12);
#else
  const auto expected = fixtureTensor("predictions", 1, 2, 3);
#endif
  BOOST_CHECK_EQUAL_COLLECTIONS(result.payload.begin(), result.payload.end(),
                                expected.payload.begin(), expected.payload.end());
  BOOST_CHECK_EQUAL(result.modelDigest, model.intentDigest());
  BOOST_CHECK(!result.planDigest.empty());
  BOOST_CHECK_EQUAL(runs->load(), providerRoleWorkerCount);
  BOOST_CHECK_EQUAL(peerRuns->load(), split ? 1U : 0U);
  BOOST_CHECK(exactGrantFetches->load(std::memory_order_relaxed) > 0U);
  BOOST_CHECK(grantDataFetches->load(std::memory_order_relaxed) > 0U);
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  {
    std::lock_guard<std::mutex> lock(placementCapture->mutex);
    BOOST_CHECK(placementCapture->called);
    BOOST_CHECK(!placementCapture->inputSnapshotDigest.empty());
    BOOST_CHECK_EQUAL(placementCapture->proposalSnapshotDigest,
                      placementCapture->inputSnapshotDigest);
    BOOST_CHECK_EQUAL(placementCapture->decisionSnapshotDigest,
                      placementCapture->inputSnapshotDigest);
    BOOST_CHECK(!placementCapture->decisionStatus.empty());
    BOOST_CHECK_EQUAL(placementCapture->proposalStrategy,
                      "spec194-recording-observation-aware-v4");
  }
#endif
  const auto firstRequestRunnerCalls = runs->load(std::memory_order_relaxed);
  if (full)
    options.maxInlineInputBytes = 1;
  auto secondHandle = runtime->user().request(prepared,
    Input::inlineBytes(fixtureTensor("images", 4, 5, 6).payload), options);
  auto secondObservation = startConversationResultObservation(
    secondHandle, requestResultTimeout);
  pumpUntilConversationResultReady(*environment, secondObservation, requestResultTimeout);
  const auto secondResult = secondObservation->get();
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  const auto secondExpected = fixtureTensor("predictions", 10, 14, 18);
#else
  const auto& secondExpected = expected;
#endif
  BOOST_CHECK_EQUAL_COLLECTIONS(secondResult.payload.begin(), secondResult.payload.end(),
                                secondExpected.payload.begin(), secondExpected.payload.end());
  BOOST_CHECK_EQUAL(secondResult.modelDigest, model.intentDigest());
  BOOST_CHECK(!secondResult.planDigest.empty());
  BOOST_CHECK_EQUAL(runs->load(std::memory_order_relaxed),
                    firstRequestRunnerCalls + providerRoleWorkerCount);
  BOOST_CHECK_EQUAL(peerRuns->load(), split ? 2U : 0U);
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  // T011 covers Provider's live-runner cache. The independent ONNX session
  // cache may be ineligible for this protected or profiled runner spec.
#else
  const auto residentCounters = sessionCache->counters();
  const auto warmRunnersCreated = facade.counters().runnersCreated;
  BOOST_CHECK_EQUAL(residentCounters.loads, roles.size());
  BOOST_CHECK_EQUAL(residentCounters.residentEntries, roles.size());
  BOOST_CHECK_EQUAL(warmRunnersCreated, residentCounters.loads + residentCounters.hits);
#endif
  if (full) {
    auto repeat = runtime->user().request(prepared,
      Input::inlineBytes(fixtureTensor("images", 1, 2, 3).payload), options);
    auto observed = startConversationResultObservation(repeat, requestResultTimeout);
    pumpUntilConversationResultReady(*environment, observed, requestResultTimeout);
    const auto replayed = observed->get();
    BOOST_CHECK(replayed.payload == expected.payload);
    BOOST_CHECK_EQUAL(runs->load(), 3U);
    const auto leases = served.executionLeaseCountersForTest();
    BOOST_CHECK_EQUAL(leases.prepared, 3U);
    BOOST_CHECK_EQUAL(leases.committed, 3U);
    BOOST_CHECK_EQUAL(leases.activated, 3U);
    BOOST_CHECK_EQUAL(leases.released, 3U);
    BOOST_CHECK_EQUAL(leases.activePrepared + leases.activeCommitted + leases.activeExecuting, 0U);

    // Cancel after the Provider reserves capacity, before Selection can activate it.
    // Keep pumping the same Faces so the pending PREPARE reply and ABORT both arrive.
    auto cancelled = runtime->user().request(prepared,
      Input::inlineBytes(fixtureTensor("images", 7, 8, 9).payload), options);
    const auto until = std::chrono::steady_clock::now() + requestResultTimeout;
    auto pumpUntilLease = [&](auto ready) {
      while (!ready(served.executionLeaseCountersForTest()) &&
             std::chrono::steady_clock::now() < until) {
        environment->pumpUntil([&] { return ready(served.executionLeaseCountersForTest()); });
      }
      return ready(served.executionLeaseCountersForTest());
    };
    BOOST_REQUIRE(pumpUntilLease([](const auto& counts) { return counts.activePrepared == 1; }));
    cancelled.cancel();
    BOOST_REQUIRE(pumpUntilLease([&](const auto& counts) {
      return counts.aborted == leases.aborted + 1;
    }));
    BOOST_CHECK(cancelled.status() == RequestStatus::Cancelled);
    const auto afterCancel = served.executionLeaseCountersForTest();
    BOOST_CHECK_EQUAL(afterCancel.activated, leases.activated);
    BOOST_CHECK_EQUAL(afterCancel.activePrepared + afterCancel.activeCommitted +
                      afterCancel.activeExecuting, 0U);
    BOOST_CHECK_EQUAL(runs->load(), 3U);
  }
  const auto callsBeforeRevocation = runs->load();
  const auto dataFetchesBeforeMissing = grantDataFetches->load(std::memory_order_relaxed);
  const auto exactFetchesBeforeMissing = exactGrantFetches->load(std::memory_order_relaxed);
  BOOST_CHECK_EXCEPTION(
    protectedGrantFetcherProbe("/spec185/missing-grant", 100, [] { return false; }),
    std::runtime_error,
    [] (const std::runtime_error& error) {
      return std::string(error.what()).find("exact grant Data fetch failed") !=
        std::string::npos;
    });
  BOOST_CHECK_EQUAL(grantDataFetches->load(std::memory_order_relaxed),
                    dataFetchesBeforeMissing);
  BOOST_CHECK_EQUAL(exactGrantFetches->load(std::memory_order_relaxed),
                    exactFetchesBeforeMissing);

  // The resident runner is deliberately hot before the controller status
  // advances.  Reusing its session must not bypass the dynamic identity
  // revocation gate on a later request.
  const auto now = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  const auto currentVersion = environment->user().getControllerVersion();
  const auto nextEpoch = currentVersion ? currentVersion->controllerEpoch + 1 : 2;
  ndn_service_framework::PolicyStatusData revokedStatus;
  revokedStatus.setServiceName(ndn::Name(serviceName));
  revokedStatus.setControllerVersion(ndn_service_framework::ControllerVersion{now, nextEpoch});
  revokedStatus.setValidity(now - 1000, now + 120000);
  revokedStatus.setPolicyDigest("sha256:" + std::string(64, '0'));
  revokedStatus.setControllerCertificate(authorityCertificate.getName());
  revokedStatus.setAbePublicParametersName(environment->attributeAuthorityPublicParametersName());
  revokedStatus.setAbePublicParametersDigest(environment->attributeAuthorityPublicParametersDigest());
  ndn_service_framework::RevocationTarget revokedUser;
  revokedUser.kind = ndn_service_framework::RevocationKind::IDENTITY;
  revokedUser.targetIdentity = ndn::Name(requesterName);
  revokedStatus.addRevocation(revokedUser);
  BOOST_REQUIRE(environment->user().installControllerStatus(revokedStatus));

  auto revokedHandle = runtime->user().request(prepared,
    Input::inlineBytes(fixtureTensor("images", 7, 8, 9).payload), options);
  auto revokedObservation = startConversationResultObservation(
    revokedHandle, std::chrono::seconds(5));
  pumpUntilConversationResultReady(*environment, revokedObservation,
                                   std::chrono::seconds(5));
  bool revokedFailed = false;
  try {
    (void)revokedObservation->get();
  }
  catch (const std::exception&) {
    revokedFailed = true;
  }
  BOOST_CHECK(revokedFailed);
  BOOST_CHECK(revokedHandle.status() == RequestStatus::Failed ||
              revokedHandle.status() == RequestStatus::Cancelled);
  BOOST_CHECK_EQUAL(runs->load(std::memory_order_relaxed), callsBeforeRevocation);
  if (full) {
    const auto failed = served.executionLeaseCountersForTest();
    BOOST_CHECK_EQUAL(failed.activated, 3U);
    BOOST_CHECK_EQUAL(failed.activePrepared + failed.activeCommitted + failed.activeExecuting, 0U);
  }
#if !defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  const auto afterRevokeCounters = sessionCache->counters();
  BOOST_CHECK_EQUAL(afterRevokeCounters.loads, residentCounters.loads);
  BOOST_CHECK_EQUAL(afterRevokeCounters.hits, residentCounters.hits);
  BOOST_CHECK_EQUAL(facade.counters().runnersCreated, warmRunnersCreated);
#endif

  bool userReadyAfterRevocation = false;
  environment->pumpUntilWithAttributeAuthority([&] {
    userReadyAfterRevocation = environment->user().isNacConsumerReadyForTest();
    return userReadyAfterRevocation;
  });
  BOOST_CHECK(userReadyAfterRevocation);
  const auto counters = facade.counters();
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  BOOST_CHECK_GT(counters.assemblies, 0U);
  BOOST_CHECK_GT(counters.sourceFetches, 0U);
#else
  BOOST_CHECK_GE(counters.assemblies, roles.size());
#endif
#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
  // The two intermediate output groups are request-scoped and must rebuild;
  // the terminal runner's fixed final-response binding remains reusable.
  const auto peerCounters = actors.back().counters();
  if (split) {
    BOOST_CHECK_GT(peerCounters.assemblies, 0U);
    BOOST_CHECK_GT(peerCounters.sourceFetches, 0U);
    BOOST_CHECK_EQUAL(peerRuns->load(), 2U);
  }
  BOOST_CHECK_EQUAL(counters.runnersCreated + (split ? peerCounters.runnersCreated : 0U),
                    2U * roles.size() - 1U);
#endif

  runtime->close();
  BOOST_REQUIRE(drainWithInProcessPump(binding, runtime, testDrainTimeout()));
  for (auto& registration : registrations) registration.close();
  for (auto& actor : actors) actor.stop();
  for (auto& actor : actors) BOOST_CHECK(actor.drain(std::chrono::seconds(2)));
}

#if defined(SPEC194_PLACEMENT_COMPOSITION_SELECTOR)
BOOST_AUTO_TEST_CASE(SingleRoleCpInvocationThroughServedProvider)
{
  runServedProvider(true);
}

BOOST_AUTO_TEST_CASE(InvocationV3RejectsStaleProviderBootBeforeExecution)
{
  runServedProvider(false, false, false, true);
}

BOOST_AUTO_TEST_CASE(InvocationV3RejectsOwnerRecoveryKeyDistribution)
{
  runServedProvider(false, false, true);
}

BOOST_AUTO_TEST_CASE(InvocationV3DeliversActivationAcrossServedProviders)
{
  runServedProvider(false, true);
}

BOOST_AUTO_TEST_CASE(FullPathV4PlacementCompletesThroughServedProvider)
#else
BOOST_AUTO_TEST_CASE(PreparedRequestCompletesThroughServedProvider)
#endif
{
  runServedProvider(false);
}

BOOST_AUTO_TEST_CASE(PreparedConversationCommitsTwoNativeTurns)
{
  // Conversation exercises the native Qwen generation contract, including
  // sealed state tensors.  Keep the ordinary streaming probes on the compact
  // YOLO fixture, but use the source-bound Qwen fixture for real turns.
  RuntimeFixture fixture(true, true);
  // Deliberately pin a stale model default. The native conversation boundary
  // must rebind it to each freshly allocated continuation generation identity
  // after defaults are merged, rather than rejecting or replaying the old ID.
  {
    NativeJson config;
    std::ifstream input(fixture.configPath);
    input >> config;
    config["request"]["generation_defaults"]["generationId"] = std::string(32, '0');
    config["conversation"]["turn"]["retention_duration_ms"] = 600000;
    // Every turn, including a pinned continuation, requires fresh signed NIC capacity.
    for (auto& role : config["catalog"]["splitter"]["resources_by_role"])
      role["nic_bytes_per_second"] = 1000U;
    std::ofstream output(fixture.configPath);
    output << nativeCanonicalJson(config);
  }
  ndn_service_framework::test::BootstrapProfile profile;
  profile.groupPrefix = ndn::Name("/group");
  profile.syncPrefix = ndn::Name("/ndnsf/spec185/t007/sync");
  profile.userIdentity = ndn::Name("/user");
  profile.providerIdentity = ndn::Name("/provider");
  profile.userNode = ndn::Name(profile.userIdentity).append("user");
  profile.providerNode = ndn::Name(profile.providerIdentity).append("provider");
  profile.attributeAuthority = ndn::Name("/aa");
  profile.serviceName = ndn::Name("/Inference");
  profile.deferBridgeDelivery = true;
  ndn_service_framework::test::NdnsfIntegrationEnvironment environment(profile);
  environment.bootstrap();
  const auto serviceName = environment.profile().serviceName.toUri();
  const auto requesterName = environment.user().getName().toUri();
  const auto providerName = environment.provider().getName().toUri();
  const auto offerKey = deterministicEd25519Key(0x71);
  const auto offerKeyId = nativePlanningDigest(rawPublicKey(offerKey));
  const auto candidatePolicyDigest = nativePlanningDigest(
    "di-t007-provider-policy");
  const auto policy = nativeCanonicalJson(NativeJson{
    {"schema", "spec180-provider-offer-trust-v1"},
    {"candidateId", "di-t007"}, {"candidateDigest", candidatePolicyDigest},
    {"trustSchema", "/spec185/t007/trust"},
    {"entries", NativeJson::array({NativeJson{
      {"provider", providerName}, {"service", serviceName},
      {"keyLocatorPrefix", environment.provider().getSigningKeyName().toUri()},
      {"signerKeyId", offerKeyId},
      {"certificateName", environment.provider().getSigningCertificateName().toUri()}}})}});
  auto admission = std::make_shared<NativeOfferAdmission>(
    policy, std::map<std::string, std::string>{{offerKeyId, publicKeyPem(offerKey)}},
    candidatePolicyDigest);
  const auto earlyRequesterKey = deterministicEd25519Key(0x81);
  const auto earlyAuthorityKey = deterministicEd25519Key(0x91);
  NativeAuthenticatedGrantClient::Issue earlyIssue = [] (
    const NativeSignedGrantRequest&, const std::string&, std::uint64_t,
    const NativeGrantControl& control) {
    control.check();
    return NativeKeyGrant{};
  };
  NativeAuthenticatedGrantClient::Publish earlyPublish = [] (
    const std::string& name, const std::string&, const NativeGrantControl& control) {
    control.check();
    return name;
  };
  auto earlyGrants = std::make_shared<NativeAuthenticatedGrantClient>(
    requesterName, earlyRequesterKey, "/aa", rawPublicKey(earlyAuthorityKey),
    "epoch-1", std::move(earlyIssue), std::move(earlyPublish));
  const auto controllerCertificatePath = (fixture.root / "controller.cert").string();
  ndn::io::save(environment.keyChain().getPib().getIdentity(profile.attributeAuthority)
                  .getDefaultKey().getDefaultCertificate(), controllerCertificatePath);
  ScopedEnvironmentValue controllerCertificateSetting(
    "NDNSF_CONTROLLER_CERT_FILE", controllerCertificatePath.c_str());
  {
    NativeJson config;
    std::ifstream input(fixture.configPath);
    input >> config;
    // Reuse the actual environment's fixed certificate anchors, never trust-any.
    config["core"]["trust_schema_file"] = environment.profile().trustSchemaPath;
    std::ofstream output(fixture.configPath);
    output << nativeCanonicalJson(config);
  }
  auto environmentUser = std::shared_ptr<ndn_service_framework::ServiceUser>(
    &environment.user(), [] (ndn_service_framework::ServiceUser*) {});
  auto runtime = Runtime::open(runtimeConfig(fixture));
  ndnsf::di::detail::RuntimeTestAccess::bindProviderFixture(
    runtime, environmentUser, earlyGrants, admission);
  auto prepared = prepareWithInProcessPump(runtime, environment);
  const auto package = ndnsf::di::DiPreparedModelTestAccess::package(prepared);
  const auto model = package->catalog.model.descriptor;
  const auto candidates = package->catalog.cooperativeSplitter->enumerate(
    model, package->catalog.model.graph, NativeCandidateBudget{1, 1000, 1},
    ExtensionControl{std::chrono::steady_clock::time_point::max(), {}});
  BOOST_REQUIRE_EQUAL(candidates.size(), 1U);
  const auto roles = candidates.front().executionPlan.roles;
  BOOST_REQUIRE(!roles.empty());
  const auto terminalRole = candidates.front().resultEgressRole;
  BOOST_REQUIRE(!terminalRole.empty());

  NativeProviderOfferV3Config offerConfig;
  offerConfig.provider = providerName;
  offerConfig.service = serviceName;
  offerConfig.bootEpoch = providerName + ":" + environment.provider().getProviderBootEpoch();
  offerConfig.signerKeyId = offerKeyId;
  offerConfig.acceptedRoles = roles;
  offerConfig.backends = {"onnxruntime-cpu"};
  offerConfig.hasModel = true;
  offerConfig.signDigest = [offerKey] (const std::string& value) {
    return signDigest(offerKey, value);
  };
  const auto requesterKey = deterministicEd25519Key(0x81);
  const auto authorityKey = deterministicEd25519Key(0x91);
  const auto recipientKey = deterministicEd25519Key(0xa1);
  const auto registration = nativeParseJson(package->registration->configurationJson);
  const auto protectionEpoch = registration.at("grant").at("protection_epoch").get<std::string>();
  const auto policyDigest = registration.at("request").at("security_policy_digest").get<std::string>();
  NativeGrantIssuerConfig issuerConfig;
  issuerConfig.authorityIdentity = "/aa";
  issuerConfig.requesterIdentity = requesterName;
  issuerConfig.protectionEpoch = protectionEpoch;
  issuerConfig.keyId = "di-t007-grant-key";
  issuerConfig.authorityPrivateKey = authorityKey;
  issuerConfig.requesterPublicKey = requesterKey;
  issuerConfig.allowedModelManifests = {package->catalog.model.modelManifestDigest};
  issuerConfig.publicationSources.emplace(package->catalog.model.modelManifestDigest,
    NativeGrantPublicationSource{
      package->catalog.model.descriptor.modelName,
      package->catalog.model.descriptor.contentDigest,
      package->catalog.model.canonicalSourceDigest,
      package->catalog.model.canonicalInitializerObjectDigest,
      nativePlanningDigest("fixture-profile")});
  issuerConfig.recipientPublicKeys = {{providerName, recipientKey}};
  issuerConfig.contentKey = [] (const auto&, const auto&) {
    return std::vector<std::uint8_t>(32, 0x77);
  };
  auto grantIssuer = std::make_shared<NativeArtifactGrantIssuer>(std::move(issuerConfig));
  NativeAuthenticatedGrantClient::Issue issue = [grantIssuer] (
    const NativeSignedGrantRequest& request, const std::string& publishedManifest,
    std::uint64_t expiresAtMs, const NativeGrantControl& control) {
    control.check();
    const auto nowMs = static_cast<std::uint64_t>(std::chrono::duration_cast<
      std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    return grantIssuer->issue(request, nowMs, expiresAtMs, publishedManifest);
  };
  NativeAuthenticatedGrantClient::Publish publish = [] (
    const std::string& name, const std::string&, const NativeGrantControl& control) {
    control.check();
    return name;
  };
  auto grants = std::make_shared<NativeAuthenticatedGrantClient>(
    requesterName, requesterKey, "/aa", rawPublicKey(authorityKey),
    protectionEpoch, std::move(issue), std::move(publish));

  auto ackCount = std::make_shared<std::atomic<unsigned>>(0);
  auto completedTurns = std::make_shared<std::atomic<unsigned>>(0);
  std::promise<void> allowSecondToken;
  const auto secondTokenAllowed = allowSecondToken.get_future().share();
  environment.provider().addCollaborationHandler(
    ndn::Name(serviceName),
    [offerConfig, ackCount] (const ndn_service_framework::RequestMessage& request) {
      const auto sequence = ackCount->fetch_add(1, std::memory_order_relaxed) + 1;
      const auto payload = request.getPayload();
      const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
      const std::vector<std::uint8_t> wire(payload.begin(), payload.end());
      const auto issued = issueNativeProviderOfferV3(wire, offerConfig, now);
      ndn_service_framework::ServiceProvider::AckDecision decision;
      if (!issued || !issued->status) {
        decision.message = issued ? issued->message : "DI_NATIVE_REQUEST_NOT_V3";
        return decision;
      }
      NativeProviderOfferV4Config config;
      config.provider = offerConfig.provider;
      config.service = offerConfig.service;
      config.bootEpoch = offerConfig.bootEpoch;
      config.signerKeyId = offerConfig.signerKeyId;
      config.signDigest = offerConfig.signDigest;
      NativeProviderTelemetrySnapshot telemetry;
      telemetry.sequence = sequence;
      telemetry.sampledAtMs = now;
      telemetry.capacity.workerCount = 1;
      telemetry.capacity.readyQueueCapacity = 1;
      auto& resources = telemetry.resources;
      resources.status = ResourceProbeStatus::Measured;
      resources.source = "conversation-fixture";
      resources.providerName = config.provider;
      resources.providerBootId = config.bootEpoch;
      resources.sequence = sequence;
      resources.measuredAtMs = now;
      resources.hostTotalMemoryBytes = resources.hostAvailableMemoryBytes = 64U << 20;
      resources.limits.nicBytesPerSecond = 1000;
      resources.networkInterface = ProviderResourceSnapshot::NetworkInterface{"eth0", 2, 1000};
      const auto observation = issueNativeProviderOfferV4(wire, config, telemetry, now);
      if (!observation)
        return decision;
      decision.providerCapabilityFields[NATIVE_PROVIDER_OFFER_V4_FIELD] =
        observation->capabilityFieldValue;
      decision.status = true;
      decision.message = issued->message;
      decision.payload = ndn::Buffer(issued->payload.begin(), issued->payload.end());
      decision.pendingStateTtlMs = issued->pendingStateTtlMs;
      return decision;
    },
    [model, serviceName, providerName, policyDigest, terminalRole, completedTurns,
     secondTokenAllowed] (
      ndn_service_framework::ServiceProvider::CollaborationContext& context,
      const ndn_service_framework::RequestMessage&) {
      try {
        const auto assignment = context.assignment().assignmentPayload;
        const std::string assignmentText(assignment.begin(), assignment.end());
        std::istringstream input(assignmentText);
        const auto projection = [&] {
          const auto header = nativeParseJson(assignmentText);
          const auto schema = header.value("schema", std::string{});
          const auto version = schema == "ndnsf-di-selection-invocation-v1" ? 1 :
            schema == "ndnsf-di-selection-invocation-v2" ? 2 :
            schema == "ndnsf-di-selection-invocation-v3" ? 3 : 0;
          if (version == 0)
            return nativeSelectionProjectionV3FromJson(input, context.role());
          validateNativeSelectionInvocationBindingShapeV1(header);
          const auto reference = header.at("fixed_role_ref").get<std::string>();
          if (!header.at("schema_version").is_number_integer() ||
              header.at("schema_version") != NativeJson(version) ||
              header.at("provider") != context.localProvider().toUri() ||
              header.at("request_id") != context.sessionId() ||
              header.at("execution_role") != NativeJson{{"role_id", context.role()}} ||
              !header.at("attempt").is_number_unsigned() ||
              header.at("attempt").get<std::uint64_t>() == 0 ||
              !header.at("deadline_ms").is_number_unsigned() ||
              reference.size() != 71 || reference.compare(0, 7, "sha256:") != 0 ||
              !std::all_of(reference.begin() + 7, reference.end(), [] (char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
              }) ||
              header.contains("roles") || header.contains("assembly") ||
              header.contains("assembly_same_as_role"))
            throw std::runtime_error("Di fixed invocation ingress differs");
          const auto steadyNow = std::chrono::steady_clock::now();
          const auto epochNow = static_cast<std::uint64_t>(std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
          const auto expiry = header.at("deadline_ms").get<std::uint64_t>();
          if (expiry <= epochNow || context.assignment().workDeadline <= steadyNow)
            throw std::runtime_error("Di fixed invocation expired");
          const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            context.assignment().workDeadline - steadyNow).count();
          const auto deadline = std::min(steadyNow + std::chrono::milliseconds(
            std::min(expiry - epochNow, static_cast<std::uint64_t>(remaining))),
            steadyNow + context.streamRemainingDeadline());
          const auto& source = header.at("fixed_role_source");
          if (!source.at("plaintext_size").is_number_unsigned())
            throw std::runtime_error("Di fixed source size is invalid");
          const auto bytes = source.at("plaintext_size").get<std::uint64_t>();
          if (bytes == 0 || bytes > (4U << 20))
            throw std::runtime_error("Di fixed source exceeds bound");
          const auto name = source.at("data_name").get<std::string>();
          const auto digest = source.at("plaintext_digest").get<std::string>();
          nativeValidateFixedRoleSourceProducer({name, digest, bytes, {}},
            context.requesterName().toUri(), context.role());
          const auto data = context.fetchEncryptedLargeDataCurrent(ndn::Name(name), deadline);
          if (!data || data->size() != bytes ||
              nativePlanningDigest(data->data(), data->size()) != digest)
            throw std::runtime_error("Di fixed source commitment differs");
          std::istringstream fixedInput(std::string(data->begin(), data->end()));
          const auto fixed = nativeFixedRoleAssignmentV1FromJson(fixedInput);
          if (fixed->digest() != reference ||
              fixed->provider() != context.localProvider().toUri() ||
              fixed->roleOwner()->selectedRole != context.role())
            throw std::runtime_error("Di fixed source owner differs");
          return nativeSelectionInvocationV1FromJson(input, context.role(), *fixed);
        }();
        if (!context.isStreamed() || !projection.conversationTurnBinding)
          throw std::runtime_error("Di T007 conversation stream projection missing");
        BOOST_CHECK_EQUAL(projection.selectedRoleContract().nicBytesPerSecond, 1000U);
        const auto binding = *projection.conversationTurnBinding;
        if (binding.parentContextEpoch == 1)
          BOOST_CHECK_EQUAL(projection.deadlineMs + 1, binding.retentionDeadlineMs);
        const bool terminal = context.role() == terminalRole;
        const auto publishToken = [&context, &projection] (std::int64_t token,
                                                            std::uint64_t epoch,
                                                            const std::string& prefix,
                                                            const std::string& delta,
                                                            const std::string& hint) {
          const auto wire = nativeCanonicalJson(NativeJson{
            {"schema", "GenerationTokenEventV1"}, {"tokenId", token},
            {"tokenEpoch", epoch}, {"acceptedPrefixDigest", nativePlanningDigest(prefix)},
            {"textDelta", delta}, {"finishHint", hint},
            {"generationId", projection.generationContract.generationId},
            {"samplingDigest", projection.generationContract.samplingDigest}});
          if (!context.publishStreamEvent(ndn::Buffer(wire.begin(), wire.end())))
            throw std::runtime_error("Di T007 token publication failed");
        };
        const bool append = binding.parentContextEpoch != 0;
        const auto nextToken = static_cast<std::int64_t>(binding.parentContextEpoch + 2);
        std::vector<std::uint8_t> finalPayload;
        if (terminal) {
          if (append) {
            const auto token = std::to_string(nextToken);
            publishToken(nextToken, 1, token, "c", "EOS");
          }
          else {
            publishToken(1, 1, "1", "a", "NONE");
            if (secondTokenAllowed.wait_for(std::chrono::seconds(20)) !=
                std::future_status::ready)
              throw std::runtime_error("Di T007 progress observation timed out");
            publishToken(2, 2, "1,2", "b", "EOS");
          }
          const auto final = nativeCanonicalJson(NativeJson{
            {"schema", "NDNSF-DI-FINAL-V1"},
            {"tokenIds", append ? NativeJson::array({nextToken}) : NativeJson::array({1, 2})},
            {"text", append ? "c" : "ab"}, {"finishHint", "EOS"},
            {"finishReason", "eos"},
            {"generationId", projection.generationContract.generationId}});
          finalPayload.assign(final.begin(), final.end());
        }
        ProviderConversationStateReceiptV1 receipt;
        receipt.conversationId = binding.conversationId;
        receipt.parentContextEpoch = binding.parentContextEpoch;
        receipt.successorContextEpoch = binding.successorContextEpoch;
        receipt.originRequestId = context.sessionId();
        receipt.originGenerationId = projection.generationContract.generationId;
        receipt.serviceName = binding.serviceName;
        receipt.requesterIdentity = context.requesterName().toUri();
        receipt.securityDomainDigest = policyDigest;
        receipt.modelDigest = model.intentDigest();
        receipt.graphSemanticDigest = model.semanticsDigest;
        receipt.adapterDigest = model.adapter.descriptorDigest();
        receipt.roleName = context.role();
        receipt.roleSplitDigest = projection.selectedRoleContract().recipeDigest;
        receipt.layoutDigest = projection.selectedRoleContract().artifactProfileDigest;
        receipt.planRoleMapDigest = binding.planRoleMapDigest;
        receipt.providerIdentity = context.localProvider().toUri();
        receipt.providerBootId = providerName + "-boot";
        receipt.cacheEpoch = binding.successorContextEpoch;
        // The fixture adapter derives one canonical token per inline input
        // byte. Include those adapter-owned prompt tokens before the
        // deterministic streamed output in the committed successor prefix.
        std::vector<std::int64_t> fullTokens;
        if (!append)
          fullTokens = {1, 2, 3, 1, 2};
        else if (binding.parentContextEpoch == 1)
          fullTokens = {1, 2, 3, 1, 2, 4, 5, 6, 3};
        else
          fullTokens = {1, 2, 3, 1, 2, 4, 5, 6, 3, 7, 8, 9, 4};
        receipt.prefixDigest = nativeConversationPrefixDigest(fullTokens);
        receipt.prefixTokenCount = static_cast<std::uint32_t>(fullTokens.size());
        receipt.positionDigest = nativePlanningDigest("di-t007-position");
        receipt.stateSchemaDigest = nativePlanningDigest("di-t007-state-schema");
        receipt.stateComponentDigests = {nativePlanningDigest("di-t007-state")};
        receipt.expiresAtMs = binding.retentionDeadlineMs;
        receipt.validate();
        const auto receiptJson = receipt.toJson();
        context.publish("ndnsf-di-conversation-state-v1",
                        ndn::Name("/ndnsf-di/conversation/receipt").append(ndn::Name(context.role())),
                        ndn::Buffer(receiptJson.begin(), receiptJson.end()));
        const auto controlTopic = ndn::Name("/ndnsf-di/conversation/control");
        const auto commitTopic = ndn::Name("/ndnsf-di/conversation/commit");
        std::size_t controlsRead = 0;
        bool committed = false;
        for (int rounds = 0; rounds < 30; ++rounds) {
          const auto controls = context.waitFor("ndnsf-di-conversation-state-v1",
                                                controlTopic, controlsRead + 1, 1000);
          for (; controlsRead < controls.size(); ++controlsRead) {
            const auto& controlData = controls[controlsRead];
            if (controlData.producer != context.requesterName() ||
                controlData.producerRole != "user-control-v1") continue;
            const auto control = nativeParseJson(std::string(
              controlData.payload.begin(), controlData.payload.end()));
            if (control.value("conversationId", std::string{}) != binding.conversationId ||
                control.value("successorContextEpoch", std::uint64_t{0}) != binding.successorContextEpoch ||
                control.value("roleName", std::string{}) != context.role()) continue;
            const auto action = control.value("action", std::string{});
            if (action == "ROLLBACK") return;
            if (action == "FINALIZE" && committed) {
              if (terminal) {
                if (!context.finishStream(ndn::Buffer(finalPayload.begin(), finalPayload.end()),
                    ndn_service_framework::StreamFinishReason::ApplicationComplete))
                  throw std::runtime_error("Di T007 final publication failed");
                completedTurns->fetch_add(1, std::memory_order_relaxed);
              }
              else if (!context.completeRole()) {
                throw std::runtime_error("Di T007 non-terminal role completion failed");
              }
              return;
            }
            if (action != "COMMIT") continue;
            const auto ack = nativeCanonicalJson(NativeJson{
              {"schema", "ndnsf-di-provider-conversation-commit-ack-v1"},
              {"requestId", context.sessionId()}, {"attemptEpoch", projection.attempt},
              {"generationId", projection.generationContract.generationId},
              {"planDigest", projection.planDigest}, {"conversationId", binding.conversationId},
              {"parentContextEpoch", binding.parentContextEpoch},
              {"successorContextEpoch", binding.successorContextEpoch},
              {"serviceName", binding.serviceName}, {"planRoleMapDigest", binding.planRoleMapDigest},
              {"roleName", context.role()}, {"receiptDigest", receipt.computedDigest()},
              {"checkpointDigest", control.value("checkpointDigest", std::string{})},
              {"providerIdentity", context.localProvider().toUri()},
              {"providerBootId", providerName + "-boot"}, {"cacheEpoch", receipt.cacheEpoch},
              {"committed", true}});
            context.publish("ndnsf-di-conversation-state-v1", commitTopic,
                            ndn::Buffer(ack.begin(), ack.end()));
            committed = true;
          }
        }
        throw std::runtime_error("Di T007 conversation control timeout");
      }
      catch (const std::exception& error) {
        context.fail(std::string("Di T007 handler failure: ") + error.what());
      }
    });
  environment.enableProductionIngressForTest();
  environment.provider().markHybridResponseKeyWrappedForTest(serviceName);
  const auto ackKey = environment.provider().prepareHybridSendKeyForTest(serviceName, "ACK");
  const auto responseKey = environment.provider().prepareHybridSendKeyForTest(serviceName, "RESPONSE");
  environment.user().cacheHybridReceiveKeyForTest(ackKey.keyId, ackKey.epochId, ackKey.key);
  environment.user().cacheHybridReceiveKeyForTest(responseKey.keyId, responseKey.epochId, responseKey.key);
  const auto selectionKey = environment.user().prepareHybridSendKeyForTest(serviceName, "SELECTION");
  environment.provider().cacheHybridReceiveKeyForTest(selectionKey.keyId, selectionKey.epochId, selectionKey.key);
  ndnsf::di::detail::RuntimeTestAccess::bindProviderFixture(runtime, environmentUser, grants, admission);

  for (const auto& invalid : NativeJson::array({nullptr, true, false, 0, -1, 1.5,
                                               "600000", 3600001})) {
    const auto corrupted = ndnsf::di::DiPreparedModelTestAccess::withConversationTurn(
      prepared, NativeJson{{"retention_duration_ms", invalid}});
    BOOST_CHECK_EXCEPTION(runtime->user().openConversation(corrupted), DiError,
      [] (const DiError& error) { return error.code() == "INVALID_RUNTIME_CONFIGURATION"; });
  }
  const auto conflicting = ndnsf::di::DiPreparedModelTestAccess::withConversationTurn(
    prepared, NativeJson{{"retention_duration_ms", 600000}, {"retention_deadline_ms", 1}});
  BOOST_CHECK_EXCEPTION(runtime->user().openConversation(conflicting), DiError,
    [] (const DiError& error) { return error.code() == "INVALID_RUNTIME_CONFIGURATION"; });
  const auto expired = ndnsf::di::DiPreparedModelTestAccess::withConversationTurn(
    prepared, NativeJson{{"retention_deadline_ms", 1}});
  BOOST_CHECK_EXCEPTION(runtime->user().openConversation(expired), DiError,
    [] (const DiError& error) { return error.code() == "CONVERSATION_RETENTION_EXPIRED"; });
  const auto clockMs = [] {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  };
  const auto beforeOpen = clockMs();
  auto conversation = runtime->user().openConversation(prepared);
  const auto afterOpen = clockMs();
  RequestOptions options;
  // The three-turn recovery path includes a fresh authenticated preparation
  // and state promotion.  Keep a bounded margin between the request deadline
  // and each blocking observation so normal VM scheduling cannot turn a valid
  // turn into an observation-timeout failure.
  // The authenticated three-turn path is sensitive to VM scheduling in both
  // normal and instrumented builds.  Keep one explicit bounded contract so a
  // valid turn is not made dependent on compiler-specific sanitizer macros.
  constexpr auto conversationTimeout = std::chrono::seconds(180);
  constexpr auto conversationResultWait = std::chrono::seconds(120);
  options.providerNames = {providerName};
  options.timeout = conversationTimeout;
  options.ackTimeout = std::chrono::seconds(3);
  options.generation = GenerationOptions{8};
  BOOST_CHECK_EXCEPTION(conversation.checkpoint(), DiError,
                        [] (const DiError& error) {
                          return error.code() == "CHECKPOINT_NOT_READY";
                        });
  // Occupy the native operation worker in a public completion callback. The
  // callback is deliberately unrelated to the Conversation, so this test
  // does not add a production test seam or alter the installed API.
  DelayedConversationCompletion failureCompletion;
  NativeJson blockerConfig;
  {
    std::ifstream input(fixture.configPath);
    input >> blockerConfig;
  }
  auto blockerDefaultsJson = blockerConfig.at("request").at("generation_defaults");
  blockerDefaultsJson.erase("generationId");
  blockerDefaultsJson.erase("generation_id");
  const auto blockerDefaults = nativeCanonicalJson(blockerDefaultsJson);
  RequestOptions blockerOptions = options;
  blockerOptions.generation.reset();
  const std::vector<std::uint8_t> blockerApplicationOptions(
    blockerDefaults.begin(), blockerDefaults.end());
  auto blocker = runtime->user().request(prepared,
    Input::inlineBytes({0x0a, 0x0b, 0x0c}, blockerApplicationOptions), blockerOptions);
  auto blockerCompletion = blocker.onCompletion(failureCompletion.callback());
  blocker.cancel();
  BOOST_REQUIRE(failureCompletion.wait(std::chrono::seconds(5)));

  // Cancelled turns must release admission before the Conversation's
  // asynchronous completion observer runs. Submit the replacement while the
  // failed result is already visible and the observer worker is still gated.
  auto failed = conversation.request(Input::inlineBytes({0x09, 0x09, 0x09}), options);
  failed.cancel();
  BOOST_CHECK_EXCEPTION(failed.result(std::chrono::milliseconds(0)), DiError,
                        [] (const DiError& error) {
                          return error.code() == "CANCELLED";
                        });

  // The retry is submitted before the failed turn's delayed observer is
  // released. The native terminal hook must make this request admissible.
  RequestHandle first;
  try {
    first = conversation.request(Input::inlineBytes({0x01, 0x02, 0x03}), options);
  }
  catch (...) {
    failureCompletion.release();
    throw;
  }
  failureCompletion.release();
  // The first request cannot complete before the test pumps the borrowed Face.
  // Keep the active-turn negative case in a small helper frame so the
  // sanitizer observes the production exception boundary without coupling it
  // to this integration test's large stack frame.
  BOOST_CHECK(conversationRejectsBusyTurn(conversation, options));
  const auto initialProgress = first.progress();
  BOOST_REQUIRE(initialProgress.total);
  BOOST_CHECK_EQUAL(*initialProgress.total, 8U);
  BOOST_REQUIRE(initialProgress.completed);
  BOOST_CHECK_EQUAL(*initialProgress.completed, 0U);
  RequestProgress liveProgress;
  const auto liveDeadline = std::chrono::steady_clock::now() + conversationResultWait;
  const auto observedExecution = [&] {
    liveProgress = first.progress();
    return liveProgress.phase == RequestPhase::EXECUTING ||
           first.status() != RequestStatus::Pending;
  };
  while (std::chrono::steady_clock::now() < liveDeadline && !observedExecution())
    environment.pumpUntil(observedExecution);
  allowSecondToken.set_value();
  BOOST_CHECK(liveProgress.phase == RequestPhase::EXECUTING);
  BOOST_REQUIRE(liveProgress.completed);
  BOOST_CHECK_EQUAL(*liveProgress.completed, 1U);
  pumpUntilRequestTerminal(environment, first, conversationTimeout);
  Result firstResult;
  firstResult = first.result(std::chrono::milliseconds(0));
  BOOST_CHECK(!firstResult.payload.empty());
  const auto firstProgress = first.progress();
  const auto firstOutput = nativeParseJson(
    std::string(firstResult.payload.begin(), firstResult.payload.end()));
  BOOST_CHECK(firstProgress.phase == RequestPhase::SUCCEEDED);
  BOOST_REQUIRE(firstProgress.completed);
  BOOST_CHECK_EQUAL(*firstProgress.completed, firstOutput.at("tokenIds").size());
  BOOST_CHECK_GE(*firstProgress.completed, *liveProgress.completed);
  BOOST_CHECK(firstProgress.failureCode.empty());
  // A successful result is already visible to the caller here. Submit the
  // next turn immediately, before any explicit Face pump, and let the normal
  // two-turn path below verify that it commits and remains usable.
  auto appendOptions = options;
  appendOptions.timeout = std::chrono::seconds(620);
  auto insufficient = appendOptions;
  insufficient.ackTimeout = std::chrono::seconds(610);
  BOOST_CHECK_EXCEPTION(conversation.request(Input::inlineBytes({0x04, 0x05, 0x06}), insufficient),
    DiError, [] (const DiError& error) {
      return error.code() == "CONVERSATION_RETENTION_SHORTER_THAN_ACK";
    });
  auto second = conversation.request(Input::inlineBytes({0x04, 0x05, 0x06}), appendOptions);
  auto checkpoint = conversation.checkpoint();
  const auto checkpointBytes = checkpoint.bytes();
  const auto firstExpiry = nativeParseJson(std::string(checkpointBytes.begin(), checkpointBytes.end()))
                             .at("expiresAtMs").get<std::uint64_t>();
  BOOST_CHECK_GE(firstExpiry, beforeOpen + 600000);
  BOOST_CHECK_LE(firstExpiry, afterOpen + 600000);
  BOOST_REQUIRE(!checkpointBytes.empty());
  BOOST_CHECK_EQUAL(completedTurns->load(std::memory_order_relaxed), 1U);
  const auto exportPath = fixture.root / "checkpoint.json";
  conversation.exportCheckpoint(exportPath);
  {
    std::ifstream exported(exportPath, std::ios::binary);
    const std::string exportedWire((std::istreambuf_iterator<char>(exported)),
                                   std::istreambuf_iterator<char>());
    BOOST_CHECK_EQUAL(exportedWire,
                      std::string(checkpointBytes.begin(), checkpointBytes.end()));
  }
  const auto exportedCheckpoint = [&] {
    std::ifstream input(exportPath, std::ios::binary);
    const std::string wire((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    return ConversationCheckpoint::fromBytes(
      std::vector<std::uint8_t>(wire.begin(), wire.end()));
  }();
  BOOST_CHECK(exportedCheckpoint.bytes() == checkpointBytes);

  auto secondObservation = startConversationResultObservation(second, conversationResultWait);
  pumpUntilConversationResultReady(environment, secondObservation, conversationTimeout);
  const auto secondResult = secondObservation->get();
  BOOST_CHECK(!secondResult.payload.empty());
  BOOST_CHECK_EQUAL(completedTurns->load(std::memory_order_relaxed), 2U);
  BOOST_CHECK(ackCount->load(std::memory_order_relaxed) >= 2U);
  const auto secondCheckpoint = conversation.checkpoint();
  const auto secondCheckpointBytes = secondCheckpoint.bytes();
  BOOST_CHECK_EQUAL(nativeParseJson(std::string(secondCheckpointBytes.begin(), secondCheckpointBytes.end()))
                      .at("expiresAtMs").get<std::uint64_t>(), firstExpiry);
  const auto recoveryExportPath = fixture.root / "recovery-checkpoint.json";
  conversation.exportCheckpoint(recoveryExportPath);
  const auto failedExportPath = fixture.root / "failed-checkpoint.json";
  {
    std::ofstream old(failedExportPath, std::ios::binary);
    old << "old-checkpoint";
  }
  const auto symlinkPath = fixture.root / "failed-checkpoint-link.json";
  std::error_code symlinkError;
  std::filesystem::create_symlink(failedExportPath, symlinkPath, symlinkError);
  BOOST_REQUIRE(!symlinkError);
  BOOST_CHECK_EXCEPTION(conversation.exportCheckpoint(symlinkPath), DiError,
                        [] (const DiError& error) {
                          return error.code() == "CHECKPOINT_EXPORT_FAILED" &&
                                 error.boundary() == "export";
                        });
  {
    std::ifstream old(failedExportPath, std::ios::binary);
    const std::string oldWire((std::istreambuf_iterator<char>(old)),
                              std::istreambuf_iterator<char>());
    BOOST_CHECK_EQUAL(oldWire, "old-checkpoint");
  }

  ConversationOptions restoredOptions;
  std::ifstream recoveryInput(recoveryExportPath, std::ios::binary);
  const std::string recoveryWire((std::istreambuf_iterator<char>(recoveryInput)),
                                 std::istreambuf_iterator<char>());
  const auto recoveredCheckpoint = ConversationCheckpoint::fromBytes(
    std::vector<std::uint8_t>(recoveryWire.begin(), recoveryWire.end()));
  BOOST_CHECK(recoveredCheckpoint.bytes() == secondCheckpointBytes);
  restoredOptions.conversationId = nativeParseJson(recoveryWire).at("conversationId").get<std::string>();
  restoredOptions.checkpoint = recoveredCheckpoint;
  auto restored = runtime->user().openConversation(prepared, restoredOptions);
  auto third = restored.request(Input::inlineBytes({0x07, 0x08, 0x09}), options);
  auto thirdObservation = startConversationResultObservation(third, conversationResultWait);
  pumpUntilConversationResultReady(environment, thirdObservation, conversationTimeout);
  BOOST_CHECK(!thirdObservation->get().payload.empty());
  BOOST_CHECK_EQUAL(completedTurns->load(std::memory_order_relaxed), 3U);
  const auto thirdCheckpointBytes = restored.checkpoint().bytes();
  const auto thirdCheckpoint = nativeParseJson(
    std::string(thirdCheckpointBytes.begin(), thirdCheckpointBytes.end()));
  BOOST_CHECK_EQUAL(thirdCheckpoint.at("expiresAtMs").get<std::uint64_t>(), firstExpiry);
  BOOST_CHECK_EQUAL(thirdCheckpoint.at("parentContextEpoch").get<std::uint64_t>(), 2U);
  BOOST_CHECK_EQUAL(thirdCheckpoint.at("contextEpoch").get<std::uint64_t>(), 3U);
  BOOST_CHECK_EQUAL(thirdCheckpoint.at("logicalPrefixDigest").get<std::string>(),
    nativeConversationPrefixDigest({1, 2, 3, 1, 2, 4, 5, 6, 3, 7, 8, 9, 4}));
  restored.close();
  conversation.close();
  runtime->close();
  auto drainObservation = startBooleanResultObservation([runtime] {
    return runtime->drain(std::chrono::seconds(3));
  });
  pumpUntilBooleanResultReady(environment, drainObservation, std::chrono::seconds(3));
  BOOST_CHECK(drainObservation->get());
}

BOOST_AUTO_TEST_CASE(PlacementHandlesAreRuntimeBound)
{
  RuntimeFixture fixture;
  InProcessRuntimeBinding binding;
  auto firstRuntime = Runtime::open(runtimeConfig(fixture));
  auto secondRuntime = Runtime::open(runtimeConfig(fixture));
  binding = bindInProcessRuntime(fixture, firstRuntime);
  auto prepared = prepareWithInProcessPump(firstRuntime, *binding.environment);
  auto placement = secondRuntime->placementStrategy("native-pre-split-first");
  auto materializations = std::make_shared<std::atomic<unsigned>>(0);
  auto instrumented = ndnsf::di::DiPreparedModelTestAccess::bind(
    prepared, [materializations] (const std::shared_ptr<const PreparedModelPackage>&) {
      materializations->fetch_add(1, std::memory_order_relaxed);
      return std::shared_ptr<NativeInferenceClient>{};
    });
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(500);
  options.ackTimeout = std::chrono::milliseconds(50);
  options.placement = placement;
  BOOST_CHECK_EXCEPTION(firstRuntime->user().request(instrumented, Input::inlineBytes({0x01}), options), DiError,
                        [] (const DiError& error) {
                          return error.code() == "STRATEGY_NOT_FOUND" &&
                                 error.boundary() == "request";
                        });
  // Placement rejection is before client materialization, so no request or
  // Selection can be published through a factory that would otherwise run.
  BOOST_CHECK_EQUAL(materializations->load(std::memory_order_relaxed), 0U);
  BOOST_CHECK_EXCEPTION(firstRuntime->placementStrategy("missing"), DiError,
                        [] (const DiError& error) {
                          return error.code() == "STRATEGY_NOT_FOUND" &&
                                 error.boundary() == "placement";
                        });
  firstRuntime->close();
  secondRuntime->close();
  BOOST_CHECK(firstRuntime->drain(std::chrono::seconds(2)));
  BOOST_CHECK(secondRuntime->drain(std::chrono::seconds(2)));
}

BOOST_AUTO_TEST_CASE(PreparedRequestFactoryErrorsMapAtPublicBoundary)
{
  auto throwing = ndnsf::di::DiPreparedModelTestAccess::requestBoundary(
    [] (const std::shared_ptr<const PreparedModelPackage>&) ->
      std::shared_ptr<NativeInferenceClient> {
      throw std::runtime_error("injected client factory failure");
    });
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(500);
  options.ackTimeout = std::chrono::milliseconds(50);
  BOOST_CHECK_EXCEPTION(ndnsf::di::DiPreparedModelTestAccess::request(throwing, Input::inlineBytes({0x01}), options), DiError,
                        [] (const DiError& error) {
                          return error.code() == "REQUEST_FAILED" &&
                                 error.domain() == "runtime" &&
                                 error.boundary() == "request";
                        });
}

BOOST_AUTO_TEST_CASE(RuntimeDrainAsyncIncludesNativeClientWork)
{
  RuntimeFixture fixture;
  InProcessRuntimeBinding binding;
  auto runtime = Runtime::open(runtimeConfig(fixture));
  binding = bindInProcessRuntime(fixture, runtime);
  auto prepared = prepareWithInProcessPump(runtime, *binding.environment);
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(500);
  options.ackTimeout = std::chrono::milliseconds(50);
  auto handle = runtime->user().request(prepared, Input::inlineBytes({0x01}), options);
  runtime->close();
  const auto drainTimeout = testDrainTimeout();
  Subscription subscription;
  BOOST_CHECK(waitForInProcessDrainNotification(
    binding, runtime, drainTimeout, subscription));
  BOOST_CHECK(handle.status() == RequestStatus::Failed ||
              handle.status() == RequestStatus::Cancelled);
  subscription.cancel();
  // Repeat the terminal fence after the asynchronous callback has been
  // retired.  This mirrors the multi-client cases below and lets the Runtime
  // release its final native client before the fixture Face is destroyed.
  runtime->close();
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, drainTimeout));
}

BOOST_AUTO_TEST_CASE(RuntimeClientDoesNotKeepEvictedPackageAlive)
{
  RuntimeFixture fixture;
  // Change only the frozen request budget so the second registration has a
  // distinct preparation identity while reusing the same valid ONNX fixture.
  NativeJson secondaryConfig;
  {
    std::ifstream input(fixture.configPath);
    input >> secondaryConfig;
  }
  secondaryConfig["request"]["max_candidates"] = 2;
  const auto secondaryPath = fixture.write(
    "secondary-requester.json", nativeCanonicalJson(secondaryConfig));

  InProcessRuntimeBinding binding;
  auto config = runtimeConfig(fixture);
  config.maxPreparedEntries = 1;
  config.models.push_back({"secondary", secondaryPath.string()});
  auto runtime = Runtime::open(config);
  binding = bindInProcessRuntime(fixture, runtime);

  std::optional<PreparedModel> first;
  first.emplace(prepareWithInProcessPump(runtime, *binding.environment));
  BOOST_CHECK(ndnsf::di::DiPreparedModelTestAccess::source(*first).expired());
  std::weak_ptr<const PreparedModelPackage> firstPackage =
    ndnsf::di::DiPreparedModelTestAccess::package(*first);
  {
    RequestOptions options;
    options.timeout = std::chrono::milliseconds(500);
    options.ackTimeout = std::chrono::milliseconds(50);
    auto handle = runtime->user().request(*first, Input::inlineBytes({0x01}), options);
    handle.cancel();
    binding.environment->pumpUntil([] { return false; });
  }
  BOOST_REQUIRE(!firstPackage.expired());
  first.reset(); // release the view and its lazily cached client

  auto second = prepareWithInProcessPump(runtime, *binding.environment, "secondary");
  BOOST_CHECK(firstPackage.expired());
  runtime->close();
  BOOST_CHECK(runtime->drain(std::chrono::seconds(2)));
}

BOOST_AUTO_TEST_CASE(RuntimeDrainAsyncTracksMultiplePreparedClients)
{
  RuntimeFixture fixture;
  InProcessRuntimeBinding binding;
  auto config = runtimeConfig(fixture);
  config.models.push_back({"secondary", fixture.configPath.string()});
  auto runtime = Runtime::open(config);
  binding = bindInProcessRuntime(fixture, runtime);
  auto primary = prepareWithInProcessPump(runtime, *binding.environment);
  auto secondary = prepareWithInProcessPump(runtime, *binding.environment);
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(500);
  options.ackTimeout = std::chrono::milliseconds(50);
  auto primaryHandle = runtime->user().request(primary, Input::inlineBytes({0x01}), options);
  auto secondaryHandle = runtime->user().request(secondary, Input::inlineBytes({0x02}), options);
  BOOST_REQUIRE(!primaryHandle.id().empty());
  BOOST_REQUIRE(!secondaryHandle.id().empty());

  // Two distinct prepared registrations materialize two Runtime clients. The
  // non-closing Core drain must inspect both through the immutable DI snapshot
  // without taking the DI state mutex under the Core worker lock.
  const auto drainTimeout = testDrainTimeout();
  Subscription subscription;
  // Register while both clients still own active request work, then drive the
  // terminal transitions. This exercises the notifier wakeup path as well as
  // the multi-client snapshot through the borrowed fixture Face.
  auto notification = std::make_shared<DrainNotificationState>();
  subscription = runtime->drainAsync(
    drainTimeout, [notification] (std::exception_ptr error, bool drained) {
      {
        std::lock_guard<std::mutex> lock(notification->mutex);
        notification->value = !error && drained;
      }
      notification->ready.store(true, std::memory_order_release);
    });
  primaryHandle.cancel();
  secondaryHandle.cancel();
  const auto deadline = std::chrono::steady_clock::now() + drainTimeout;
  while (!notification->ready.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    binding.environment->pumpUntil([] { return false; });
  }
  BOOST_REQUIRE(notification->ready.load(std::memory_order_acquire));
  {
    std::lock_guard<std::mutex> lock(notification->mutex);
    BOOST_CHECK(notification->value.value_or(false));
  }
  subscription.cancel();
  runtime->close();
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, drainTimeout));
}

BOOST_AUTO_TEST_CASE(RuntimeDrainAsyncWakesAfterLastClientTimerRetires)
{
  RuntimeFixture fixture;
  InProcessRuntimeBinding binding;
  auto runtime = Runtime::open(runtimeConfig(fixture));
  binding = bindInProcessRuntime(fixture, runtime);
  auto prepared = prepareWithInProcessPump(runtime, *binding.environment);
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(300);
  options.ackTimeout = std::chrono::milliseconds(50);
  auto handle = runtime->user().request(prepared, Input::inlineBytes({0x01}), options);

  // Keep Runtime open: this exercises the non-closing drainAsync path and
  // requires the client-owned request deadline timer to release its final
  // ticket before the outer Core waiter is notified.
  const auto drainTimeout = testDrainTimeout();
  Subscription subscription;
  BOOST_CHECK(waitForInProcessDrainNotification(
    binding, runtime, drainTimeout, subscription));
  BOOST_CHECK(handle.status() == RequestStatus::Failed ||
              handle.status() == RequestStatus::Cancelled);
  // The open-runtime notification is not a shutdown operation.
  BOOST_CHECK_NO_THROW(runtime->user());
  subscription.cancel();
  runtime->close();
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, drainTimeout));
}

BOOST_AUTO_TEST_CASE(PreparedRequestRejectsUnsupportedTextBeforeNativeSubmission)
{
  auto prepared = ndnsf::di::DiPreparedModelTestAccess::requestBoundary(
    [] (const std::shared_ptr<const PreparedModelPackage>&) ->
      std::shared_ptr<NativeInferenceClient> {
      throw std::logic_error("unsupported text reached the native factory");
    });
  BOOST_CHECK_EXCEPTION(ndnsf::di::DiPreparedModelTestAccess::request(prepared, Input::text("hello")), DiError,
                        [] (const DiError& error) {
                          return error.code() == "UNSUPPORTED_CAPABILITY" &&
                                 error.boundary() == "input";
                        });
}

BOOST_AUTO_TEST_CASE(PreparedRequestRejectsUnsupportedGenerationContract)
{
  auto prepared = ndnsf::di::DiPreparedModelTestAccess::requestBoundary(
    [] (const std::shared_ptr<const PreparedModelPackage>&) ->
      std::shared_ptr<NativeInferenceClient> {
      throw std::logic_error("unsupported generation reached the native factory");
    });
  RequestOptions options;
  options.stream = StreamOptions{};
  options.generation = GenerationOptions{4};
  BOOST_CHECK_EXCEPTION(ndnsf::di::DiPreparedModelTestAccess::request(prepared, Input::inlineBytes({0x01}), options), DiError,
                        [] (const DiError& error) {
                          return error.code() == "UNSUPPORTED_CAPABILITY" &&
                                 error.boundary() == "request";
                        });
}

BOOST_AUTO_TEST_CASE(PreparedRequestValidatesProtectedReferenceMetadata)
{
  const NativeJson reference = {
    {"authorizationScope", "/group/di"}, {"ciphertextDigest", "sha256:" + std::string(64, 'b')},
    {"dataName", "/group/data/model"}, {"encrypted", true},
    {"manifestDigest", "sha256:" + std::string(64, 'c')},
    {"plaintextSize", 3}, {"protectionEpoch", "epoch-1"} };
  auto data = DataRef::fromPublishedMetadata(nativeCanonicalJson(reference));
  BOOST_CHECK_EQUAL(data.canonicalMetadata(), nativeCanonicalJson(reference));
  auto offloaded = reference;
  offloaded["plaintextDigest"] = reference.at("ciphertextDigest");
  BOOST_CHECK_EXCEPTION(DataRef::fromPublishedMetadata(nativeCanonicalJson(offloaded)), DiError,
                        [] (const DiError& error) {
                          return error.code() == "INVALID_DATA_REFERENCE";
                        });
  offloaded["ciphertextDigest"] = reference.at("manifestDigest");
  BOOST_CHECK_EQUAL(DataRef::fromPublishedMetadata(nativeCanonicalJson(offloaded))
                      .canonicalMetadata(), nativeCanonicalJson(offloaded));
  auto malformed = reference;
  malformed["plaintextSize"] = 0;
  BOOST_CHECK_EXCEPTION(DataRef::fromPublishedMetadata(nativeCanonicalJson(malformed)), DiError,
                        [] (const DiError& error) {
                          return error.code() == "INVALID_DATA_REFERENCE" &&
                                 error.boundary() == "input";
                        });

  RuntimeFixture fixture;
  InProcessRuntimeBinding binding;
  auto runtime = Runtime::open(runtimeConfig(fixture));
  binding = bindInProcessRuntime(fixture, runtime);
  auto prepared = prepareWithInProcessPump(runtime, *binding.environment);
  auto oversized = reference;
  oversized["plaintextSize"] = 33; // fixture adapter max_payload_bytes is 32
  const auto oversizedRef = DataRef::fromPublishedMetadata(nativeCanonicalJson(oversized));
  BOOST_CHECK_EXCEPTION(runtime->user().request(prepared, Input::repository(oversizedRef)), DiError,
                        [] (const DiError& error) {
                          return error.code() == "INVALID_DATA_REFERENCE" &&
                                 error.boundary() == "input";
                        });
  const std::vector<std::uint8_t> applicationOptions = {'{', '"', 'x', '"', ':', '1', '}'};
  const auto encoded = ndnsf::di::DiPreparedModelTestAccess::encodeInput(
    prepared, Input::repository(data, applicationOptions));
  BOOST_CHECK(encoded.transportMode == NativeInputTransportMode::RepositoryReference);
  BOOST_CHECK_EQUAL(encoded.repositoryReference, data.canonicalMetadata());
  BOOST_CHECK_EQUAL_COLLECTIONS(encoded.options.begin(), encoded.options.end(),
                                applicationOptions.begin(), applicationOptions.end());
  BOOST_CHECK_EXCEPTION(runtime->user().publishInput(prepared, {}), DiError,
                        [] (const DiError& error) { return error.code() == "INVALID_INPUT"; });
  BOOST_CHECK_EXCEPTION(runtime->user().publishInput(prepared, std::vector<std::uint8_t>(33)),
                        DiError, [] (const DiError& error) {
                          return error.code() == "INVALID_INPUT";
                        });
  BOOST_CHECK_EXCEPTION(runtime->user().publishInput(prepared, {1}, std::chrono::milliseconds(0)),
                        DiError, [] (const DiError& error) {
                          return error.code() == "INVALID_INPUT_PUBLICATION_BUDGET";
                        });
  auto foreignRuntime = Runtime::open(runtimeConfig(fixture));
  BOOST_CHECK_EXCEPTION(foreignRuntime->user().publishInput(prepared, {1}), DiError,
                        [] (const DiError& error) {
                          return error.code() == "MODEL_RUNTIME_MISMATCH";
                        });
  foreignRuntime->close();
  BOOST_CHECK(foreignRuntime->drain(std::chrono::seconds(2)));

  // Exercise the real Core worker while this fixture pumps its borrowed Face.
  // Only the request owns the temporary input after submission; the native
  // process oracle separately verifies actual Provider fetch and execution.
  auto published = std::make_shared<std::optional<DataRef>>();
  const std::vector<std::uint8_t> inputBytes(32, 3); // exact verified adapter bound
  auto publication = startBooleanResultObservation([user = runtime->user(), prepared,
                                                   published, inputBytes] {
    published->emplace(user.publishInput(prepared, inputBytes, std::chrono::seconds(2)));
    return true;
  });
  pumpUntilBooleanResultReady(*binding.environment, publication, std::chrono::seconds(3));
  BOOST_REQUIRE(publication->get());
  BOOST_REQUIRE(published->has_value());
  const auto metadata = nativeParseJson((*published)->canonicalMetadata());
  BOOST_CHECK_EQUAL(metadata.at("plaintextSize").get<std::uint64_t>(), 32U);
  BOOST_CHECK_EQUAL(metadata.at("ciphertextDigest").get<std::string>(),
                    nativePlanningDigest(inputBytes.data(), inputBytes.size()));
  auto referenceRequest = [&] {
    auto value = Input::repository(std::move(**published), applicationOptions);
    published->reset();
    return runtime->user().request(prepared, value);
  }();
  referenceRequest.cancel();
  runtime->close();
  BOOST_CHECK_EXCEPTION(runtime->user().publishInput(prepared, {1}), DiError,
                        [] (const DiError& error) { return error.code() == "RUNTIME_CLOSED"; });
  BOOST_CHECK(drainWithInProcessPump(binding, runtime, std::chrono::seconds(2)));
  BOOST_CHECK(referenceRequest.status() == RequestStatus::Cancelled ||
              referenceRequest.status() == RequestStatus::Failed);
}

#if defined(SPEC189_REQUEST_SELECTOR)
BOOST_AUTO_TEST_CASE(Spec189PreparedHandleAllocatesReferenceOnlyRequests)
{
  RuntimeFixture fixture;
  InProcessRuntimeBinding binding;
  auto config = runtimeConfig(fixture);
  auto repoOwner = makeLocalRepoOwner(fixture);
  config.repositorySourceProvider = repoOwner.sourceProvider;
  config.repositoryArtifactPublisher = repoOwner.concreteProvider;
  auto runtime = Runtime::open(std::move(config));
  binding = bindInProcessRuntime(fixture, runtime);
  auto user = runtime->user();
  auto prepared = user.prepare();
  const auto repoProvider = repoOwner.concreteProvider;
  const auto prepareStats = repoProvider->stats();
  BOOST_REQUIRE_EQUAL(prepareStats.lookups, 1U);
  BOOST_REQUIRE_EQUAL(prepareStats.missIngests, 1U);
  BOOST_REQUIRE_EQUAL(prepareStats.publicationCalls, 1U);
  BOOST_REQUIRE_MESSAGE(repoOwner.repo->has(repoOwner.objectName),
                        "Spec189 prepare did not persist the canonical source");

  RequestOptions options;
  options.timeout = std::chrono::milliseconds(500);
  options.ackTimeout = std::chrono::milliseconds(50);
  std::cerr << "SPEC189_HANDLE_BEFORE_FIRST\n";
  const auto first = user.request(prepared, Input::inlineBytes({0x01, 0x02}), options);
  std::cerr << "SPEC189_HANDLE_AFTER_FIRST\n";
  const auto second = user.request(prepared, Input::inlineBytes({0x03, 0x04}), options);
  std::cerr << "SPEC189_HANDLE_AFTER_SECOND\n";
  BOOST_REQUIRE(!first.id().empty());
  BOOST_REQUIRE(!second.id().empty());
  BOOST_REQUIRE_NE(first.id(), second.id());
  const auto requestStats = repoProvider->stats();
  BOOST_REQUIRE_EQUAL(requestStats.lookups, prepareStats.lookups);
  BOOST_REQUIRE_EQUAL(requestStats.missIngests, prepareStats.missIngests);
  BOOST_REQUIRE_EQUAL(requestStats.publicationCalls, prepareStats.publicationCalls);

  // The production PreparedModel path owns request identity and submits only
  // application input. Runtime::close supplies the cancellation fence so the
  // selector remains independent of provider execution while still exercising
  // Runtime::prepare/request and client teardown.
  bool cancellationBoundary = false;
  try {
    std::cerr << "SPEC189_HANDLE_BEFORE_CLOSE\n";
    runtime->close();
    std::cerr << "SPEC189_HANDLE_AFTER_CLOSE\n";
    BOOST_CHECK(runtime->drain(std::chrono::seconds(2)));
    std::cerr << "SPEC189_HANDLE_AFTER_DRAIN\n";
  }
  catch (const DiError& error) {
    // A request cancelled while NativeRequestPreparation owns the dispatch
    // ticket reports this typed boundary; it is an observed fixture outcome,
    // not an unhandled exception in the selector.
    cancellationBoundary = error.code() == "DI_NATIVE_REQUEST_CANCELLED_OR_EXPIRED";
    BOOST_CHECK(cancellationBoundary);
  }
  std::cerr << "SPEC189_HANDLE_BEFORE_STATUS\n";
  BOOST_CHECK_EXCEPTION(
    user.request(prepared, Input::inlineBytes({0x05, 0x06}), options), DiError,
    [] (const DiError& error) {
      return error.code() == "RUNTIME_CLOSED" && error.boundary() == "request";
    });
  BOOST_CHECK_EXCEPTION(
    DiPreparedModelTestAccess::request(prepared, Input::inlineBytes({0x05, 0x06}), options), DiError,
                        [] (const DiError& error) {
                          std::cerr << "SPEC189_CLOSED_REQUEST_ERROR code=" << error.code()
                                    << " domain=" << error.domain()
                                    << " boundary=" << error.boundary() << "\n";
                          return error.code() == "CLIENT_CLOSED" &&
                                 error.boundary() == "request";
                        });
  BOOST_REQUIRE(cancellationBoundary ||
                first.status() == RequestStatus::Cancelled ||
                first.status() == RequestStatus::Failed);
  BOOST_REQUIRE(cancellationBoundary ||
                second.status() == RequestStatus::Cancelled ||
                second.status() == RequestStatus::Failed);
}

BOOST_AUTO_TEST_CASE(Spec190PrepareReusesCommittedReceiptAcrossRuntimeRestart)
{
  RuntimeFixture fixture;
  auto owner = makeLocalRepoOwner(fixture);
  const auto root = owner.root;

  {
    InProcessRuntimeBinding binding;
    auto config = runtimeConfig(fixture);
    config.repositorySourceProvider = owner.sourceProvider;
    config.repositoryArtifactPublisher = owner.concreteProvider;
    auto runtime = Runtime::open(std::move(config));
    binding = bindInProcessRuntime(fixture, runtime);
    auto prepared = runtime->user().prepare();
    const auto stats = owner.concreteProvider->stats();
    BOOST_REQUIRE_EQUAL(stats.lookups, 1U);
    BOOST_REQUIRE_EQUAL(stats.missIngests, 1U);
    BOOST_REQUIRE_EQUAL(stats.publicationCalls, 1U);
    BOOST_REQUIRE_MESSAGE(owner.repo->has(owner.objectName),
                          "first Runtime prepare did not commit the source object");
    runtime->close();
    BOOST_REQUIRE(runtime->drain(std::chrono::seconds(2)));
  }

  // Release every first-process owner before opening the same fixed Repo root.
  // Keep cleanup with the restarted owner so two fixture destructors cannot
  // race to remove one persistent root.
  owner.sourceProvider.reset();
  owner.concreteProvider.reset();
  owner.repo.reset();
  owner.root.clear();
  auto restartedOwner = makeLocalRepoOwner(fixture);
  BOOST_CHECK_EQUAL(restartedOwner.root, root);

  {
    InProcessRuntimeBinding binding;
    auto config = runtimeConfig(fixture);
    config.repositorySourceProvider = restartedOwner.sourceProvider;
    config.repositoryArtifactPublisher = restartedOwner.concreteProvider;
    auto runtime = Runtime::open(std::move(config));
    binding = bindInProcessRuntime(fixture, runtime);
    auto prepared = runtime->user().prepare();
    const auto stats = restartedOwner.concreteProvider->stats();
    BOOST_CHECK_EQUAL(stats.lookups, 1U);
    BOOST_CHECK_EQUAL(stats.missIngests, 0U);
    BOOST_CHECK_EQUAL(stats.publicationCalls, 0U);
    BOOST_CHECK(!prepared.manifest().preparationKeyDigest.empty());
    runtime->close();
    BOOST_REQUIRE(runtime->drain(std::chrono::seconds(2)));
  }
}

struct Spec190ProcessStats
{
  std::uint64_t lookups = 0;
  std::uint64_t missIngests = 0;
  std::uint64_t publicationCalls = 0;
  std::uint32_t status = 1;
};

BOOST_AUTO_TEST_CASE(Spec190PrepareReusesCommittedReceiptAcrossProcessRestartChild)
{
  const auto* rootValue = std::getenv("SPEC190_PROCESS_RESTART_ROOT");
  const auto* fdValue = std::getenv("SPEC190_PROCESS_RESTART_FD");
  BOOST_REQUIRE_MESSAGE(rootValue != nullptr && *rootValue != '\0' &&
                        fdValue != nullptr && *fdValue != '\0',
                        "process restart child environment is incomplete");

  Spec190ProcessStats result;
  try {
    RuntimeFixture fixture;
    auto childOwner = makeLocalRepoOwner(fixture, rootValue);
    {
      InProcessRuntimeBinding binding;
      auto config = runtimeConfig(fixture);
      config.repositorySourceProvider = childOwner.sourceProvider;
      config.repositoryArtifactPublisher = childOwner.concreteProvider;
      auto runtime = Runtime::open(std::move(config));
      binding = bindInProcessRuntime(fixture, runtime);
      auto prepared = runtime->user().prepare();
      (void)prepared;
      const auto stats = childOwner.concreteProvider->stats();
      result.lookups = stats.lookups;
      result.missIngests = stats.missIngests;
      result.publicationCalls = stats.publicationCalls;
      runtime->close();
      if (!runtime->drain(std::chrono::seconds(2)))
        throw std::runtime_error("child Runtime drain failed");
    }
    childOwner.sourceProvider.reset();
    childOwner.concreteProvider.reset();
    childOwner.repo.reset();
    childOwner.root.clear();
    result.status = 0;
  }
  catch (...) {
    result.status = 1;
  }

  const int fd = std::stoi(fdValue);
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(&result);
  std::size_t remaining = sizeof(result);
  while (remaining != 0) {
    const auto written = ::write(fd, bytes, remaining);
    if (written <= 0)
      break;
    bytes += written;
    remaining -= static_cast<std::size_t>(written);
  }
  ::close(fd);
  BOOST_REQUIRE_EQUAL(remaining, 0U);
  BOOST_REQUIRE_EQUAL(result.status, 0U);
}

BOOST_AUTO_TEST_CASE(Spec190PrepareReusesCommittedReceiptAcrossProcessRestart)
{
  RuntimeFixture fixture;
  auto owner = makeLocalRepoOwner(fixture);
  const auto root = owner.root;

  {
    InProcessRuntimeBinding binding;
    auto config = runtimeConfig(fixture);
    config.repositorySourceProvider = owner.sourceProvider;
    config.repositoryArtifactPublisher = owner.concreteProvider;
    auto runtime = Runtime::open(std::move(config));
    binding = bindInProcessRuntime(fixture, runtime);
    auto prepared = runtime->user().prepare();
    (void)prepared;
    const auto stats = owner.concreteProvider->stats();
    BOOST_REQUIRE_EQUAL(stats.lookups, 1U);
    BOOST_REQUIRE_EQUAL(stats.missIngests, 1U);
    BOOST_REQUIRE_EQUAL(stats.publicationCalls, 1U);
    runtime->close();
    BOOST_REQUIRE(runtime->drain(std::chrono::seconds(2)));
  }

  owner.sourceProvider.reset();
  owner.concreteProvider.reset();
  owner.repo.reset();
  owner.root.clear();

  int pipeFds[2] = {-1, -1};
  BOOST_REQUIRE_EQUAL(::pipe(pipeFds), 0);
  const auto readAll = [] (int fd, void* data, std::size_t size) {
    auto* bytes = static_cast<std::uint8_t*>(data);
    while (size != 0) {
      const auto read = ::read(fd, bytes, size);
      if (read <= 0)
        return false;
      bytes += read;
      size -= static_cast<std::size_t>(read);
    }
    return true;
  };

  const auto child = ::fork();
  BOOST_REQUIRE_MESSAGE(child >= 0, "fork failed for process restart selector");
  if (child == 0) {
    ::close(pipeFds[0]);
    const std::string rootText = root.string();
    const std::string fdText = std::to_string(pipeFds[1]);
    ::setenv("SPEC190_PROCESS_RESTART_ROOT", rootText.c_str(), 1);
    ::setenv("SPEC190_PROCESS_RESTART_FD", fdText.c_str(), 1);
    ::execl("/proc/self/exe", "/proc/self/exe",
            "--run_test=DiPreparedRequest/Spec190PrepareReusesCommittedReceiptAcrossProcessRestartChild",
            "--log_level=message", static_cast<char*>(nullptr));
    ::_exit(127);
  }

  ::close(pipeFds[1]);
  Spec190ProcessStats childStats;
  const bool received = readAll(pipeFds[0], &childStats, sizeof(childStats));
  ::close(pipeFds[0]);
  int waitStatus = 0;
  BOOST_REQUIRE_EQUAL(::waitpid(child, &waitStatus, 0), child);
  BOOST_REQUIRE_MESSAGE(received && WIFEXITED(waitStatus) && WEXITSTATUS(waitStatus) == 0,
                        "exec child process prepare/restart selector failed");
  BOOST_REQUIRE_EQUAL(childStats.status, 0U);
  BOOST_CHECK_EQUAL(childStats.lookups, 1U);
  BOOST_CHECK_EQUAL(childStats.missIngests, 0U);
  BOOST_CHECK_EQUAL(childStats.publicationCalls, 0U);

  auto restartedOwner = makeLocalRepoOwner(fixture, root);
  BOOST_CHECK_EQUAL(restartedOwner.root, root);
  BOOST_CHECK(restartedOwner.repo->has(restartedOwner.objectName));
}

BOOST_AUTO_TEST_CASE(Spec189RuntimeUsesProtectedEncryptedRepoPublication)
{
  RuntimeFixture fixture;
  InProcessRuntimeBinding binding;
  auto config = runtimeConfig(fixture);
  const auto spool = fixture.root / "large-data";
  std::filesystem::create_directories(spool);
  std::filesystem::permissions(spool, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace);
  ScopedEnvironmentValue fileBacked(
    "NDNSF_REQUEST_LARGE_FILE_BACKED", "1");
  ScopedEnvironmentValue dataDirectory(
    "NDNSF_REQUEST_LARGE_DATA_DIR", spool.c_str());

  const auto repoRoot = fixture.root / "encrypted-repo";
  std::filesystem::create_directories(repoRoot);
  std::error_code permissionsError;
  std::filesystem::permissions(repoRoot, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace,
                               permissionsError);
  BOOST_REQUIRE_MESSAGE(!permissionsError,
                        "protected Repo fixture permissions failed: " +
                          permissionsError.message());
  ndnsf_distributed_repo::StorageCapability capability;
  capability.repoNode = "/spec189/protected-repo";
  capability.freeBytes = 64U * 1024U * 1024U;
  capability.repoMode = "persistent";
  auto repo = std::make_shared<ndnsf_distributed_repo::RepoCore>(
    std::move(capability), ndnsf_distributed_repo::makeFilesystemRepoStore(
      repoRoot.string(), 16U * 1024U, 1U * 1024U, "spec189-protected"));
  auto protectedStore =
    std::make_shared<ndnsf_distributed_repo::RepoEncryptedLargeDataStore>(repo);
  config.encryptedRangeStore = protectedStore;

  auto environment = makeInProcessRuntimeEnvironment();
  const auto controllerCertificatePath = (fixture.root / "controller.cert").string();
  ndn::io::save(
    environment->keyChain().getPib().getIdentity(environment->profile().attributeAuthority)
      .getDefaultKey().getDefaultCertificate(),
    controllerCertificatePath);
  ScopedEnvironmentValue controllerCertificateSetting(
    "NDNSF_CONTROLLER_CERT_FILE", controllerCertificatePath.c_str());
  auto runtime = Runtime::open(std::move(config));
  binding = bindInProcessRuntime(fixture, runtime, environment);
  // bindInProcessRuntime replaces Runtime's Core user with the fixture-owned
  // ServiceUser. Reinstall the same protected store on that actual owner so
  // this selector observes the production publisher's real storage boundary.
  binding.user->setEncryptedLargeDataRangeStore(protectedStore);
  auto firstPreparation = startPreparedModelObservation(runtime);
  pumpUntilPreparedModelReady(*binding.environment, firstPreparation,
                              std::chrono::seconds(30));
  auto prepared = firstPreparation->get();
  const auto package = DiPreparedModelTestAccess::package(prepared);
  BOOST_REQUIRE(package);
  BOOST_REQUIRE(package->preparedPublication.has_value());
  const auto& publication = *package->preparedPublication;
  const auto readRepoObject = [&repo] (const std::string& name) {
    const auto manifest = repo->getManifest(name);
    std::vector<std::uint8_t> bytes;
    bytes.reserve(static_cast<std::size_t>(manifest.size));
    constexpr std::uint64_t window = 1024;
    for (std::uint64_t offset = 0; offset < manifest.size;) {
      const auto length = std::min(window, manifest.size - offset);
      const auto part = repo->getRange(name, {offset, length});
      if (part.size() != length)
        throw std::runtime_error("protected Repo range read returned a short payload");
      bytes.insert(bytes.end(), part.begin(), part.end());
      offset += length;
    }
    return bytes;
  };
  // Material-backed preparation retains source identity in the root but does
  // not commit a duplicate full source or initializer object.
  BOOST_CHECK(publication.sourceDataName.empty());
  BOOST_CHECK(publication.initializerDataName.empty());
  BOOST_CHECK(DiPreparedModelTestAccess::source(prepared).expired());
  BOOST_REQUIRE_MESSAGE(repo->has(publication.rootDataName),
                        "protected root envelope was not committed to Repo");
  const auto rootManifest = repo->getManifest(publication.rootDataName);
  const auto rootBytes = readRepoObject(publication.rootDataName);
  BOOST_CHECK_EQUAL(rootManifest.objectType, "original-packet-set");
  BOOST_CHECK_EQUAL("sha256:" + rootManifest.sha256,
                    nativePlanningDigest(rootBytes.data(), rootBytes.size()));
  // Repo stores the original signed Data packets; their Content carries the
  // encrypted envelopes. The authenticated plaintext manifest is the
  // immutable receipt returned by the Core publisher.
  const auto root = nativeParseJson(publication.canonicalManifestJson);
  // The authority grant uses one ordinary RequestMessage for this root; the
  // material object index lives in the separately fetched receipt so the
  // business root remains below the transport-safe inline cap.
  BOOST_CHECK_LT(publication.canonicalManifestJson.size(),
                 NativeGrantInlineManifestMaxBytes);
  BOOST_CHECK_EQUAL(root.at("schema").get<std::string>(),
                    "ndnsf-di-canonical-model-manifest-v1");
  BOOST_CHECK_EQUAL(root.at("state").get<std::string>(), "ACTIVE");
  BOOST_CHECK_EQUAL(root.at("metadata").at("materialBacked").get<bool>(), true);
  BOOST_CHECK(!root.at("metadata").contains("canonicalSourceDataName"));
  BOOST_CHECK(!root.at("metadata").contains("canonicalInitializerDataName"));
  BOOST_CHECK(root.at("metadata").at("canonicalSourceDigest").is_string());
  BOOST_CHECK(root.at("metadata").at("canonicalSourceBytes").is_number_unsigned());
  // B189-1b: the protected prepare boundary must commit the topology-
  // independent material manifest and every immutable graph/node payload.
  // The Repo stores encrypted envelopes, so plaintext manifest parsing belongs
  // to the authenticated consumer; this selector verifies the receipt identity
  // and that each protected object is reachable without using RepoCore::get().
  BOOST_REQUIRE_MESSAGE(!publication.materialManifestDataName.empty(),
                        "protected material manifest was not published");
  BOOST_REQUIRE_MESSAGE(!publication.materialReceiptDataName.empty(),
                        "protected material receipt was not published");
  BOOST_REQUIRE_EQUAL(publication.materialPayloadIds.size(),
                      publication.materialDataNames.size());
  BOOST_REQUIRE_EQUAL(publication.materialPayloadIds.size(),
                      publication.materialDigests.size());
  BOOST_REQUIRE(!publication.materialPayloadIds.empty());
  BOOST_REQUIRE_MESSAGE(repo->has(publication.materialManifestDataName),
                        "protected material manifest was not committed to Repo");
  BOOST_CHECK_EQUAL(repo->getManifest(publication.materialManifestDataName).objectType,
                    "original-packet-set");
  const auto requireBoundedRepoRead = [&repo] (const std::string& name) {
    const auto manifest = repo->getManifest(name);
    if (manifest.size == 0)
      throw std::runtime_error("protected Repo object has an empty manifest");
    constexpr std::uint64_t window = 1024;
    const auto length = std::min(window, manifest.size);
    const auto bytes = repo->getRange(name, {0, length});
    if (bytes.size() != length)
      throw std::runtime_error("protected material range read returned a short payload");
  };
  requireBoundedRepoRead(publication.materialManifestDataName);
  requireBoundedRepoRead(publication.materialReceiptDataName);
  BOOST_CHECK(!root.at("metadata").contains("materialObjects"));
  BOOST_CHECK_EQUAL(root.at("metadata").at("materialManifestDataName").get<std::string>(),
                    publication.materialManifestDataName);
  BOOST_CHECK_EQUAL(root.at("metadata").at("materialManifestDigest").get<std::string>(),
                    publication.materialManifestDigest);
  BOOST_CHECK_EQUAL(root.at("metadata").at("materialReceiptDataName").get<std::string>(),
                    publication.materialReceiptDataName);
  BOOST_CHECK_EQUAL(root.at("metadata").at("materialReceiptDigest").get<std::string>(),
                    publication.materialReceiptDigest);
  BOOST_CHECK_EQUAL(root.at("metadata").at("materialReceiptBytes").get<std::uint64_t>(),
                    publication.materialReceiptBytes);
  std::set<std::string> materialBundles;
  for (std::size_t i = 0; i < publication.materialPayloadIds.size(); ++i) {
    BOOST_REQUIRE_MESSAGE(repo->has(publication.materialDataNames.at(i)),
                          "protected material payload was not committed to Repo");
    BOOST_CHECK_EQUAL(repo->getManifest(publication.materialDataNames.at(i)).objectType,
                      "original-packet-set");
    requireBoundedRepoRead(publication.materialDataNames.at(i));
    materialBundles.insert(publication.materialDataNames.at(i));
  }
  const auto objectCountAfterFirst = repo->list().size();
  BOOST_REQUIRE_GE(objectCountAfterFirst, materialBundles.size() + 2U);

  auto secondPreparation = startPreparedModelObservation(runtime);
  pumpUntilPreparedModelReady(*binding.environment, secondPreparation,
                              std::chrono::seconds(30));
  auto second = secondPreparation->get();
  BOOST_CHECK(second.receipt().origin == PreparationReceipt::Origin::CacheHit ||
              second.receipt().origin == PreparationReceipt::Origin::JoinedInFlight);
  BOOST_CHECK_EQUAL(repo->list().size(), objectCountAfterFirst);

  runtime->close();
  BOOST_REQUIRE(runtime->drain(std::chrono::seconds(2)));
}
#endif

BOOST_AUTO_TEST_SUITE_END()
