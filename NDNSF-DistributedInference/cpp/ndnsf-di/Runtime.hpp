#ifndef NDNSF_DI_RUNTIME_HPP
#define NDNSF_DI_RUNTIME_HPP

#include "ndn-service-framework/OperationRuntime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModel.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalArtifactPublisher.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-repository-publication.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/Provider.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <functional>
#include <vector>
#include <ndn-cxx/name.hpp>

namespace ndnsf::di {

class ModelPreparationCache;
class TrainingProgram;
struct TrainingRequest;
namespace wan { struct VideoRequest; }

class RepositorySourceProvider;
class RepositoryArtifactPublisher;

using Milliseconds = std::chrono::milliseconds;
using Subscription = ndn_service_framework::OperationSubscription;

/** A named operator configuration frozen by Runtime::open. */
struct ModelRegistration
{
  std::string key;
  std::string nativeConfigPath;
};

/** Runtime-owned native requester configuration and preparation budgets. */
struct RuntimeConfig
{
  /**
   * Optional native repository source owner.  When present, Runtime::prepare
   * calls this owner instead of the legacy local-file loader.  The configured
   * native owner must perform manifest lookup, digest/size verification and
   * one idempotent ingest-on-miss through its RepoCore/RepoClient boundary,
   * then return only verified source buffers. Runtime rechecks those bytes
   * against the frozen catalog; the callback is a trusted ownership boundary
   * and its Repo operation is covered by the owner-specific C++ test.
   * Lifecycle failures must use the typed repository/DI error surface rather
   * than encoding state in arbitrary backend text. It must retain no request
   * or grant state.
   */
  using RepositorySourceLoader = std::function<NativeCanonicalSource(
    const std::string& modelKey,
    const std::string& catalogConfigurationJson,
    std::uint64_t maxSourceBytes,
    std::chrono::steady_clock::time_point deadline)>;

  std::string nativeConfigPath;
  std::vector<ModelRegistration> models;
  std::size_t maxPreparedBytes = 536870912;
  std::size_t maxPreparedEntries = 8;
  Milliseconds preparationJobTimeout{300000};
  /** Compatibility seam retained for existing embedders during migration. */
  RepositorySourceLoader repositorySourceLoader;
  /** Preferred production Repo owner; appended to preserve aggregate order. */
  std::shared_ptr<const RepositorySourceProvider> repositorySourceProvider;
  /** Optional prepare-time durable artifact owner. A request never calls this
   * boundary; it receives only the committed reference. */
  std::shared_ptr<const RepositoryArtifactPublisher> repositoryArtifactPublisher;
  /** Optional operator-owned placement strategy registered under its stable
   * identity. Built-in native-pre-split-first and native-observation-aware-v4
   * strategies remain available for per-request selection. */
  std::shared_ptr<const CooperativePlacementStrategy> fixedPlacementStrategy;
  /** Ciphertext storage only; Core remains the protected Data producer. */
  std::shared_ptr<ndn_service_framework::EncryptedLargeDataRangeStore> encryptedRangeStore;
};

/** v1 accepts the empty profile or the explicit default profile only. */
struct UserConfig
{
  std::string profileName;
};

/** Cache selection for a verified model preparation. */
enum class CachePolicy { RequireReady, UseOrWait, UseOrFetch, Refresh };

/** Per-preparation timeout and cache policy. */
struct PrepareOptions
{
  CachePolicy cache = CachePolicy::UseOrFetch;
  Milliseconds timeout{300000};
};

/** Structured error exposed by the application API. */
class DiError : public std::runtime_error
{
public:
  DiError(std::string code, std::string domain, std::string boundary,
          std::string message, std::string requestId = {},
          std::uint64_t attempt = 0);

  const std::string& code() const noexcept { return m_code; }
  const std::string& domain() const noexcept { return m_domain; }
  const std::string& boundary() const noexcept { return m_boundary; }
  const std::string& requestId() const noexcept { return m_requestId; }
  std::uint64_t attempt() const noexcept { return m_attempt; }

private:
  std::string m_code;
  std::string m_domain;
  std::string m_boundary;
  std::string m_requestId;
  std::uint64_t m_attempt = 0;
};

/** Typed failure raised by a RepositorySourceLoader at the preparation
 * boundary.  Lifecycle meaning must not be inferred from repository text. */
class RepositorySourceError : public DiError
{
public:
  enum class Kind { Unavailable, Timeout, Cancelled, Closed };

  RepositorySourceError(Kind kind, std::string message);
};

/** Immutable request context passed to a native repository source owner. */
struct RepositorySourceRequest
{
  std::string modelKey;
  std::string catalogConfigurationJson;
  std::uint64_t maxSourceBytes = 0;
  std::chrono::steady_clock::time_point deadline{};
  /** Resolve file locators from this model's frozen configuration directory. */
  std::filesystem::path baseDirectory;
};

/** Small prepare-before-STORE lookup for an immutable Repo publication. */
struct RepositoryPreparedLookupRequest
{
  std::string modelKey;
  std::string serviceName;
  std::string catalogConfigurationJson;
  std::uint64_t maxPublicationBytes = 0;
  std::chrono::steady_clock::time_point deadline{};
  /** Operation-scoped Core owner ports, never retained by a source provider. */
  std::function<void()> requireActive;
  std::function<void(const ndn_service_framework::LargeDataPublishResult&, std::uint64_t,
    const std::function<void(ndn::span<const std::uint8_t>)>&)> readProtected;
  std::function<ndn_service_framework::LargeDataPublishResult(
    const ndn_service_framework::LargeDataPublishResult&)> restoreProtected;
};

/** Public result of model preparation. It contains no private decryption capability. */
struct NativeStoredModelPreparationReceipt
{
  ndn::Name producer;
  ndn::Name repository;
  ndn::Name rootName;
  std::string rootWireDigest;
  std::uint64_t sourceBytes = 0;
  std::uint64_t wireBytes = 0;
  std::uint64_t packetGroups = 0;
  std::uint64_t objectCount = 0;
};

/** Production source-owner boundary for Runtime preparation. */
class RepositorySourceProvider
{
public:
  using Fallback = std::function<NativeCanonicalSource(const RepositorySourceRequest&)>;

  virtual ~RepositorySourceProvider() = default;
  virtual NativeCanonicalSource load(const RepositorySourceRequest& request,
                                     const Fallback& fallback) const = 0;

  /** A null result is a normal miss.  A non-null receipt may be partial when
   * missingDataNames identifies absent child objects; the preparation owner
   * must repair those objects before retaining the receipt.  An existing but
   * corrupt receipt is an error and must not be converted into a publication. */
  virtual std::optional<NativePreparedCanonicalPublication> lookupPrepared(
    const RepositoryPreparedLookupRequest&) const
  { return std::nullopt; }
  /** Remember only a complete immutable receipt. No model bytes are copied. */
  virtual void rememberPrepared(const RepositoryPreparedLookupRequest&,
                                const NativePreparedCanonicalPublication&) const
  {}
};

/** Durable publication owner for Runtime::prepare. Loading verified source
 * bytes and committing a reusable artifact receipt are separate contracts. */
class RepositoryArtifactPublisher
{
public:
  virtual ~RepositoryArtifactPublisher() = default;

  virtual NativePreparedCanonicalPublication publish(
    const std::string& modelKey,
    const std::string& serviceName,
    const NativeInspectedModel& model,
    const NativeCanonicalSource& source,
    const NativeCanonicalPublicationOptions& options,
    const NativeRequestControl& control) const = 0;

  virtual void rollback(const NativePreparedCanonicalPublication& publication) const noexcept = 0;
};

namespace detail {
struct RuntimeState;
struct FrozenConfig;
struct RuntimeTestAccess;
struct StoredModelPreparationOperation;
}

class Runtime;
enum class PreparationStatus { Pending, Ready, Failed, Cancelled };
using PreparationCompletion = std::function<void(
  std::exception_ptr, std::optional<PreparedModel>)>;

class PreparationHandle
{
public:
  PreparationHandle() noexcept = default;
  PreparationHandle(PreparationHandle&&) noexcept = default;
  PreparationHandle& operator=(PreparationHandle&&) noexcept = default;
  PreparationHandle(const PreparationHandle&) = default;
  PreparationHandle& operator=(const PreparationHandle&) = default;
  ~PreparationHandle() = default;

  PreparationStatus status() const;
  PreparedModel result() const;
  PreparedModel result(Milliseconds timeout) const;
  Subscription resultAsync(Milliseconds timeout, PreparationCompletion callback) const;
  Subscription onCompletion(PreparationCompletion callback) const;
  void cancel() const noexcept;

private:
  struct State
  {
    std::function<PreparationStatus()> status;
    std::function<PreparedModel(Milliseconds)> result;
    std::function<Subscription(Milliseconds, PreparationCompletion)> resultAsync;
    std::function<Subscription(PreparationCompletion)> onCompletion;
    std::function<void()> cancel;
    std::shared_ptr<void> lifetime;
    Milliseconds defaultTimeout{0};
    std::function<PreparedModel()> resultDefault;
    std::chrono::steady_clock::time_point waiterDeadline{};
    bool joinedInFlight = false;
    // Bound by Runtime to reject a blocking result wait on its Core worker.
    std::function<bool()> wouldBlock;
    std::function<bool()> workerThread;
    std::function<void()> onDestroy;

    ~State() noexcept
    {
      if (onDestroy) {
        try { onDestroy(); }
        catch (...) {}
      }
    }
  };
  explicit PreparationHandle(std::shared_ptr<State> state)
    : m_state(std::move(state))
  {
  }

  std::shared_ptr<State> m_state;
  friend class User;
  friend class ModelPreparationCache;
  friend struct DiPreparationTestAccess;
};

/**
 * A copyable user view bound to one Runtime state and principal.
 *
 * T001 only exposes the configuration-bound view. Preparation and request
 * methods are added by their owning batches; this object never accepts a
 * caller-supplied principal or grant key.
 */
class User
{
public:
  User() = default;

  /** Prepare the registered model and return an immutable verified package. */
  PreparedModel prepare(const std::string& modelKey = "default",
                        const PrepareOptions& options = {}) const;

  /** Prepare one automatic ONNX source without a registered model entry.
   * The catalog is derived from the same inspection the native path uses; the
   * existing preparation cache and publication owner stay authoritative.
   * Requires at least one registered source-model template. */
  PreparedModel prepareOnnx(const std::filesystem::path& source,
                            const PrepareOptions& options = {}) const;

  /** Prepare the registered training graph bound to a validated training
   * program.  The program's model keys must name registered ONNX_SOURCE FULL
   * source configurations; the prediction graph is prepared separately. */
  PreparedModel prepareTraining(const TrainingProgram& program,
                                const PrepareOptions& options = {}) const;

  /** Store this User's prepared original Data in an independent Repo.
   * This confirms storage, not key delegation or permission for another User.
   * Partial failure retains existing Repo objects for Owner reconciliation.
   */
  NativeModelRepositoryReceipt
  storePreparedModel(const PreparedModel& model,
    const ndnsf_distributed_repo::RepoArtifactTarget& repository,
    Milliseconds timeout = Milliseconds{300000}) const;

  /** Prepare source materials once, publish the encrypted immutable model package, and atomically
   * export the private decryption handle. Requires model_input.mode=publish-stored. */
  NativeStoredModelPreparationReceipt
  publishStoredModel(const std::string& modelKey,
    const ndnsf_distributed_repo::RepoArtifactTarget& repository,
    const std::filesystem::path& preparationState,
    const std::filesystem::path& privateHandleFile,
    Milliseconds timeout = Milliseconds{300000}) const;

  /** Import and resume an existing journal pinned to the expected publication prefix. */
  NativeStoredModelPreparationReceipt
  publishStoredModel(const std::string& modelKey,
    const ndnsf_distributed_repo::RepoArtifactTarget& repository,
    const std::filesystem::path& preparationState,
    const std::filesystem::path& privateHandleFile,
    Milliseconds timeout, const ndn::Name& legacyJournalPrefix) const;

  /** Prepare or recover the same stored model package used by external preparation,
   * then open it for inference. Source mode only; both phases share one deadline.
   */
  PreparedModel
  prepareStoredModel(const std::string& modelKey,
    const ndnsf_distributed_repo::RepoArtifactTarget& repository,
    const std::filesystem::path& preparationState,
    const std::filesystem::path& privateHandleFile,
    Milliseconds timeout = Milliseconds{300000}) const;

  /** Open a previously published immutable model without its source or an
   * Owner index. The private handle pins the root; Repo access is read-only.
   */
  PreparedModel
  openStoredModel(const std::string& modelKey,
    const std::filesystem::path& privateHandleFile,
    const ndnsf_distributed_repo::RepoArtifactTarget& repository,
    Milliseconds timeout = Milliseconds{300000}) const;

  /** Publish protected application input using this Runtime's Core User.
   * The prepared model supplies the execution service and logical input bound.
   * The returned reference and submitted requests pin serving until released.
   * Blocking: do not call on the Face or Runtime worker thread.
   */
  DataRef publishInput(const PreparedModel& model, const std::vector<std::uint8_t>& payload,
                       Milliseconds timeout = Milliseconds{30000}) const;

  /** Submit one request on behalf of this User using a prepared model. */
  RequestHandle request(const PreparedModel& model, const Input& input,
                        const RequestOptions& options = {}) const;

  /** Submit one training request on behalf of this User. The model must be a
   * prepared training model of this Runtime; the spec must be bounded and
   * valid; generation, conversation and stream options are rejected and remote
   * cancellation is always enabled. Every rejection happens before anything is
   * sent. */
  RequestHandle request(TrainingRequest training) const;

  /** Submit one complete video with a single result and cancellation handle. */
  RequestHandle request(wan::VideoRequest video) const;

  /** Submit one request and wait on behalf of this User. */
  Result run(const PreparedModel& model, const Input& input,
             const RequestOptions& options = {}) const;

  /** Open a conversation on behalf of this User using a prepared model. */
  Conversation openConversation(const PreparedModel& model,
                                const ConversationOptions& options = {}) const;

  /** Start native preparation; each handle is an independently cancellable waiter. */
  PreparationHandle prepareAsync(const std::string& modelKey = "default",
                                  const PrepareOptions& options = {}) const;

private:

  PreparedModel prepareWithSpec(const detail::FrozenConfig& frozen,
                                const std::string& modelKey,
                                const std::shared_ptr<ModelPreparationCache>& cache,
                                const PrepareOptions& options,
                                const TrainingPreparedBinding* trainingBinding = nullptr,
                                const std::string& trainingBindingDigest = {}) const;

  explicit User(std::shared_ptr<detail::RuntimeState> state,
                std::string profileName);

  void requirePreparedModel(const PreparedModel& model, const char* boundary) const;

  NativeStoredModelPreparationReceipt
  publishStoredModelImpl(detail::StoredModelPreparationOperation& operation,
    const std::string& modelKey, const ndnsf_distributed_repo::RepoArtifactTarget& repository,
    const std::filesystem::path& preparationState,
    const std::filesystem::path& privateHandleFile, const ndn::Name& legacyJournalPrefix = {}) const;

  PreparedModel
  openStoredModelImpl(detail::StoredModelPreparationOperation& operation,
    const std::string& modelKey, const std::filesystem::path& privateHandleFile,
    const ndnsf_distributed_repo::RepoArtifactTarget& repository) const;

  std::shared_ptr<detail::RuntimeState> m_state;
  std::string m_profileName;
  friend class Runtime;
};

/**
 * Configuration and ownership boundary for the prepared-model runtime.
 *
 * `open` parses and freezes operator metadata and trust-domain identity. It
 * does not read model source/catalog bytes or contact remote services. The
 * returned User is bound to the same immutable Runtime state.
 */
class Runtime
{
public:
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;
  Runtime(Runtime&&) = delete;
  Runtime& operator=(Runtime&&) = delete;

  /**
   * Open a runtime from an operator-pinned native requester-v1 file.
   *
   * The path is copied and resolved before returning. Invalid schema, trust,
   * identity, or resource limits throw DiError synchronously. No authority
   * signing key is loaded by this method.
   */
  static std::shared_ptr<Runtime> open(RuntimeConfig config);

  /** Open a Provider-only runtime without constructing a User directory. */
  static std::shared_ptr<Runtime> open(const ProviderConfig& config);

  /** Return a User bound to this Runtime's configured principal. */
  User user(UserConfig config = {});

  /** Return an opaque strategy registered by this Runtime's frozen registry. */
  std::shared_ptr<const PlacementStrategy> placementStrategy(const std::string& id) const;

  /** Return the configured Provider-only façade. */
  Provider provider(const ProviderConfig& config);
  Provider provider();

  /**
   * Close this runtime exactly once.  New operations are rejected; work
   * already registered with the Core owner is allowed to settle.  This method
   * does not block and is safe from a Core callback.
   */
  void close() noexcept;

  /**
   * Close and wait for the local Core owner to drain.  A negative timeout or
   * a call from the owner worker raises DiError; timeout returns false and may
   * be retried from another thread.
   */
  bool drain(Milliseconds timeout) const;

  /**
   * Register a non-blocking cleanup notification on the same Core barrier.
   * This method does not close the Runtime; call close() first when shutdown
   * is intended.  A notification registered while Open waits for current
   * local work to become quiescent and leaves the Runtime Open.
   * The move-only returned token only controls this notification and never
   * cancels business work.
   */
  Subscription drainAsync(Milliseconds timeout,
                           std::function<void(std::exception_ptr, bool)> callback) const;

  ~Runtime() noexcept;

private:
  explicit Runtime(std::shared_ptr<detail::RuntimeState> state);

  std::shared_ptr<detail::RuntimeState> m_state;
  friend struct detail::RuntimeTestAccess;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_RUNTIME_HPP
