#ifndef NDN_SERVICE_FRAMEWORK_COMMON_HPP
#define NDN_SERVICE_FRAMEWORK_COMMON_HPP

#define BOOST_BIND_NO_PLACEHOLDERS

#include "ProducerSignerPolicy.hpp"
#include "segment-manifest.hpp"
#include "trust-schema-resources.hpp"

#include <iostream>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <thread>
#include <utility>
#include <stdexcept>
#include <system_error>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <deque>
#include <list>
#include <vector>
#include <ndn-cxx/face.hpp>
#include <ndn-svs/svspubsub.hpp>
#include <ndn-svs/security-options.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/validator-config.hpp>
#include <ndn-cxx/security/verification-helpers.hpp>
#include <ndn-cxx/security/validation-policy-signed-interest.hpp>
#include <ndn-cxx/security/certificate.hpp>
#include "ndn-cxx/security/certificate-fetcher-from-network.hpp"
#include "ndn-cxx/security/interest-signer.hpp"
#include <unordered_map>
#include <ndn-cxx/data.hpp>
#include <ndn-cxx/interest.hpp>
#include "ndn-cxx/util/logger.hpp"
#include <ndn-cxx/util/regex.hpp>
#include "ndn-cxx/util/time.hpp"
#include "ndn-cxx/util/random.hpp"
#include "ndn-cxx/util/scheduler.hpp"

#include <ndn-cxx/encoding/block-helpers.hpp>

#include <ndn-cxx/util/segment-fetcher.hpp>
#include <ndn-cxx/util/segmenter.hpp>
#include "ndn-cxx/ims/in-memory-storage-fifo.hpp"

#include <nac-abe/consumer.hpp>
#include <nac-abe/producer.hpp>
#include <nac-abe/cache-producer.hpp>

#include <ndnsd/discovery/service-discovery.hpp>

#include <map>
#include <mutex>
#include <atomic>

#include <boost/asio/thread_pool.hpp>
#include <boost/asio/post.hpp>
#include <boost/bimap/bimap.hpp>
#include <boost/bimap/unordered_set_of.hpp>
#include <boost/bimap.hpp>
#include <boost/bimap/set_of.hpp>
#include <boost/bimap/multiset_of.hpp>

#include "NDNSFThreadPool.hpp"

// #define USE_TIMESTAMP


namespace ndn_service_framework{
    namespace test {
      struct InvocationNamesOracle;
      struct ProducerPacketValidationOracle;
    }

  /** Give the SDK separate mutable KeyChain state while retaining the same signing identity. */
  ndn::svs::SecurityOptions
  makeSvsSigningOptions(ndn::KeyChain& applicationKeys,
                         const ndn::security::Certificate& certificate);

  /**
   * Create the SVS PubSub through the configured transport owner.
   *
   * The returned object owns its transport resources.  With
   * NDNSF_SVS_ISOLATED_TRANSPORT=1, application callbacks run on @p face's I/O
   * context while SVS network and timer work runs on a private Face and thread;
   * destruction stops and joins that thread before releasing the PubSub and its
   * transport Face.  The caller must keep @p face and its I/O context alive
   * until the returned object is destroyed.  An unset or "0" value selects the
   * original single-Face constructor.  "1" requires a library whose
   * seven-argument SVSPubSub(..., applicationIo) constructor was detected at
   * configure time and otherwise fails at construction.
   */
  std::shared_ptr<ndn::svs::SVSPubSub>
  makeSvsTransportPubSub(const ndn::Name& group, const ndn::Name& node, ndn::Face& face,
                         ndn::svs::UpdateCallback onUpdate,
                         const ndn::svs::SVSPubSubOptions& options,
                         const ndn::svs::SecurityOptions& security);

  class MessageValidator;

  /** Configure the SVS validators with the same trust schema as the application.
   *  Explicitly isolated validation keeps segmented application Data on the
   *  application's validator.
   */
  void
  configureSvsValidation(ndn::svs::SecurityOptions& security, ndn::Face& applicationFace,
                         const std::string& trustSchema,
                         const std::shared_ptr<MessageValidator>& applicationValidator);

  /** Configured ndn-cxx validation with pinned, currently valid trust anchors. */
  class TrustSchemaValidator : public ndn::security::Validator
  {
  public:
    using CommandInterestOptions = ndn::ValidatorConfig::CommandInterestOptions;
    using SignedInterestOptions = ndn::ValidatorConfig::SignedInterestOptions;

    explicit
    TrustSchemaValidator(ndn::Face& face,
                         const CommandInterestOptions& commandOptions = {},
                         const SignedInterestOptions& signedOptions = {});

    explicit
    TrustSchemaValidator(std::unique_ptr<ndn::security::CertificateFetcher> fetcher,
                         const CommandInterestOptions& commandOptions = {},
                         const SignedInterestOptions& signedOptions = {});

    enum class FastValidateOutcome
    {
      Accepted,
      Rejected,
      Fallback
    };

    void
    load(const std::string& filename);

    void
    load(const std::string& input, const std::string& filename);

    /** Fast-path verification for non-certificate Data against compiled pinned rules.
     *  Preserves full per-packet cryptographic signature verification, validity-period
     *  checks and reload fencing; returns Fallback for any rule or signer not statically
     *  proven equivalent to ValidationPolicyConfig. */
    FastValidateOutcome
    tryFastValidateData(const ndn::Data& data,
                        ndn::security::ValidationError& error) const;
  };

  /** Load fixed file/base64 anchors; reject permissive or expired configurations. */
  void
  loadTrustSchema(TrustSchemaValidator& validator, const std::string& filename);

    ndn::KeyType
    getCertificateKeyType(const ndn::security::Certificate& cert);

    ndn::security::Certificate
    getEcdsaSigningCertificateOrFallback(ndn::KeyChain& keyChain,
                                         const ndn::security::Certificate& fallbackCert);

    ndn::security::Certificate
    getRsaEncryptionCertificateOrThrow(ndn::KeyChain& keyChain,
                                       const ndn::security::Certificate& identityHintCert);

    ndn::security::Certificate
    getRsaEncryptionCertificateOrThrow(const ndn::security::Certificate& identityHintCert);

    ndn::security::SigningInfo
    makeEcdsaPreferredSigningInfo(ndn::KeyChain& keyChain,
                                  const ndn::Name& identityName);

    void
    signDataEcdsaPreferred(ndn::KeyChain& keyChain,
                           ndn::Data& data,
                           const ndn::Name& identityName);

    /** Apply validated NDNSF environment overrides to SVS PubSub options. */
    void
    configureSvsPubSubOptionsFromEnvironment(ndn::svs::SVSPubSubOptions& options);

    enum class SelectionExecutionState
    {
        Unknown,
        Received,
        Queued,
        Running,
        Completed,
        Failed,
        Rejected,
        Expired,
        Cancelled,
    };

    struct CollaborationMemberStatus
    {
        ndn::Name providerName;
        ndn::Name serviceName;
        ndn::Name requestId;
        std::string selectionDigest;
        std::string role;
        std::string operationId;
        std::string operation;
        std::string state = "QUEUED";
        std::string reasonCode;
        std::string message;
        uint64_t attempt = 1;
        uint64_t epoch = 1;
        uint64_t sequence = 1;
        bool progressKnown = false;
        double progress = 0.0;
        uint64_t createdAtMs = 0;
        uint64_t updatedAtMs = 0;
        uint64_t expiresAtMs = 0;
        std::string detailsSchema;
        ndn::Buffer detailsPayload;
    };

    struct SelectionExecutionStatus
    {
        ndn::Name providerName;
        ndn::Name serviceName;
        ndn::Name requestId;
        std::string selectionDigest;
        SelectionExecutionState state = SelectionExecutionState::Unknown;
        std::string message;
        ndn::Name responseName;
        uint64_t receivedAtUs = 0;
        uint64_t queuedAtUs = 0;
        uint64_t runningAtUs = 0;
        uint64_t completedAtUs = 0;
        uint64_t updatedAtUs = 0;
        // Canonical SelectionDecisionReceipt wire bytes. The enclosing exact-
        // name status Data is Provider-signed, so the receipt is authenticated
        // without introducing unsolicited push traffic.
        ndn::Buffer decisionReceipt;
        std::vector<CollaborationMemberStatus> memberStatuses;
    };

    const char*
    selectionExecutionStateToString(SelectionExecutionState state);

    SelectionExecutionState
    selectionExecutionStateFromString(const std::string& state);

    struct HybridCryptoCounters
    {
        std::atomic<uint64_t> hybrid_key_epoch_created{0};
        std::atomic<uint64_t> hybrid_key_rotation_age{0};
        std::atomic<uint64_t> hybrid_key_rotation_uses{0};
        std::atomic<uint64_t> nac_abe_key_wrap_count{0};
        std::atomic<uint64_t> nac_abe_key_unwrap_count{0};
        std::atomic<uint64_t> symmetric_encrypt_count{0};
        std::atomic<uint64_t> symmetric_decrypt_count{0};
        std::atomic<uint64_t> key_cache_hit_count{0};
        std::atomic<uint64_t> key_cache_miss_count{0};
        std::atomic<uint64_t> auth_decrypt_failure_count{0};
        std::atomic<uint64_t> user_token_symmetric_encrypt_count{0};
        std::atomic<uint64_t> user_token_symmetric_decrypt_count{0};
        std::atomic<uint64_t> provider_token_symmetric_encrypt_count{0};
        std::atomic<uint64_t> provider_token_symmetric_decrypt_count{0};
        std::atomic<uint64_t> legacy_token_nac_abe_encrypt_count{0};
        std::atomic<uint64_t> legacy_token_nac_abe_decrypt_count{0};
    };

    class SerializedWorkerQueue
    {
    public:
        explicit SerializedWorkerQueue(std::string name, size_t maxQueueSize = 1024)
            : m_name(std::move(name))
            , m_maxQueueSize(maxQueueSize == 0 ? 1 : maxQueueSize)
            , m_worker([this] { run(); })
        {
        }

        ~SerializedWorkerQueue()
        {
            shutdown();
        }

        SerializedWorkerQueue(const SerializedWorkerQueue&) = delete;
        SerializedWorkerQueue& operator=(const SerializedWorkerQueue&) = delete;

        bool
        post(std::function<void()> task)
        {
            if (!task) {
                return false;
            }

            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_stopping || m_tasks.size() >= m_maxQueueSize) {
                    return false;
                }
                m_tasks.emplace_back(std::move(task));
            }
            m_cv.notify_one();
            return true;
        }

        void
        shutdown()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_stopping) {
                    return;
                }
                m_stopping = true;
            }
            m_cv.notify_one();
            if (m_worker.joinable()) {
                m_worker.join();
            }
        }

    private:
        void
        run()
        {
            while (true) {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_cv.wait(lock, [this] {
                        return m_stopping || !m_tasks.empty();
                    });
                    if (m_stopping && m_tasks.empty()) {
                        return;
                    }
                    task = std::move(m_tasks.front());
                    m_tasks.pop_front();
                }

                try {
                    task();
                }
                catch (const std::exception& e) {
                    NDN_LOG_ERROR(m_name << " task failed: " << e.what());
                }
                catch (...) {
                    NDN_LOG_ERROR(m_name << " task failed with unknown exception");
                }
            }
        }

    private:
        NDN_LOG_MEMBER_DECL();
        std::string m_name;
        size_t m_maxQueueSize;
        std::mutex m_mutex;
        std::condition_variable m_cv;
        std::deque<std::function<void()>> m_tasks;
        bool m_stopping = false;
        std::thread m_worker;
    };

    class BoundedWorkerPool
    {
    public:
        explicit BoundedWorkerPool(std::string name, size_t maxQueueSize = 1024)
            : m_name(std::move(name))
            , m_maxQueueSize(maxQueueSize == 0 ? 1 : maxQueueSize)
        {
        }

        ~BoundedWorkerPool()
        {
            shutdown();
        }

        BoundedWorkerPool(const BoundedWorkerPool&) = delete;
        BoundedWorkerPool& operator=(const BoundedWorkerPool&) = delete;

        void
        setThreadCount(size_t threadCount)
        {
            std::lock_guard<std::mutex> lifecycleLock(m_lifecycleMutex);
            {
                std::lock_guard lock(m_mutex);
                if (!m_source.expired()) {
                    throw std::logic_error("cannot resize an executor with an attached work source");
                }
            }
            stopWorkers();
            std::lock_guard<std::mutex> lock(m_mutex);
            m_workers.reserve(threadCount);
            m_threadCount = threadCount;
            m_stopping = false;
        }

        size_t
        getThreadCount() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_threadCount;
        }

        size_t
        getStartedThreadCount() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_workers.size();
        }

        size_t
        getQueueSize() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_tasks.size();
        }

        bool
        isCurrentThread() const noexcept
        {
            return currentPool() == this;
        }

        bool
        post(std::function<void()> task, bool allowGrowth = true)
        {
            return tryPost(task, allowGrowth);
        }

        /** Consume task only when the bounded queue accepts it. */
        bool
        tryPost(std::function<void()>& task, bool allowGrowth = true);

        using WorkDeadline = std::chrono::steady_clock::time_point;
        using WorkSource = std::function<WorkDeadline()>;

        struct AttachedSource
        {
            explicit AttachedSource(WorkSource run)
                : run(std::move(run))
            {
            }

            WorkSource run;
            WorkDeadline deadline = WorkDeadline::max();
            bool notified = false;
            std::atomic_bool polling{false};
        };

        /** Attach one bounded application queue to a running serial executor.
         * The source supplies its next wake time and owns all its work items. */
        std::shared_ptr<AttachedSource>
        attachSource(WorkSource run)
        {
            if (!run || !isCurrentThread()) {
                throw std::logic_error("work source requires its serial executor");
            }
            auto source = std::make_shared<AttachedSource>(std::move(run));
            std::lock_guard lock(m_mutex);
            if (m_stopping || m_threadCount != 1 || !m_source.expired()) {
                throw std::logic_error("worker pool cannot attach another work source");
            }
            m_source = source;
            return source;
        }

        void
        notifySource(const std::shared_ptr<AttachedSource>& source)
        {
            {
                std::lock_guard lock(m_mutex);
                source->notified = true;
                source->polling.store(false, std::memory_order_relaxed);
            }
            m_cv.notify_one();
        }

        bool
        reserveContinuation()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stopping || m_threadCount == 0 ||
                m_tasks.size() + m_reservedContinuations >= m_maxQueueSize) {
                return false;
            }
            ++m_reservedContinuations;
            return true;
        }

        void
        releaseContinuation()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                --m_reservedContinuations;
            }
            m_cv.notify_all();
        }

        using ContinuationTask = std::list<std::function<void()>>;

        void
        postContinuation(ContinuationTask& task)
        {
            bool finishingShutdown;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_tasks.splice(m_tasks.end(), task);
                interruptSourcePoll();
                --m_reservedContinuations;
                finishingShutdown = m_stopping && m_reservedContinuations == 0;
            }
            if (finishingShutdown) m_cv.notify_all();
            else m_cv.notify_one();
        }

        void
        shutdown()
        {
            std::lock_guard<std::mutex> lifecycleLock(m_lifecycleMutex);
            stopWorkers();
        }

    private:
        void
        interruptSourcePoll()
        {
            if (auto source = m_source.lock()) {
                source->polling.store(false, std::memory_order_relaxed);
            }
        }

        void
        stopWorkers()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_stopping && m_workers.empty()) {
                    return;
                }
                m_stopping = true;
                interruptSourcePoll();
            }
            m_cv.notify_all();
            for (auto& worker : m_workers) {
                if (worker.joinable()) {
                    worker.join();
                }
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_workers.clear();
                m_threadCount = 0;
            }
        }

        void
        run()
        {
            bool preferSource = false;
            while (true) {
                std::function<void()> task;
                std::shared_ptr<AttachedSource> source;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    bool mayPoll = true;
                    for (;;) {
                        if (m_stopping && m_tasks.empty() && m_reservedContinuations == 0) return;
                        source = m_source.lock();
                        if (source && (source->notified || source->deadline <= std::chrono::steady_clock::now()) &&
                            (preferSource || m_tasks.empty())) {
                            source->notified = false;
                            break;
                        }
                        const auto deadline = source ? source->deadline : WorkDeadline::max();
                        if (mayPoll && source && deadline != WorkDeadline::max() &&
                            deadline > std::chrono::steady_clock::now() && m_tasks.empty() &&
                            !m_stopping) {
                            // Give a pending source one short chance to receive its I/O
                            // completion before parking the existing serial worker.
                            mayPoll = false;
                            const auto until = std::min(
                                deadline, std::chrono::steady_clock::now() +
                                std::chrono::microseconds(250));
                            source->polling.store(true, std::memory_order_relaxed);
                            lock.unlock();
                            while (source->polling.load(std::memory_order_relaxed) &&
                                   std::chrono::steady_clock::now() < until) {
                            }
                            lock.lock();
                            source->polling.store(false, std::memory_order_relaxed);
                            source.reset();
                            continue;
                        }
                        source.reset();
                        if (!m_tasks.empty()) {
                            task = std::move(m_tasks.front());
                            m_tasks.pop_front();
                            break;
                        }
                        if (deadline == WorkDeadline::max()) m_cv.wait(lock);
                        else m_cv.wait_until(lock, deadline);
                    }
                    ++m_activeCount;
                }

                const auto previousPool = currentPool();
                currentPool() = this;
                auto deadline = WorkDeadline::max();
                try {
                    if (source) deadline = source->run();
                    else task();
                }
                catch (const std::exception& e) {
                    NDN_LOG_ERROR(m_name << " task failed: " << e.what());
                }
                catch (...) {
                    NDN_LOG_ERROR(m_name << " task failed with unknown exception");
                }
                currentPool() = previousPool;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (source) source->deadline = deadline;
                    --m_activeCount;
                }
                preferSource = !source;
            }
        }

        static const BoundedWorkerPool*&
        currentPool() noexcept
        {
            static thread_local const BoundedWorkerPool* pool = nullptr;
            return pool;
        }

    private:
        NDN_LOG_MEMBER_DECL();
        std::string m_name;
        size_t m_maxQueueSize;
        std::mutex m_lifecycleMutex;
        mutable std::mutex m_mutex;
        std::condition_variable m_cv;
        ContinuationTask m_tasks;
        std::weak_ptr<AttachedSource> m_source;
        std::vector<std::thread> m_workers;
        size_t m_threadCount = 0;
        size_t m_activeCount = 0;
        size_t m_reservedContinuations = 0;
        bool m_stopping = true;
    };

    inline bool
    BoundedWorkerPool::tryPost(std::function<void()>& task, bool allowGrowth)
    {
        if (!task) return false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stopping || m_threadCount == 0 ||
                m_tasks.size() + m_reservedContinuations >= m_maxQueueSize) {
                return false;
            }
            // Bootstrap an empty pool even when this caller requests reuse only.
            if ((allowGrowth || m_workers.empty()) && m_workers.size() < m_threadCount &&
                m_activeCount + m_tasks.size() >= m_workers.size()) {
                try {
                    m_workers.emplace_back([this] { run(); });
                }
                catch (const std::system_error& e) {
                    NDN_LOG_ERROR(m_name << " could not start a worker: " << e.what());
                    return false;
                }
            }
            m_tasks.emplace_back(std::move(task));
            interruptSourcePoll();
        }
        m_cv.notify_one();
        return true;
    }

    class OptionalServiceDiscovery
    {
    public:
        using Details = ndnsd::discovery::Details;
        using Callback = std::function<void(const Details&)>;

        OptionalServiceDiscovery() = default;

        OptionalServiceDiscovery(const ndn::Name& groupPrefix,
                                 const ndn::Name& identity,
                                 ndn::Face& face,
                                 ndn::KeyChain& keyChain,
                                 Callback callback)
        {
            enable(groupPrefix, identity, face, keyChain, std::move(callback));
        }

        void enable(const ndn::Name& groupPrefix,
                    const ndn::Name& identity,
                    ndn::Face& face,
                    ndn::KeyChain& keyChain,
                    Callback callback)
        {
            m_discovery = std::make_unique<ndnsd::discovery::ServiceDiscovery>(
                groupPrefix, identity, face, keyChain, std::move(callback));
        }

        bool isEnabled() const
        {
            return static_cast<bool>(m_discovery);
        }

        void publishServiceDetail(const Details& details)
        {
            if (m_discovery) {
                m_discovery->publishServiceDetail(details);
            }
        }

        std::map<std::string, Details>
        getReceivedServiceDetails() const
        {
            if (m_discovery) {
                return m_discovery->getReceivedServiceDetails();
            }
            return {};
        }

    private:
        std::unique_ptr<ndnsd::discovery::ServiceDiscovery> m_discovery;
    };

    class MessageValidator : public ndn::svs::BaseValidator,
                             public std::enable_shared_from_this<MessageValidator>
    {
        friend struct ServiceProviderTestAccess;
        friend struct test::ProducerPacketValidationOracle;
        struct ValidationTiming
        {
            static std::shared_ptr<ValidationTiming> make(const ndn::Data& data,
                                                    const char* role = "outer");
            void entered();
            void returned();
            void finished();

            std::string name;
            // A wire digest, because an outer Data and its inner encapsulated Data can
            // share one name. Without it the two are indistinguishable in the record and
            // their validation order cannot be read.
            std::string digest;
            // Which validator ran: "outer" for the publication validator, "inner" for the
            // encapsulated one. The entry point determines it, so the record can separate
            // the two approvals of one delivery decision.
            const char* role = "outer";
            uint64_t id = 0;
            uint64_t queuedNs = 0;
            uint64_t enteredNs = 0;
            uint64_t enteredCpuNs = 0;
        };
    public:
        MessageValidator(std::string trustSchemaPath,
                         std::optional<ndn::Name> = std::nullopt,
                         ndn::Face* callbackFace = nullptr)
            : m_validator(makeCertificateFetcher(m_face, callbackFace),
                         makeCommandInterestOptions(), makeSignedInterestOptions()),
              m_producerSigners(trustSchemaPath + ".producer-signers"),
              m_callbackIo(callbackFace == nullptr
                             ? nullptr
                             : &callbackFace->getIoContext())
        {
            loadTrustSchema(m_validator, trustSchemaPath);
        }

        size_t
        getFailureCountForTesting() const
        {
            return m_failureCount.load();
        }

        /**
         * @brief Return the configured ndn-cxx validator used by the normal
         *        trust-schema validation path.
         *
         * SegmentFetcher accepts ndn::security::Validator rather than the
         * ndn-svs BaseValidator interface implemented by MessageValidator.
         * Exposing this reference keeps segmented retrieval on the same
         * configured trust schema instead of falling back to ValidatorNull.
         */
        TrustSchemaValidator&
        getConfiguredValidatorForSegmentFetcher() noexcept
        {
            return m_validator;
        }

        /** Namespace permission check after configured cryptographic validation.
         * This does not authorize service execution or key access. */
        bool
        isProducerSignerAuthorized(const ndn::Data& data, const ndn::Name& producer) const
        {
            return m_producerSigners.allowsValidatedSigner(data, producer);
        }

        /** Bounded original-wire validation with the configured trust and namespace policy.
         * Call outside the callback Face thread. A certificate binds its exact subject;
         * successful validation seeds a candidate, never a new trust anchor. The shared
         * validator must outlive admission; queued callbacks retain their own lease.
         * This grants neither service permission nor storage/execution authority. */
        bool
        validateProducerPacketWireUntil(const std::vector<uint8_t>& wire,
          const ndn::Name& producer, std::chrono::steady_clock::time_point deadline);

        /** Validate a manifest root against the normal scheme and capture its live trust fence. */
        void
        validateManifestRoot(const ndn::Data& data, const SegmentManifestScope& scope,
          std::function<void(std::optional<ValidatedManifestRoot>)> completed);

        /** Await root validation on a handler worker with the shared Producer admission budget. */
        std::optional<ValidatedManifestRoot>
        validateManifestRootUntil(const std::vector<uint8_t>& wire,
          const SegmentManifestScope& scope, std::chrono::steady_clock::time_point deadline);

        void
        stopProducerPacketValidation() noexcept;

        /**
         * @brief Validate Data through the configured trust schema only.
         *
         * Authority material and ordinary application Data use the same
         * configured trust anchors, certificate validation and name rules.
         * Local PIB certificates are candidates, never trust anchors.
         */
        void
        validateWithConfiguredTrustSchema(
          const ndn::Data& data,
          const ndn::security::DataValidationSuccessCallback& successCb,
          const ndn::security::DataValidationFailureCallback& failureCb)
        {
            if (m_callbackIo != nullptr) {
                if (auto self = weak_from_this().lock()) {
                    auto ownedData = data;
                    auto ownedSuccessCb = successCb;
                    auto ownedFailureCb = failureCb;
                    boost::asio::post(
                      *m_callbackIo,
                      [self, data = std::move(ownedData),
                       success = std::move(ownedSuccessCb),
                       failure = std::move(ownedFailureCb)]() mutable {
                        self->validateConfiguredDataOnFace(
                          data, std::move(success), std::move(failure));
                      });
                    return;
                }
            }
            validateConfiguredDataOnFace(data, successCb, failureCb);
        }

        /**
         * @brief Asynchronously validate @p data
         *
         * @note @p successCb and @p failureCb must not be nullptr
         */
        void
        validate(const ndn::Data &data,
                 const ndn::security::DataValidationSuccessCallback &successCb,
                 const ndn::security::DataValidationFailureCallback &failureCb) override
        {
            validateData(data, successCb, failureCb);
        }

        void
        validateData(
          const ndn::Data& data,
          const ndn::security::DataValidationSuccessCallback& successCb,
          const ndn::security::DataValidationFailureCallback& failureCb)
        {
            // ndn-svs may invoke its validator from parallel Sync workers,
            // while CertificateFetcherFromNetwork completes on the Face
            // io_context. The configured validator and validation states are owned
            // by that Face thread; starting them concurrently from workers can
            // corrupt the stored completion callback. Marshal the entire
            // validation entry back to the Face event loop and own every input
            // until it runs there.
            if (m_callbackIo != nullptr) {
                if (auto self = weak_from_this().lock()) {
                    auto ownedData = data;
                    auto ownedSuccessCb = successCb;
                    auto ownedFailureCb = failureCb;
                    auto timing = ValidationTiming::make(data);
                    boost::asio::post(
                      *m_callbackIo,
                      [self, data = std::move(ownedData),
                       success = std::move(ownedSuccessCb),
                       failure = std::move(ownedFailureCb), timing]() mutable {
                        if (timing) {
                            timing->entered();
                            auto originalSuccess = std::move(success);
                            auto originalFailure = std::move(failure);
                            success = [timing, originalSuccess](const ndn::Data& validated) {
                                timing->finished();
                                if (originalSuccess) originalSuccess(validated);
                            };
                            failure = [timing, originalFailure](const ndn::Data& rejected,
                                const ndn::security::ValidationError& error) {
                                timing->finished();
                                if (originalFailure) originalFailure(rejected, error);
                            };
                        }
                        self->validateDataOnFace(
                          data, std::move(success), std::move(failure));
                        if (timing) timing->returned();
                      });
                    return;
                }
            }
            // Fallback when there is no callback executor or no shared owner: this
            // path also bypasses the traced post above, so record it here or the
            // validation count would miss it.
            auto timing = ValidationTiming::make(data);
            ndn::security::DataValidationSuccessCallback tracedSuccess = successCb;
            ndn::security::DataValidationFailureCallback tracedFailure = failureCb;
            if (timing) {
                timing->entered();
                tracedSuccess = [timing, original = successCb](const ndn::Data& validated) {
                    timing->finished();
                    if (original) original(validated);
                };
                tracedFailure = [timing, original = failureCb](const ndn::Data& rejected,
                    const ndn::security::ValidationError& error) {
                    timing->finished();
                    if (original) original(rejected, error);
                };
            }
            validateDataOnFace(data, std::move(tracedSuccess), std::move(tracedFailure));
            if (timing) timing->returned();
        }

        void
        validateDataOnFace(
          const ndn::Data& data,
          ndn::security::DataValidationSuccessCallback successCb,
          ndn::security::DataValidationFailureCallback failureCb)
        {
            // This callback runs on the Face executor after configured
            // cryptographic validation. A versioned invocation assembly
            // keeps one signer identity.
            const auto owner = weak_from_this().lock();
            // Every escaping callback below retains the shared owner.
            successCb = [owner, this, admittedSuccess = std::move(successCb),
                         failureCb](const ndn::Data& validated) {
                if (!acceptValidatedInvocationSegmentSigner(validated)) {
                    ++m_failureCount;
                    dispatchValidationCallback("segment signer rejection", failureCb,
                        validated, ndn::security::ValidationError(
                        ndn::security::ValidationError::POLICY_ERROR,
                        "invocation segment signer conflict or binding capacity exhausted"));
                    return;
                }
                dispatchValidationCallback("validated Data", admittedSuccess, validated);
            };
            const auto sigType = data.getSignatureType();
            if ((sigType != ndn::tlv::SignatureSha256WithRsa &&
                 sigType != ndn::tlv::SignatureSha256WithEcdsa) ||
                !data.getSignatureInfo().hasKeyLocator()) {
                ndn::security::ValidationError error(
                    ndn::security::ValidationError::MALFORMED_SIGNATURE,
                    "Data must have an RSA/ECDSA signature with KeyLocator");
                NDN_LOG_ERROR("MessageValidator Data validation failed name="
                              << data.getName()
                              << " reason=" << error);
                ++m_failureCount;
                dispatchValidationCallback("malformed Data", failureCb, data, error);
                return;
            }
            // Validation may complete only after one or more network
            // certificate fetches.  Own the callbacks for that asynchronous
            // lifetime; retaining references to validateData() parameters
            // makes them dangle as soon as this function returns.
            if (!owner) {
                ++m_failureCount;
                dispatchValidationCallback("missing validator owner", failureCb,
                    data, ndn::security::ValidationError(
                    ndn::security::ValidationError::IMPLEMENTATION_ERROR,
                    "network Data validation requires a shared MessageValidator owner"));
                return;
            }
            ndn::security::ValidationError fastError(
                ndn::security::ValidationError::NO_ERROR);
            const auto fastOutcome = m_validator.tryFastValidateData(data, fastError);
            if (fastOutcome == TrustSchemaValidator::FastValidateOutcome::Accepted) {
                NDN_LOG_DEBUG(
                  "MessageValidator Data validated through compiled trust schema fast path "
                  "name=" << data.getName());
                dispatchValidationCallback("validated Data", successCb, data);
                return;
            }
            if (fastOutcome == TrustSchemaValidator::FastValidateOutcome::Rejected) {
                NDN_LOG_ERROR("MessageValidator Data validation failed name="
                              << data.getName()
                              << " reason=" << fastError);
                ++m_failureCount;
                dispatchValidationCallback("rejected Data", failureCb, data, fastError);
                return;
            }
            m_validator.validate(
                data,
                [owner, success = std::move(successCb)]
                (const ndn::Data& validatedData)
                {
                    NDN_LOG_DEBUG(
                      "MessageValidator Data validated through configured validator "
                      "name=" << validatedData.getName());
                    owner->dispatchValidationCallback(
                        "validated Data", success, validatedData);
                },
                [owner, failure = std::move(failureCb)](
                    const ndn::Data& failedData,
                    const ndn::security::ValidationError& error)
                {
                    NDN_LOG_ERROR("MessageValidator Data validation failed name="
                                  << failedData.getName()
                                  << " reason=" << error);
                    ++owner->m_failureCount;
                    owner->dispatchValidationCallback(
                        "rejected Data", failure, failedData, error);
                });
        }

        /**
         * @brief Asynchronously validate @p interest
         *
         * @note @p successCb and @p failureCb must not be nullptr
         */
        void
        validate(const ndn::Interest &interest,
                 const ndn::security::InterestValidationSuccessCallback &successCb,
                 const ndn::security::InterestValidationFailureCallback &failureCb) override
        {
            // SVS V2 carries the state vector in the signed Interest itself, so it
            // must pass the configured validator before the core merges that state.
            // V3 validation enters through validateData() instead.
            auto owner = weak_from_this().lock();
            if (!owner) {
                ++m_failureCount;
                dispatchValidationCallback("missing validator owner", failureCb, interest,
                    ndn::security::ValidationError(
                        ndn::security::ValidationError::IMPLEMENTATION_ERROR,
                        "signed Interest validation requires a shared MessageValidator owner"));
                return;
            }
            m_validator.validate(
                interest,
                [owner, success = std::move(successCb)]
                (const ndn::Interest& validated) {
                    owner->dispatchValidationCallback("validated Interest", success, validated);
                },
                [owner, failure = std::move(failureCb)]
                (const ndn::Interest& failed,
                 const ndn::security::ValidationError& error) {
                    NDN_LOG_ERROR("MessageValidator Interest validation failed name="
                                  << failed.getName() << " reason=" << error);
                    ++owner->m_failureCount;
                    owner->dispatchValidationCallback(
                        "rejected Interest", failure, failed, error);
                });
        }

    private:
        friend class EncapsulatedMessageValidator;

        template<typename Callback, typename... Args>
        void
        dispatchValidationCallback(const char* kind, const Callback& callback,
                                   Args&&... args)
        {
            if (!callback) {
                return;
            }
            try {
                callback(std::forward<Args>(args)...);
            }
            catch (const std::exception& error) {
                NDN_LOG_ERROR("MessageValidator callback failed kind=" << kind
                              << " reason=" << error.what());
            }
            catch (...) {
                NDN_LOG_ERROR("MessageValidator callback failed kind=" << kind
                              << " reason=unknown exception");
            }
        }

        void validateEncapsulatedData(
          const ndn::Data& data,
          const ndn::security::DataValidationSuccessCallback& success,
          const ndn::security::DataValidationFailureCallback& failure)
        {
            // SVS may immediately process mappings after this callback. Keep
            // its small cached packet ready without changing general callback
            // ordering or running validation concurrently from workers.
            if (m_callbackIo && m_callbackIo->get_executor().running_in_this_thread() &&
                data.wireEncode().size() <= 4096) {
                // This fast path bypasses validateData, which is where the validation
                // count diagnostic records. Without a record here an encapsulated
                // object validated on the Face would not appear in the count at all,
                // so a repeated validation could not be seen.
                auto timing = ValidationTiming::make(data, "inner");
                ndn::security::DataValidationSuccessCallback tracedSuccess = success;
                ndn::security::DataValidationFailureCallback tracedFailure = failure;
                if (timing) {
                    timing->entered();
                    tracedSuccess = [timing, original = success](const ndn::Data& validated) {
                        timing->finished();
                        if (original) original(validated);
                    };
                    tracedFailure = [timing, originalFailure = failure](const ndn::Data& rejected,
                        const ndn::security::ValidationError& error) {
                        timing->finished();
                        if (originalFailure) originalFailure(rejected, error);
                    };
                }
                validateDataOnFace(data, std::move(tracedSuccess), std::move(tracedFailure));
                if (timing) timing->returned();
                return;
            }
            validateData(data, success, failure);
        }

    public:
        std::shared_ptr<ndn::svs::BaseValidator> makeEncapsulatedValidator();

    private:
        void
        validateConfiguredDataOnFace(
          const ndn::Data& data,
          ndn::security::DataValidationSuccessCallback successCb,
          ndn::security::DataValidationFailureCallback failureCb)
        {
            const auto owner = weak_from_this().lock();
            if (!owner) {
                ++m_failureCount;
                dispatchValidationCallback("missing validator owner", failureCb,
                    data, ndn::security::ValidationError(
                    ndn::security::ValidationError::IMPLEMENTATION_ERROR,
                    "configured Data validation requires a shared MessageValidator owner"));
                return;
            }
            ndn::security::ValidationError fastError(
                ndn::security::ValidationError::NO_ERROR);
            const auto fastOutcome = m_validator.tryFastValidateData(data, fastError);
            if (fastOutcome == TrustSchemaValidator::FastValidateOutcome::Accepted) {
                NDN_LOG_DEBUG(
                  "MessageValidator configured Data validated through compiled trust schema fast path "
                  "name=" << data.getName());
                dispatchValidationCallback("validated Data", successCb, data);
                return;
            }
            if (fastOutcome == TrustSchemaValidator::FastValidateOutcome::Rejected) {
                NDN_LOG_ERROR("MessageValidator Data validation failed name="
                              << data.getName()
                              << " reason=" << fastError);
                ++m_failureCount;
                dispatchValidationCallback("rejected Data", failureCb, data, fastError);
                return;
            }
            auto ownedSuccessCb = std::move(successCb);
            auto ownedFailureCb = std::move(failureCb);
            m_validator.validate(
              data,
              [owner, success = std::move(ownedSuccessCb)](
                const ndn::Data& validatedData) {
                  owner->dispatchValidationCallback(
                      "validated Data", success, validatedData);
              },
              [owner, failure = std::move(ownedFailureCb)](
                const ndn::Data& failedData,
                const ndn::security::ValidationError& error) {
                  ++owner->m_failureCount;
                  owner->dispatchValidationCallback(
                      "rejected Data", failure, failedData, error);
              });
        }

        static std::unique_ptr<ndn::security::CertificateFetcher>
        makeCertificateFetcher(ndn::Face& fallbackFace, ndn::Face* callbackFace);

        static ndn::security::ValidatorConfig::CommandInterestOptions
        makeCommandInterestOptions()
        {
            ndn::security::ValidatorConfig::CommandInterestOptions options;
            // ValidatorConfig includes the legacy command-interest policy
            // inside the signed-interest policy. That policy treats V03 signed
            // Interests as stop-and-wait command Interests and records one
            // last timestamp per signer. SVS Sync Interests are not
            // stop-and-wait; they can be multicast and delivered out of order.
            // Disable only the last-timestamp record while retaining the
            // normal timestamp grace-period sanity check.
            options.maxRecords = 0;
            return options;
        }

        static ndn::security::ValidatorConfig::SignedInterestOptions
        makeSignedInterestOptions()
        {
            ndn::security::ValidatorConfig::SignedInterestOptions options;
            // SVS Sync Interests are multicast realtime signals. They can be
            // delivered out of order even when each signer produces monotonic
            // timestamps, so timestamp-order replay checks cause false drops
            // under high publication rates. Keep nonce replay protection and
            // normal trust-schema/signature validation.
            options.shouldValidateTimestamps = false;
            options.shouldValidateNonces = true;
            options.maxNonceRecordCount = 10000;
            return options;
        }

    private:
        friend struct test::InvocationNamesOracle;
        bool acceptValidatedInvocationSegmentSigner(const ndn::Data& data)
        {
            const auto& name = data.getName();
            if (data.getContentType() == ndn::tlv::Data || !data.getFinalBlock() ||
                !data.getFinalBlock()->isSegment() || name.size() < 2 ||
                !name[-1].isSegment() || !name[-2].isVersion()) return true;
            const auto base = name.getPrefix(-1);
            const auto now = std::chrono::steady_clock::now();
            for (auto it = m_invocationSegmentSigners.begin(); it != m_invocationSegmentSigners.end();) {
                if (now - it->second.second >= std::chrono::minutes(5)) it = m_invocationSegmentSigners.erase(it);
                else ++it;
            }
            ndn::Name signer;
            try {
                const auto& key = data.getSignatureInfo().getKeyLocator().getName();
                signer = ndn::security::isValidKeyName(key) ?
                    ndn::security::extractIdentityFromKeyName(key) :
                    ndn::security::extractIdentityFromCertName(key);
            }
            catch (const std::exception&) { return false; }
            const auto existing = m_invocationSegmentSigners.find(base);
            if (existing != m_invocationSegmentSigners.end()) {
                if (existing->second.first != signer) return false;
                existing->second.second = now;
                return true;
            }
            try {
                if (!m_producerSigners.findValidatedInvocationProducer(data)) return true;
            }
            catch (const std::exception&) { return false; }
            if (m_invocationSegmentSigners.size() >= 4096) return false;
            m_invocationSegmentSigners.emplace(base, std::make_pair(signer, now));
            return true;
        }

    private:
        NDN_LOG_MEMBER_DECL();
        struct ProducerPacketValidationControl
        {
          std::mutex mutex;
          std::condition_variable wake;
          bool stopping = false;
          size_t outstanding = 0;
        };
        template<typename Result, typename Start>
        Result
        validateOriginalWireUntil(const std::vector<uint8_t>& wire,
          std::chrono::steady_clock::time_point deadline, Start&& start);
        std::shared_ptr<ProducerPacketValidationControl> m_producerPacketValidationControl =
          std::make_shared<ProducerPacketValidationControl>();
        ndn::Face m_face;
        TrustSchemaValidator m_validator;
        ProducerSignerPolicy m_producerSigners;
        // Face-thread owned; idle expiry bounds retention, admission never
        // evicts active original-packet signer evidence.
        std::map<ndn::Name, std::pair<ndn::Name, std::chrono::steady_clock::time_point>>
            m_invocationSegmentSigners;
        boost::asio::io_context* m_callbackIo = nullptr;
        std::atomic<size_t> m_failureCount{0};
    };

    /**
     * A signer using an ndn-cxx keychain instance
     */
    class CommandInterestSigner : public ndn::svs::BaseSigner
    {
    public:
        explicit CommandInterestSigner(ndn::security::KeyChain &keyChain)
            : m_keyChain(keyChain),
              m_signer(m_keyChain)
        {
        }

        void
        sign(ndn::Interest &interest) const override
        {
            std::lock_guard<std::mutex> lock(m_signerMutex);
            m_signer.makeSignedInterest(interest, signingInfo,
                            ndn::security::InterestSigner::SigningFlags::WantNonce |
                            ndn::security::InterestSigner::SigningFlags::WantTime);
        }

        void
        sign(ndn::Data &data) const override
        {
            m_keyChain.sign(data, signingInfo);
        }

    private:
        ndn::security::KeyChain &m_keyChain;
        mutable std::mutex m_signerMutex;
        mutable ndn::security::InterestSigner m_signer;
    };

}

#endif
