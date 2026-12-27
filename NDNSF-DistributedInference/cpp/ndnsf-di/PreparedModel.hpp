#ifndef NDNSF_DI_PREPARED_MODEL_HPP
#define NDNSF_DI_PREPARED_MODEL_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/PreparedModelTypes.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ConversationTypes.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeConversationContinuation.hpp"
#include "ndn-service-framework/OperationRuntime.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di {

using Subscription = ndn_service_framework::OperationSubscription;

struct PreparedModelPackage;
class NativeInferenceClient;
class CooperativePlacementStrategy;
class User;
namespace wan { struct VideoRequest; }
struct NativeApplicationInput;
struct NativeRequestOptions;
struct NativeTrainingRequestBinding;
struct TrainingResult;
struct TrainingRequest;
struct TrainingSpec;
class CooperativeModelSplitStrategy;
class DiError;
class Conversation;
struct ConversationOptions;
namespace detail { struct RuntimeState; }
// Test-only seam used by the in-process Provider fixture.  Production callers
// obtain this binding exclusively through Runtime::prepare; the friend keeps
// the public header free of transport-specific construction APIs.
struct DiPreparedModelTestAccess;

/** An owning protected repository reference.  Construction validates only
 * canonical syntax and required metadata; authorization remains native. */
class DataRef
{
public:
  DataRef() = default;
  static DataRef fromPublishedMetadata(const std::string& canonicalReferenceJson);
  const std::string& canonicalMetadata() const noexcept { return m_canonical; }

private:
  explicit DataRef(std::string canonical)
    : m_canonical(std::move(canonical))
  {
  }
  std::string m_canonical;
  // Local serving ownership; never serialized or treated as authorization.
  std::shared_ptr<void> m_servingLease;
  friend class Input;
  friend class PreparedModel;
  friend class User;
};

/** Owning application input.  No caller buffer is borrowed by a request. */
class Input
{
public:
  static Input inlineBytes(std::vector<std::uint8_t> payload,
                           std::vector<std::uint8_t> applicationOptions = {});
  static Input text(std::string utf8);
  static Input repository(DataRef reference,
                          std::vector<std::uint8_t> applicationOptions = {});

private:
  enum class Kind { InlineBytes, Text, Repository };
  Kind m_kind = Kind::InlineBytes;
  std::vector<std::uint8_t> m_payload;
  std::vector<std::uint8_t> m_applicationOptions;
  std::string m_text;
  DataRef m_reference;

  friend class PreparedModel;
  friend struct TrainingResult;
};

class PlacementStrategy
{
public:
  PlacementStrategy() = delete;

private:
  explicit PlacementStrategy(std::shared_ptr<const CooperativePlacementStrategy> strategy,
                             std::shared_ptr<void> runtimeBinding = {})
    : m_strategy(std::move(strategy)), m_runtimeBinding(std::move(runtimeBinding))
  {
  }
  std::shared_ptr<const CooperativePlacementStrategy> m_strategy;
  std::shared_ptr<void> m_runtimeBinding;
  friend class Runtime;
  friend class PreparedModel;
};

struct GenerationOptions
{
  std::size_t maxNewTokens = 32;
};

struct StreamOptions
{
  bool enabled = true;
  bool allowReplacement = false;
  std::uint8_t maxReplacements = 0;
  // Bounded silence budget while a Provider performs post-Selection
  // material fetch and runner assembly before publishing the first event.
  std::uint32_t interestLifetimeMs = 500;
  std::uint8_t maxEventRetries = 3;
};

/** Request options projected from the verified model package. */
struct RequestOptions
{
  std::chrono::milliseconds timeout{30'000};
  std::chrono::milliseconds ackTimeout{5'000};
  std::shared_ptr<const PlacementStrategy> placement;
  /** Optional absolute Provider identities to pin native selection. */
  std::vector<std::string> providerNames;
  std::string applicationRequestId;
  std::string outputMode = "FULL";
  std::optional<GenerationOptions> generation;
  std::optional<StreamOptions> stream;
  /** Optional request-owned observations; has no protocol or cache authority. */
  std::shared_ptr<class NativeWorkStatistics> workStatistics;
  /** Publish larger encoded inputs as service-protected Data for this request.
   * Applies to full-result requests using Input::inlineBytes, with or without progress.
   */
  std::optional<std::size_t> maxInlineInputBytes;
  /** Require a signed segment manifest for every multi-segment remote tensor. */
  bool requireTensorSegmentManifests = false;
  /** Optional requester-local affinity for placement among currently eligible offers. */
  std::map<std::string, std::string> preferredProvidersByRole;
  /** Establish the native cancellation scope for a non-conversation operation. */
  bool enableRemoteCancellation = false;
};

/** Requester-owned expectation used to validate one encoded training result.
 * Every value is derived from the prepared training package and the sealed
 * request description; nothing here comes from the Provider. */
struct TrainingResultExpectation
{
  struct Parameter
  {
    std::string name;
    std::vector<std::int64_t> shape;
  };

  std::string programDigest;
  std::string layoutDigest;
  std::string initializerDigest;
  std::string frozenBaseDigest;
  /** True when frozenBaseDigest is the program's own pinned value rather than
   *  the sealed binding's source-computed authority. A loaded result carries
   *  the sealed value, so that field is not comparable in that case. */
  bool frozenBaseFromProgram = false;
  /** Digest of the sealed training plan template the Provider reports in the
   *  result. Empty when no plan is pinned, as for a reloaded result. */
  std::string trainingPlanDigest;
  /** Total committed global steps of the sealed plan. */
  std::uint64_t totalSteps = 0;
  /** Replica count of the sealed plan. */
  std::uint64_t memberCount = 0;
  /** Save interval for newly committed versions. Zero disables saving. */
  std::uint64_t checkpointEvery = 0;
  bool expectsAdamW = false;
  bool expectsRestore = false;
  /** Encoded result bound of the request description. */
  std::uint64_t maxResultBytes = 0;
  /** Trainable parameters in training layout order. */
  std::vector<Parameter> parameters;
};

struct Result
{
  std::vector<std::uint8_t> payload;
  std::string requestId;
  std::string modelDigest;
  std::string planDigest;
  /** Present only for a training request; the sealed expectation this result
   * must satisfy. Ordinary inference results leave it empty. */
  std::shared_ptr<const TrainingResultExpectation> trainingExpectation;

  /** Validate a native float32 tensor oracle without exposing codec internals. */
  bool matchesFloat32Tensor(const std::string& tensorName,
                            const std::vector<float>& expected,
                            double tolerance) const;

  /** Check the exact shape and per-value absolute plus relative error. */
  bool matchesFloat32Tensor(const std::string& tensorName,
                            const std::vector<float>& expected,
                            const std::vector<std::int64_t>& expectedShape,
                            double absoluteTolerance, double relativeTolerance) const;

  /** Compare fixed-width rows as an unordered detection set.
   *
   * NMS emits near-tied detections whose row order may differ between two
   * otherwise identical runs. Each expected row must match one unused actual
   * row within tolerance; row order itself is not part of the contract.
   */
  bool matchesFloat32TensorRows(const std::string& tensorName,
                                const std::vector<float>& expected,
                                double tolerance, std::size_t rowWidth) const;

  /** Compare detection rows by their semantics rather than their order.
   *
   * Rows are `[x1,y1,x2,y2,score,class]` (coordinate/score columns fixed by
   * `rowWidth`). The tensor must present the exact `[1,rows,rowWidth]` shape.
   * All-zero rows are NMS padding and must match in count; effective rows match
   * by exact class, a score tolerance, a coordinate tolerance and an IoU floor.
   */
  bool matchesFloat32Detections(const std::string& tensorName,
                                const std::vector<float>& expected,
                                std::size_t rowWidth,
                                double coordinateTolerance,
                                double scoreTolerance,
                                double iouFloor) const;

  /** Validate the encoded training result against the prepared model and the
   * sealed plan of this request. Throws DiError on any mismatch. */
  TrainingResult training() const;
};

enum class RequestStatus { Pending, Succeeded, Failed, Cancelled };

struct Event
{
  std::string requestId;
  std::vector<std::uint8_t> payload;
  bool terminal = false;
  std::uint64_t sequence = 0;
};

using StreamEvent = Event;

struct RequestDiagnostics
{
  std::uint64_t observationDropped = 0;
  /** Empty unless this request attempted to confirm Provider lease release. */
  std::optional<bool> leaseDrainConfirmed;
};

/** Reliable single-cursor reader over the request's bounded event history. */
class EventReader
{
public:
  EventReader() noexcept = default;
  EventReader(EventReader&&) noexcept = default;
  EventReader& operator=(EventReader&&) noexcept = default;
  EventReader(const EventReader&) = delete;
  EventReader& operator=(const EventReader&) = delete;
  ~EventReader() noexcept;

  /** Read the next reliable stream event, using a local millisecond timeout. */
  std::optional<Event> next(std::chrono::milliseconds timeout);
  /** Return the request's remaining business deadline used by binding defaults. */
  std::chrono::milliseconds remainingTimeout() const;
  /** Register one error-first read callback; the token cancels only this read. */
  Subscription nextAsync(std::chrono::milliseconds timeout,
                          std::function<void(std::exception_ptr, std::optional<Event>)> callback);
  /** Close this reader without cancelling its request. */
  void close() noexcept;

private:
  struct State;
  explicit EventReader(std::shared_ptr<State> state)
    : m_state(std::move(state))
  {
  }
  std::shared_ptr<State> m_state;
  friend class RequestHandle;
  friend class PreparedModel;
};

/** Copyable handle for one native request operation. */
class RequestHandle
{
public:
  RequestHandle() = default;
  std::string id() const;
  RequestStatus status() const;
  /** Observe progress without consuming stream events or waiting for completion. */
  RequestProgress progress() const;
  Result result() const;
  Result result(std::chrono::milliseconds timeout) const;
  Result wait() const { return result(); }
  Result wait(std::chrono::milliseconds timeout) const { return result(timeout); }
  /** Open the single reliable reader; non-stream requests reject this call. */
  EventReader events() const;
  /** Return a copy of best-effort observation drop diagnostics. */
  RequestDiagnostics diagnostics() const;
  /** Register a reliable one-shot completion callback. */
  Subscription onCompletion(
    std::function<void(std::exception_ptr, std::optional<Result>)> callback) const;
  /** Register a bounded local result wait without cancelling the request. */
  Subscription resultAsync(
    std::chrono::milliseconds timeout,
    std::function<void(std::exception_ptr, std::optional<Result>)> callback) const;
  /** Register a best-effort diagnostic observer. */
  Subscription observe(std::function<void(const Event&)> callback) const;
  void cancel() const;
  /** Wait for request-owned cleanup while the Runtime is still open. */
  bool waitForCleanup(std::chrono::milliseconds timeout) const;

private:
  struct State;
  static RequestHandle
  startVideo(User user, wan::VideoRequest request,
             std::shared_ptr<ndn_service_framework::OperationRuntime> runtime,
             std::function<bool()> isRuntimeOpen, std::shared_ptr<void> admission);
  explicit RequestHandle(std::shared_ptr<State> state)
    : m_state(std::move(state))
  {
  }
  std::shared_ptr<State> m_state;
  friend class PreparedModel;
  friend class User;
};

/** Receipt for one caller's preparation operation. */
struct PreparationReceipt
{
  enum class Origin { CacheHit, JoinedInFlight, Fetched, Refreshed };
  Origin origin = Origin::Fetched;
  std::string preparationKeyDigest;
  std::string manifestDigest;
  std::chrono::milliseconds elapsed{0};
};

/** Public immutable model view bound to one verified Runtime package. */
class PreparedModel
{
public:
  PreparedModel() = delete;

  const ModelManifest& manifest() const noexcept;
  /** Service bound by the Runtime's frozen requester configuration. */
  std::string serviceName() const;
  /** Identity used by Result::modelDigest to bind the verified model intent. */
  std::string modelIntentDigest() const;
  const PreparationReceipt& receipt() const noexcept;
  ModelCapabilities capabilities() const;
  /** Maximum encoded input or result accepted by the verified adapter. */
  std::size_t maxPayloadBytes() const;
  /** Training binding when this view was created by User::prepareTraining;
   * empty for ordinary inference preparation. */
  const std::optional<TrainingPreparedBinding>& trainingBinding() const noexcept;

private:
  // A prepared view owns its lazily materialized native client while the
  // application owns the view. Runtime's registry is deliberately weak so
  // cache eviction can release catalog/source bytes once all views and
  // handles are gone; copies of one view share this binding.
  struct ClientState
  {
    mutable std::mutex mutex;
    std::shared_ptr<NativeInferenceClient> client;
  };

  using ClientFactory = std::function<std::shared_ptr<NativeInferenceClient>(
    const std::shared_ptr<const PreparedModelPackage>&)>;
  PreparedModel(std::shared_ptr<const PreparedModelPackage> package,
                PreparationReceipt receipt, std::shared_ptr<void> lease = {},
                ClientFactory clientFactory = {});

  NativeApplicationInput encodeInput(const Input& input) const;
  std::vector<std::int64_t> conversationInputTokens(const Input& input) const;
  NativeRequestOptions projectOptions(const RequestOptions& options) const;
  RequestHandle requestInternal(Input input, const RequestOptions& options) const;
  RequestHandle requestInternal(Input input, const RequestOptions& options,
                                std::optional<NativeConversationContinuation> continuation) const;
  /** Training submission owned by one request. The binding is derived from this
   * package and the caller's spec; the splitter stays the prepared package's
   * default until the native client installs the training replica strategy. */
  struct TrainingSubmission
  {
    std::shared_ptr<const NativeTrainingRequestBinding> binding;
    std::shared_ptr<const TrainingResultExpectation> expectation;
    std::optional<std::string> programMaterial;
  };
  RequestHandle requestInternal(Input input, const RequestOptions& options,
                                std::optional<NativeConversationContinuation> continuation,
                                std::optional<TrainingSubmission> training) const;
  /** Submit one training request through the maintained native request path. */
  RequestHandle requestTrainingInternal(const TrainingSpec& spec,
                                        const NativeRequestOptions& options,
                                        std::shared_ptr<const PlacementStrategy> placement = {}) const;
  Conversation openConversationInternal(const ConversationOptions& options) const;

  std::shared_ptr<const PreparedModelPackage> m_package;
  PreparationReceipt m_receipt;
  std::shared_ptr<void> m_lease;
  ClientFactory m_clientFactory;
  std::shared_ptr<ClientState> m_clientState;
  friend class ModelPreparationCache;
  friend class Conversation;
  friend class User;
  friend struct DiPreparedModelTestAccess;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_PREPARED_MODEL_HPP
