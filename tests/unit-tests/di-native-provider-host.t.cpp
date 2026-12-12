/* spec182 T009-A/T009-B/T009-C: Spec182Registration + Spec182SharedLease +
 * Spec182ProviderHost frozen selectors.
 *
 * Registration 全部通过真实注册（addScopedService/addScopedCollaborationHandler）
 * 与 V2 request/selection 投递驱动：真实 inline/worker dispatch、真实 Face
 * 完成路径、真实 cleanup，不以独立 bool 代替。六 selector 对应
 * specs/182-native-di-python-bindings/contracts/native-provider-lifecycle-design.md
 * 六路径 gate 表（Selection/ack/finish/cleanup）。
 *
 * SharedLease 三个 selector 通过真实 ExecutionLeaseService::handle + wire
 * （encode/decode）驱动共享 host state：双 target 争同槽、跨 target
 * 非 Prepare 操作拒绝、target 关闭后执行中槽不被提前释放。
 *
 * ProviderHost 通过真实 Core scoped registration 驱动
 * NativeInferenceProvider（CD-014）host surface：双 target 共享固定 lease
 * 入口与 host 一致性 fence、duplicate/close/re-register、stop 的幂等 fence、
 * close 后新 request 不再建立 pending、固定 lease 入口在 target close 与
 * re-serve 后仍对 sibling/新 target 真实路由（wire 级深度断言见
 * Spec182ProviderHost 内固定入口真实 dispatch；collab handler 真实执行与
 * 真实 NFD 多入口留 T016）。
 */

#include "NDNSF-DistributedInference/cpp/ndnsf-di/ExecutionLeaseService.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceProvider.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"

#include "tests/unit-tests/generic-dynamic-api-fixture.hpp"
#include "tests/integration-tests/isolated-test-trust.hpp"

#include <boost/asio/post.hpp>
#include <ndn-cxx/util/signal/scoped-connection.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>

namespace ndn_service_framework::test {

namespace {

template <typename Predicate>
bool
waitUntil(Predicate&& predicate, std::chrono::milliseconds timeout)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

ndn::Buffer
makeRequestWire(const std::string& payload)
{
  const auto request = makeRequestMessageWithUserToken(payload);
  const auto requestBlock = request.WireEncode();
  return ndn::Buffer(requestBlock.data(), requestBlock.size());
}

// request 与其 wire 同源返回：token 播种与 accept 注入必须携带同一个
// user token（m_useTokens 默认 true，user token 进 replay hash；默认
// fixture token 是常量，多个 accept 必须显式取不同 user token）。
std::pair<RequestMessage, ndn::Buffer>
makeAuthenticatedRequestWire(const std::string& payload,
                             const std::string& userToken)
{
  const auto request = makeRequestMessageWithUserToken(payload, userToken);
  const auto requestBlock = request.WireEncode();
  return {request, ndn::Buffer(requestBlock.data(), requestBlock.size())};
}

ServiceProvider::AckStrategyHandler
makeAcceptingAckHandler()
{
  return ServiceProvider::AckStrategyHandler(
    [] (const RequestMessage&) {
      ServiceProvider::AckDecision decision;
      decision.status = true;
      decision.message = "accept";
      return decision;
    });
}

ServiceProvider::RequestHandler
makeCountingRequestHandler(std::atomic<int>& executions)
{
  return ServiceProvider::RequestHandler(
    [&executions] (const ndn::Name&, const ndn::Name&, const ndn::Name&,
                   const ndn::Name&, const RequestMessage&) {
      ++executions;
      ResponseMessage response;
      response.setStatus(true);
      return response;
    });
}

// Enter through the actual decrypted-request boundary. ACK admission commits are posted to
// the Face even with a zero-sized handler pool; observing pending fixture data is insufficient.
// Callers that need completed admission must pump the Face and observe the real binding.
void
injectRequest(ServiceProvider& provider,
              const ndn::Name& requesterName,
              const ndn::Name& serviceName,
              const ndn::Name& requestId,
              const ndn::Buffer& requestWire)
{
  provider.OnRequestDecryptionSuccessCallbackV2(
    requesterName, serviceName, requestId, requestWire);
}

// 解码 selection 并计算其 digest（dispatch 的 status 按 digest 记账）。
std::string
selectionDigestFor(const ndn::Buffer& selection)
{
  ServiceSelectionMessage selectionMessage;
  auto [ok, block] = ndn::Block::fromBuffer(
    ndn::span<const uint8_t>(selection.data(), selection.size()));
  if (!ok || !selectionMessage.WireDecode(block)) {
    return std::string();
  }
  return computeSelectionDigest(selectionMessage);
}

// Collaboration dispatch 是 protected；子类暴露受控测试入口（样板同
// generic-dynamic-api-collaboration-status.t.cpp）。
class RegistrationCollabProvider : public LocalServiceProvider
{
public:
  using LocalServiceProvider::LocalServiceProvider;

  bool hasAcceptedRegistrationForTest(const ndn::Name& requester,
                                      const ndn::Name& service,
                                      const ndn::Name& request)
  {
    const auto key = ndn::Name(requester).append(service).append(request);
    std::lock_guard<std::mutex> lock(m_pendingRequestMutex);
    const auto found = m_pendingRegistrationStates.find(key);
    return found != m_pendingRegistrationStates.end() && found->second != nullptr;
  }

  // 排队一个哨兵任务；等它执行完即此前 post 到 handler pool 的任务
  // （例如异步 decode + accept commit）都已同步完成。
  void drainHandlerWorker()
  {
    auto drained = std::make_shared<std::promise<void>>();
    auto ready = drained->get_future();
    BOOST_REQUIRE(m_handlerPool.post([drained] { drained->set_value(); }));
    BOOST_REQUIRE(ready.wait_for(std::chrono::seconds(1)) ==
                  std::future_status::ready);
  }

  bool postHandlerForTest(std::function<void()> task)
  {
    return m_handlerPool.post(std::move(task));
  }

  void setProviderLifecycleForTest(const ndn::Name& requestId, const ndn::Name& serviceName,
                                  ProviderRequestLifecycleState state)
  {
    updateProviderRequestLifecycleState(requestId, serviceName, state);
  }

  void armCollaborationDeadline(const ndn::Name& requesterName, const ndn::Name& serviceName,
                                const ndn::Name& requestId)
  {
    setPendingRequestTimeoutGrace(ndn::time::milliseconds::zero());
    schedulePendingRequestCleanup(ndn::Name(requesterName).append(serviceName).append(requestId),
                                  ndn::time::milliseconds(500), true);
  }

  void dispatchCollabForTest(const ndn::Name& requesterName,
                             const ndn::Name& requestId,
                             const ndn::Name& serviceName,
                             const ndn::Name& requestPayload,
                             const std::string& role,
                             const std::string& selectionDigest,
                             const ndn::Buffer& assignmentPayload = {},
                             std::map<KeyScope, ndn::Name> scopeKeyDataNames = {})
  {
    auto request = makeRequestMessageWithUserToken(requestPayload.toUri());
    ServiceProvider::CollaborationAssignment assignment;
    assignment.role = role;
    assignment.service = serviceName;
    assignment.assignmentPayload = assignmentPayload;
    assignment.selectionDigest = selectionDigest;
    assignment.scopeKeyDataNames = std::move(scopeKeyDataNames);
    BOOST_REQUIRE(dispatchCollaborationExecutionAsync(
      requesterName, identity, serviceName, requestId,
      request, std::move(assignment), selectionDigest));
  }
};

void
waitForRegistrationAcceptance(RegistrationCollabProvider& provider, ndn::DummyClientFace& face,
                              const ndn::Name& requester, const ndn::Name& service,
                              const ndn::Name& request)
{
  BOOST_REQUIRE(waitUntil([&] {
    pumpFace(face, ndn::time::milliseconds(1));
    return provider.hasAcceptedRegistrationForTest(requester, service, request);
  }, std::chrono::seconds(2)));
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec182Registration)

// Selector 1 (ack 窗口): ack 决策已由真实 ack worker 作出、commit 尚未落
// 入 Face 时 close。closed gate 必须把 commit 降级为负路径：pending 不
// store、request handler 不执行。
BOOST_AUTO_TEST_CASE(Spec182RegistrationCloseBeforeAckFinish)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-reg-close-before-ack",
                                   "tpm-memory:spec182-reg-close-before-ack");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec182/user/alice");
  const ndn::Name providerName("/spec182/provider/host-close-ack");
  const ndn::Name serviceName("/Inference/Spec182RegistrationA");
  const ndn::Name requestId("/request/close-before-ack-finish");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-close-ack"));
  LocalServiceProvider provider(face,
                                ndn::Name("/spec182/group"),
                                providerCert,
                                aaCert);
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  std::atomic<int> ackHandlerCalls{0};
  std::atomic<int> requestHandlerCalls{0};
  provider.setAckThreads(1);
  ServiceProvider::ServiceRegistration handle = provider.addScopedService(
    serviceName,
    ServiceProvider::AckStrategyHandler(
      [&] (const RequestMessage&) {
        ++ackHandlerCalls;
        // 拉开决策与 commit 之间的真实窗口：主线程在 worker 睡醒前 close。
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        ServiceProvider::AckDecision decision;
        decision.status = true;
        decision.message = "accept";
        return decision;
      }),
    makeCountingRequestHandler(requestHandlerCalls),
    ServiceProvider::ServiceInvocationMode::NormalOnly);

  const auto requestWire = makeRequestWire("payload-before-close");
  injectRequest(provider, requesterName, serviceName, requestId, requestWire);

  // ack worker 已进入 handler（决策途中）-> close 先于 commit。
  BOOST_REQUIRE(waitUntil([&] {
    pumpFace(face, ndn::time::milliseconds(1));
    return ackHandlerCalls.load() == 1;
  }, std::chrono::seconds(5)));
  handle.close();
  BOOST_CHECK(handle.closed());
  // close() 消耗 handle（RAII 释放语义）；注册代次已随 entry 关闭。
  BOOST_CHECK(!handle.valid());

  // worker 睡醒后把 commit post 到 Face；pump 执行它（closed gate 命中）。
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  pumpFace(face, ndn::time::milliseconds(800));

  BOOST_CHECK(!provider.hasPendingRequestForTokenTest(
    requesterName, serviceName, requestId));
  BOOST_CHECK_EQUAL(requestHandlerCalls.load(), 0);
}

BOOST_AUTO_TEST_CASE(Spec194AsyncAckCarriesOuterIdentityAndCancelsOnRegistrationClose)
{
  ndn::security::KeyChain keyChain("pib-memory:spec194-async-ack",
                                   "tpm-memory:spec194-async-ack");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec194/user/alice");
  const ndn::Name providerName("/spec194/provider/async-ack");
  const ndn::Name serviceName("/Inference/Spec194AsyncAck");
  const ndn::Name requestId("/request/spec194-async-ack");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec194/aa-async-ack"));
  RegistrationCollabProvider provider(face, ndn::Name("/spec194/group"),
                                      providerCert, aaCert);
  provider.applyPermissionResponse(
    makePermissionResponse(providerName, tlv::ProviderPermission,
                           providerName, serviceName));
  provider.setAckThreads(0);
  provider.setHandlerThreads(1);
  auto handlerThread = std::make_shared<std::promise<std::thread::id>>();
  auto expectedThread = handlerThread->get_future();
  BOOST_REQUIRE(provider.postHandlerForTest([handlerThread] {
    handlerThread->set_value(std::this_thread::get_id());
  }));
  BOOST_REQUIRE(expectedThread.wait_for(std::chrono::seconds(1)) == std::future_status::ready);

  std::mutex completionMutex;
  std::thread::id ackThread;
  std::optional<ServiceProvider::AckRequestContext> observedContext;
  ServiceProvider::AsyncAckCompletion retainedCompletion;
  auto handle = provider.addScopedAsyncCollaborationHandler(
    serviceName, std::vector<CollaborationRole>{},
    ServiceProvider::AsyncAckStrategyHandler(
      [&] (const ServiceProvider::AckRequestContext& context,
           const RequestMessage&, ServiceProvider::AsyncAckCompletion complete) {
        std::lock_guard<std::mutex> lock(completionMutex);
        ackThread = std::this_thread::get_id();
        observedContext = context;
        retainedCompletion = std::move(complete);
      }),
    ServiceProvider::CollaborationHandler(
      [] (ServiceProvider::CollaborationContext&, const RequestMessage&) {}));

  injectRequest(provider, requesterName, serviceName, requestId,
                makeRequestWire("spec194-async-ack"));
  BOOST_REQUIRE(waitUntil([&] {
    pumpFace(face, ndn::time::milliseconds(1));
    std::lock_guard<std::mutex> lock(completionMutex);
    return observedContext.has_value() && static_cast<bool>(retainedCompletion);
  }, std::chrono::seconds(2)));

  ServiceProvider::AckRequestContext context;
  ServiceProvider::AsyncAckCompletion complete;
  {
    std::lock_guard<std::mutex> lock(completionMutex);
    context = *observedContext;
    complete = retainedCompletion;
    BOOST_CHECK(ackThread == expectedThread.get());
  }
  BOOST_CHECK(context.requesterIdentity == requesterName);
  BOOST_CHECK(context.serviceName == serviceName);
  BOOST_CHECK(context.requestId == requestId);
  BOOST_CHECK_EQUAL(context.registrationGeneration, handle.generation());
  BOOST_CHECK(context.deadline > std::chrono::steady_clock::now());
  BOOST_CHECK(!context.isCancelled());

  handle.close();
  BOOST_CHECK(context.isCancelled());
  ServiceProvider::AckDecision accepted;
  accepted.status = true;
  accepted.message = "late async completion";
  complete(accepted);
  complete(accepted);
  pumpFace(face, ndn::time::milliseconds(50));
  BOOST_CHECK(!provider.hasPendingRequestForTokenTest(
    requesterName, serviceName, requestId));
}

BOOST_AUTO_TEST_CASE(Spec194AsyncAckDeadlineCompletesAndCancelsRetainedHandler)
{
  ndn::security::KeyChain keyChain("pib-memory:spec194-async-ack-deadline",
                                   "tpm-memory:spec194-async-ack-deadline");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec194/user/deadline");
  const ndn::Name providerName("/spec194/provider/async-ack-deadline");
  const ndn::Name serviceName("/Inference/Spec194AsyncAckDeadline");
  const ndn::Name requestId("/request/spec194-async-ack-deadline");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec194/aa-async-ack-deadline"));
  RegistrationCollabProvider provider(face, ndn::Name("/spec194/group"),
                                      providerCert, aaCert);
  provider.applyPermissionResponse(
    makePermissionResponse(providerName, tlv::ProviderPermission,
                           providerName, serviceName));
  provider.setAckThreads(1);

  std::mutex completionMutex;
  std::optional<ServiceProvider::AckRequestContext> observedContext;
  ServiceProvider::AsyncAckCompletion retainedCompletion;
  auto handle = provider.addScopedAsyncCollaborationHandler(
    serviceName, std::vector<CollaborationRole>{},
    ServiceProvider::AsyncAckStrategyHandler(
      [&] (const ServiceProvider::AckRequestContext& context,
           const RequestMessage&, ServiceProvider::AsyncAckCompletion complete) {
        std::lock_guard<std::mutex> lock(completionMutex);
        observedContext = context;
        retainedCompletion = std::move(complete);
      }),
    ServiceProvider::CollaborationHandler(
      [] (ServiceProvider::CollaborationContext&, const RequestMessage&) {}));

  injectRequest(provider, requesterName, serviceName, requestId,
                makeRequestWire("spec194-async-ack-deadline"));
  BOOST_REQUIRE(waitUntil([&] {
    pumpFace(face, ndn::time::milliseconds(1));
    std::lock_guard<std::mutex> lock(completionMutex);
    return observedContext.has_value() && static_cast<bool>(retainedCompletion);
  }, std::chrono::seconds(2)));

  ServiceProvider::AckRequestContext context;
  ServiceProvider::AsyncAckCompletion complete;
  {
    std::lock_guard<std::mutex> lock(completionMutex);
    context = *observedContext;
    complete = retainedCompletion;
  }
  BOOST_CHECK(!context.isCancelled());
  const auto latestExpected = context.deadline + std::chrono::milliseconds(100);
  while (!context.isCancelled() &&
         std::chrono::steady_clock::now() < latestExpected) {
    pumpFace(face, ndn::time::milliseconds(20));
  }
  const auto completedAt = std::chrono::steady_clock::now();
  BOOST_CHECK(context.isCancelled());
  BOOST_CHECK(completedAt >= context.deadline);
  BOOST_CHECK(completedAt <= latestExpected);
  complete(ServiceProvider::AckDecision{});
  pumpFace(face, ndn::time::milliseconds(50));
  BOOST_CHECK(!provider.hasPendingRequestForTokenTest(
    requesterName, serviceName, requestId));
}

BOOST_AUTO_TEST_CASE(Spec194AsyncAckCompletionAfterProviderDestructionIsSafe)
{
  ndn::security::KeyChain keyChain("pib-memory:spec194-async-ack-destroyed",
                                   "tpm-memory:spec194-async-ack-destroyed");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec194/user/destroyed");
  const ndn::Name providerName("/spec194/provider/async-ack-destroyed");
  const ndn::Name serviceName("/Inference/Spec194AsyncAckDestroyed");
  const ndn::Name requestId("/request/spec194-async-ack-destroyed");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec194/aa-async-ack-destroyed"));
  ServiceProvider::AsyncAckCompletion retainedCompletion;
  {
    RegistrationCollabProvider provider(face, ndn::Name("/spec194/group"),
                                        providerCert, aaCert);
    provider.applyPermissionResponse(
      makePermissionResponse(providerName, tlv::ProviderPermission,
                             providerName, serviceName));
    provider.setAckThreads(1);

    std::mutex completionMutex;
    bool handlerEntered = false;
    auto handle = provider.addScopedAsyncCollaborationHandler(
      serviceName, std::vector<CollaborationRole>{},
      ServiceProvider::AsyncAckStrategyHandler(
        [&] (const ServiceProvider::AckRequestContext&,
             const RequestMessage&, ServiceProvider::AsyncAckCompletion complete) {
          std::lock_guard<std::mutex> lock(completionMutex);
          handlerEntered = true;
          retainedCompletion = std::move(complete);
        }),
      ServiceProvider::CollaborationHandler(
        [] (ServiceProvider::CollaborationContext&, const RequestMessage&) {}));

    injectRequest(provider, requesterName, serviceName, requestId,
                  makeRequestWire("spec194-async-ack-destroyed"));
    BOOST_REQUIRE(waitUntil([&] {
      pumpFace(face, ndn::time::milliseconds(1));
      std::lock_guard<std::mutex> lock(completionMutex);
      return handlerEntered && static_cast<bool>(retainedCompletion);
    }, std::chrono::seconds(2)));
  }

  BOOST_REQUIRE(static_cast<bool>(retainedCompletion));
  ServiceProvider::AckDecision late;
  late.status = true;
  late.message = "completion after provider destruction";
  retainedCompletion(std::move(late));
  pumpFace(face, ndn::time::milliseconds(50));
  BOOST_CHECK(true);
}

BOOST_AUTO_TEST_CASE(Spec194AsyncAckLateSuccessAfterFaceDeadlineIsNegative)
{
  ndn::security::KeyChain keyChain("pib-memory:spec194-async-ack-late",
                                   "tpm-memory:spec194-async-ack-late");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec194/user/late");
  const ndn::Name providerName("/spec194/provider/async-ack-late");
  const ndn::Name serviceName("/Inference/Spec194AsyncAckLate");
  const ndn::Name requestId("/request/spec194-async-ack-late");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec194/aa-async-ack-late"));
  RegistrationCollabProvider provider(face, ndn::Name("/spec194/group"),
                                      providerCert, aaCert);
  provider.applyPermissionResponse(
    makePermissionResponse(providerName, tlv::ProviderPermission,
                           providerName, serviceName));
  provider.setAckThreads(1);

  std::mutex completionMutex;
  std::optional<ServiceProvider::AckRequestContext> observedContext;
  ServiceProvider::AsyncAckCompletion retainedCompletion;
  auto handle = provider.addScopedAsyncCollaborationHandler(
    serviceName, std::vector<CollaborationRole>{},
    ServiceProvider::AsyncAckStrategyHandler(
      [&] (const ServiceProvider::AckRequestContext& context,
           const RequestMessage&, ServiceProvider::AsyncAckCompletion complete) {
        std::lock_guard<std::mutex> lock(completionMutex);
        observedContext = context;
        retainedCompletion = std::move(complete);
      }),
    ServiceProvider::CollaborationHandler(
      [] (ServiceProvider::CollaborationContext&, const RequestMessage&) {}));

  std::optional<RequestAckMessage> observedAck;
  provider.setLocalPublicationHandler(
    [&] (const ndn::Name&, const ndn::Buffer& wire) {
      auto [ok, block] = ndn::Block::fromBuffer(
        ndn::span<const std::uint8_t>(wire.data(), wire.size()));
      if (ok) {
        RequestAckMessage ack;
        if (ack.WireDecode(block))
          observedAck = std::move(ack);
      }
    });
  injectRequest(provider, requesterName, serviceName, requestId,
                makeRequestWire("spec194-async-ack-late"));
  BOOST_REQUIRE(waitUntil([&] {
    pumpFace(face, ndn::time::milliseconds(1));
    std::lock_guard<std::mutex> lock(completionMutex);
    return observedContext.has_value() && static_cast<bool>(retainedCompletion);
  }, std::chrono::seconds(2)));

  ServiceProvider::AckRequestContext context;
  ServiceProvider::AsyncAckCompletion complete;
  {
    std::lock_guard<std::mutex> lock(completionMutex);
    context = *observedContext;
    complete = retainedCompletion;
  }
  std::this_thread::sleep_until(context.deadline + std::chrono::milliseconds(20));
  ServiceProvider::AckDecision lateSuccess;
  lateSuccess.status = true;
  lateSuccess.message = "late success must be rejected";
  complete(std::move(lateSuccess));

  pumpFace(face, ndn::time::milliseconds(50));
  BOOST_REQUIRE(observedAck);
  BOOST_CHECK(!observedAck->getStatus());
  BOOST_CHECK(context.isCancelled());
}

BOOST_AUTO_TEST_CASE(Spec194AsyncAckLocalPublicationCanDestroyProvider)
{
  ndn::security::KeyChain keyChain("pib-memory:spec194-async-ack-local-destroy",
                                   "tpm-memory:spec194-async-ack-local-destroy");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec194/user/local-destroy");
  const ndn::Name providerName("/spec194/provider/async-ack-local-destroy");
  const ndn::Name serviceName("/Inference/Spec194AsyncAckLocalDestroy");
  const ndn::Name requestId("/request/spec194-async-ack-local-destroy");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(
    keyChain, ndn::Name("/spec194/aa-async-ack-local-destroy"));
  auto provider = std::make_unique<RegistrationCollabProvider>(
    face, ndn::Name("/spec194/group"), providerCert, aaCert);
  provider->applyPermissionResponse(
    makePermissionResponse(providerName, tlv::ProviderPermission,
                           providerName, serviceName));
  provider->setAckThreads(1);
  auto handle = provider->addScopedAsyncCollaborationHandler(
    serviceName, std::vector<CollaborationRole>{},
    ServiceProvider::AsyncAckStrategyHandler(
      [] (const ServiceProvider::AckRequestContext&,
          const RequestMessage&, ServiceProvider::AsyncAckCompletion complete) {
        ServiceProvider::AckDecision decision;
        decision.status = true;
        decision.message = "accept before local publication";
        complete(std::move(decision));
      }),
    ServiceProvider::CollaborationHandler(
      [] (ServiceProvider::CollaborationContext&, const RequestMessage&) {}));

  std::atomic<bool> publicationEntered{false};
  provider->setLocalPublicationHandler(
    [&] (const ndn::Name&, const ndn::Buffer&) {
      publicationEntered.store(true, std::memory_order_release);
      provider.reset();
    });
  injectRequest(*provider, requesterName, serviceName, requestId,
                makeRequestWire("spec194-async-ack-local-destroy"));

  BOOST_REQUIRE(waitUntil([&] {
    pumpFace(face, ndn::time::milliseconds(10));
    return publicationEntered.load(std::memory_order_acquire);
  }, std::chrono::seconds(2)));
  BOOST_CHECK(!provider);
}

// Selector 2 (selection 换代窗口, worker 面): 真实 accept 把 R1 绑定到
// gen1；close + 同名重注册为 gen2 后，R1 的旧 selection 必须被拒绝——
// 绑定保留在 pending cleanup 边界内，dispatch 在 worker 路径入口拒绝。
BOOST_AUTO_TEST_CASE(Spec182RegistrationOldSelectionAfterReregister)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-reg-old-selection",
                                   "tpm-memory:spec182-reg-old-selection");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec182/user/alice");
  const ndn::Name providerName("/spec182/provider/host-old-selection");
  const ndn::Name serviceName("/Inference/Spec182RegistrationB");
  const ndn::Name requestId("/request/old-generation");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-old-selection"));
  RegistrationCollabProvider provider(face,
                                      ndn::Name("/spec182/group"),
                                      providerCert,
                                      aaCert);
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  std::atomic<int> executionsGen1{0};
  std::atomic<int> executionsGen2{0};
  provider.setHandlerThreads(1); // worker 面：dispatch 走真实 worker post 链。
  auto handle1 = provider.addScopedService(
    serviceName,
    makeAcceptingAckHandler(),
    makeCountingRequestHandler(executionsGen1),
    ServiceProvider::ServiceInvocationMode::NormalOnly);

  // 真实 accept R1：先种已知 provider token（accept commit 复用它），再
  // 投递 wire。worker 面 decode 跑在 handler pool，decode 完成后 commit
  // 经 io post 落 Face 线程——drain 只保证 decode 完成，还需泵 io 使
  // finishDecodedRequestOnEventLoop 落地（绑定写入），之后才能 close。
  const auto [request1, requestWire1] =
    makeAuthenticatedRequestWire("payload-old-generation", "spec182-user-token-gen1");
  provider.addPendingRequestForTokenTest(
    requesterName, serviceName, requestId, request1, "provider-token-gen1");
  provider.OnRequestDecryptionSuccessCallbackV2(
    requesterName, serviceName, requestId, requestWire1);
  provider.drainHandlerWorker();
  pumpFace(face, ndn::time::milliseconds(300));
  BOOST_REQUIRE(provider.hasPendingRequestForTokenTest(
    requesterName, serviceName, requestId));

  handle1.close();

  // 同名重建（addScoped 自身先 drain closed parked entry）。
  auto handle2 = provider.addScopedService(
    serviceName,
    makeAcceptingAckHandler(),
    makeCountingRequestHandler(executionsGen2),
    ServiceProvider::ServiceInvocationMode::NormalOnly);
  BOOST_CHECK(handle2.valid());
  BOOST_CHECK(!handle2.closed());

  // gen1 的旧 selection 到达 gen2 注册名：token 匹配（pending 保留在
  // close 边界内），dispatch 在 worker 路径入口被代次 fence 拒绝。
  const auto selection = makeSelectionBuffer(requestId, "provider-token-gen1");
  const auto digest = selectionDigestFor(selection);
  BOOST_REQUIRE(!digest.empty());
  provider.OnServiceSelectionMessageDecryptionSuccessCallbackV2(
    requesterName, providerName, serviceName, requestId, selection);
  SelectionExecutionStatus status;
  BOOST_REQUIRE(waitUntil(
    [&] {
      const auto found = provider.getSelectionExecutionStatus(digest);
      if (!found) return false;
      status = *found;
      return true;
    },
    std::chrono::seconds(5)));
  BOOST_CHECK_EQUAL(executionsGen1.load(), 0);
  BOOST_CHECK_EQUAL(executionsGen2.load(), 0);
  BOOST_CHECK(status.state == SelectionExecutionState::Failed);
  BOOST_CHECK(status.message.find("generation changed") != std::string::npos);
}

// Selector 3 (inline 面): 默认 pool=0 的 inline dispatch 走同一
// fencePendingRegistrationExecution gate——inline 不能绕过代次绑定。
// 正向对照：换代后同一 service 的新请求 R2 在 inline 面执行成功。
BOOST_AUTO_TEST_CASE(Spec182RegistrationInlineDispatchFence)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-reg-inline-fence",
                                   "tpm-memory:spec182-reg-inline-fence");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec182/user/alice");
  const ndn::Name providerName("/spec182/provider/host-inline-fence");
  const ndn::Name serviceName("/Inference/Spec182RegistrationC");
  const ndn::Name oldRequestId("/request/old-generation-inline");
  const ndn::Name newRequestId("/request/successor-inline");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-inline-fence"));
  RegistrationCollabProvider provider(face,
                                ndn::Name("/spec182/group"),
                                providerCert,
                                aaCert);
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  std::atomic<int> executionsGen1{0};
  std::atomic<int> executionsGen2{0};
  auto handle1 = provider.addScopedService(
    serviceName,
    makeAcceptingAckHandler(),
    makeCountingRequestHandler(executionsGen1),
    ServiceProvider::ServiceInvocationMode::NormalOnly);

  // Wait for the posted ACK commit before replacing the registration. Give R2 a distinct
  // user token so the request replay filter does not reject the independent acceptance.
  const auto [request1, requestWire1] =
    makeAuthenticatedRequestWire("payload-old-generation-inline",
                                 "spec182-user-token-old-inline");
  provider.addPendingRequestForTokenTest(
    requesterName, serviceName, oldRequestId, request1, "provider-token-old");
  injectRequest(provider, requesterName, serviceName, oldRequestId, requestWire1);
  waitForRegistrationAcceptance(provider, face, requesterName, serviceName, oldRequestId);
  BOOST_REQUIRE(provider.hasPendingRequestForTokenTest(
    requesterName, serviceName, oldRequestId));

  handle1.close();
  auto handle2 = provider.addScopedService(
    serviceName,
    makeAcceptingAckHandler(),
    makeCountingRequestHandler(executionsGen2),
    ServiceProvider::ServiceInvocationMode::NormalOnly);

  // 旧 selection 在 inline 面被同一 fence 拒（inline 不能绕过代次绑定）。
  const auto oldSelection = makeSelectionBuffer(oldRequestId, "provider-token-old");
  const auto oldDigest = selectionDigestFor(oldSelection);
  BOOST_REQUIRE(!oldDigest.empty());
  provider.OnServiceSelectionMessageDecryptionSuccessCallbackV2(
    requesterName, providerName, serviceName, oldRequestId, oldSelection);
  BOOST_CHECK_EQUAL(executionsGen1.load(), 0);
  BOOST_CHECK_EQUAL(executionsGen2.load(), 0);
  const auto rejected = provider.getSelectionExecutionStatus(oldDigest);
  BOOST_REQUIRE(rejected);
  BOOST_CHECK(rejected->state == SelectionExecutionState::Failed);
  BOOST_CHECK(rejected->message.find("generation changed") != std::string::npos);

  // 正向对照：gen2 的新请求 R2（独立 user token 的 wire）正常 accept +
  // inline 执行。
  const auto [request2, requestWire2] =
    makeAuthenticatedRequestWire("payload-successor-inline",
                                 "spec182-user-token-new-inline");
  provider.addPendingRequestForTokenTest(
    requesterName, serviceName, newRequestId, request2, "provider-token-new");
  injectRequest(provider, requesterName, serviceName, newRequestId, requestWire2);
  waitForRegistrationAcceptance(provider, face, requesterName, serviceName, newRequestId);
  BOOST_REQUIRE(provider.hasPendingRequestForTokenTest(
    requesterName, serviceName, newRequestId));
  const auto newSelection = makeSelectionBuffer(newRequestId, "provider-token-new");
  provider.OnServiceSelectionMessageDecryptionSuccessCallbackV2(
    requesterName, providerName, serviceName, newRequestId, newSelection);
  BOOST_CHECK_EQUAL(executionsGen2.load(), 1);
}

// Selector 4 (cleanup 边界, collab): role A 的 pending cleanup（真实
// cleanupPendingRequestState）不得擦除 collaboration 代次绑定；换代后
// 同一 request 的兄弟 role B dispatch 必须被 collab mismatch gate 拒绝。
BOOST_AUTO_TEST_CASE(Spec182RegistrationSiblingAfterPendingCleanup)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-reg-sibling-cleanup",
                                   "tpm-memory:spec182-reg-sibling-cleanup");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec182/user/sibling");
  const ndn::Name providerName("/spec182/provider/host-sibling-cleanup");
  const ndn::Name serviceName("/Inference/Spec182RegistrationCollabD");
  const ndn::Name requestId("/request/sibling-after-cleanup");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-sibling-cleanup"));
  RegistrationCollabProvider provider(face,
                                      ndn::Name("/spec182/group"),
                                      providerCert,
                                      aaCert);
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));
  provider.setHandlerThreads(1);

  std::atomic<int> roleACalls{0};
  std::atomic<int> roleBCalls{0};
  auto handle1 = provider.addScopedCollaborationHandler(
    serviceName,
    std::vector<CollaborationRole>{},
    makeAcceptingAckHandler(),
    ServiceProvider::CollaborationHandler(
      [&] (ServiceProvider::CollaborationContext& ctx, const RequestMessage&) {
        if (ctx.role() == "role-a") {
          ++roleACalls;
        }
        else if (ctx.role() == "role-b") {
          ++roleBCalls;
        }
      }));

  // 真实 collab dispatch role A：prepare 把 requestId -> gen1 绑定写入
  // m_collaborationRegistrationStates，worker 执行 handler。
  provider.dispatchCollabForTest(requesterName, requestId, serviceName,
                                 ndn::Name("payload-role-a"), "role-a",
                                 "sel-role-a");
  BOOST_REQUIRE(waitUntil([&] { return roleACalls.load() == 1; },
                          std::chrono::seconds(5)));

  // role A 请求生命周期结束：pending cleanup 真实函数（只擦 pending 表
  // 与 request 绑定，不擦 collab 代次绑定）。
  provider.cleanupPendingRequestStateForTest(
    requesterName, serviceName, requestId);

  // 换代后同一 request 的兄弟 role B：绑定仍在 -> mismatch 拒绝。
  handle1.close();
  auto handle2 = provider.addScopedCollaborationHandler(
    serviceName,
    std::vector<CollaborationRole>{},
    makeAcceptingAckHandler(),
    ServiceProvider::CollaborationHandler(
      [&] (ServiceProvider::CollaborationContext& ctx, const RequestMessage&) {
        if (ctx.role() == "role-b") {
          ++roleBCalls;
        }
      }));
  BOOST_CHECK(handle2.valid());
  BOOST_CHECK(!handle2.closed());

  provider.dispatchCollabForTest(requesterName, requestId, serviceName,
                                 ndn::Name("payload-role-b"), "role-b",
                                 "sel-role-b");
  BOOST_CHECK_EQUAL(roleBCalls.load(), 0);
  const auto status = provider.getSelectionExecutionStatus("sel-role-b");
  BOOST_REQUIRE(status);
  BOOST_CHECK(status->state == SelectionExecutionState::Failed);
  BOOST_CHECK(status->message.find(
                "collaboration registration generation changed") !=
              std::string::npos);
}

// Selector 5 (析构顺序): Provider 先析构、handle 后析构时，close 是
// 无害 no-op；generation 状态随 Provider 析构关闭但 handle 仍可查询。
BOOST_AUTO_TEST_CASE(Spec182RegistrationCloseAfterProviderDestruction)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-reg-close-after-dtor",
                                   "tpm-memory:spec182-reg-close-after-dtor");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName("/spec182/provider/host-dtor-order");
  const ndn::Name serviceName("/Inference/Spec182RegistrationE");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-dtor-order"));

  ServiceProvider::ServiceRegistration handle;
  BOOST_CHECK(!handle.valid());
  {
    auto provider = std::make_unique<LocalServiceProvider>(
      face,
      ndn::Name("/spec182/group"),
      providerCert,
      aaCert);
    std::atomic<int> executions{0};
    handle = provider->addScopedService(
      serviceName,
      makeAcceptingAckHandler(),
      makeCountingRequestHandler(executions),
      ServiceProvider::ServiceInvocationMode::NormalOnly);
    BOOST_CHECK(handle.valid());
    BOOST_CHECK(!handle.closed());
    provider.reset(); // Provider 先析构：关闭所有 owned registrations。
  }

  // Provider 析构关闭了注册代次；handle 仍持有 state 供 closed() 查询，
  // 但 valid()（= 可用注册）为 false。
  BOOST_CHECK(handle.closed());
  BOOST_CHECK(!handle.valid());
  BOOST_CHECK_NO_THROW(handle.close()); // 析构后 close = harmless no-op。
  BOOST_CHECK(handle.closed());
  BOOST_CHECK(!handle.valid());

  ServiceProvider::ServiceRegistration moved = std::move(handle);
  BOOST_CHECK(moved.closed());
  BOOST_CHECK(!moved.valid());
  BOOST_CHECK(!handle.valid());
  BOOST_CHECK_NO_THROW(moved.close());
  // moved 的 RAII 析构在函数作用域结束时自然发生；若其抛异常则测试失败。
}

// Selector 6 (cleanup 精确性): cleanup 一个 pendingKey 不得波及其它
// 请求。R2 的 pending 与绑定在 R1 cleanup 后必须完整：R2 selection 在
// 真实 dispatch 下执行成功，且 R1 自身已清。
BOOST_AUTO_TEST_CASE(Spec182RegistrationCleanupDoesNotEraseSuccessor)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-reg-cleanup-successor",
                                   "tpm-memory:spec182-reg-cleanup-successor");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec182/user/alice");
  const ndn::Name providerName("/spec182/provider/host-cleanup-successor");
  const ndn::Name serviceName("/Inference/Spec182RegistrationF");
  const ndn::Name firstRequestId("/request/first");
  const ndn::Name secondRequestId("/request/successor");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-cleanup-successor"));
  RegistrationCollabProvider provider(face,
                                ndn::Name("/spec182/group"),
                                providerCert,
                                aaCert);
  provider.applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           serviceName));

  std::atomic<int> executions{0};
  auto handle = provider.addScopedService(
    serviceName,
    makeAcceptingAckHandler(),
    makeCountingRequestHandler(executions),
    ServiceProvider::ServiceInvocationMode::NormalOnly);

  // R1 与 R2 先后真实 accept（R2 用独立 user token 的 wire，防 request
  // replay hash 误伤）：两个 pendingKey 各自的绑定都已写入。
  const auto [request1, requestWire1] =
    makeAuthenticatedRequestWire("payload-cleanup-successor-first",
                                 "spec182-user-token-cleanup-first");
  const auto [request2, requestWire2] =
    makeAuthenticatedRequestWire("payload-cleanup-successor-second",
                                 "spec182-user-token-cleanup-second");
  provider.addPendingRequestForTokenTest(
    requesterName, serviceName, firstRequestId, request1, "provider-token-first");
  injectRequest(provider, requesterName, serviceName, firstRequestId, requestWire1);
  waitForRegistrationAcceptance(provider, face, requesterName, serviceName, firstRequestId);
  BOOST_REQUIRE(provider.hasPendingRequestForTokenTest(
    requesterName, serviceName, firstRequestId));
  provider.addPendingRequestForTokenTest(
    requesterName, serviceName, secondRequestId, request2, "provider-token-second");
  injectRequest(provider, requesterName, serviceName, secondRequestId, requestWire2);
  waitForRegistrationAcceptance(provider, face, requesterName, serviceName, secondRequestId);
  BOOST_REQUIRE(provider.hasPendingRequestForTokenTest(
    requesterName, serviceName, secondRequestId));

  // R1 生命周期结束（真实 cleanupPendingRequestState）。
  provider.cleanupPendingRequestStateForTest(
    requesterName, serviceName, firstRequestId);
  BOOST_CHECK(!provider.hasPendingRequestForTokenTest(
    requesterName, serviceName, firstRequestId));
  // 同 requester/service 的 R2 不受影响：pending 未被宽擦。
  BOOST_CHECK(provider.hasPendingRequestForTokenTest(
    requesterName, serviceName, secondRequestId));

  // R2 的真实 selection dispatch 执行成功（绑定被 claim 且匹配）。
  const auto selection =
    makeSelectionBuffer(secondRequestId, "provider-token-second");
  provider.OnServiceSelectionMessageDecryptionSuccessCallbackV2(
    requesterName, providerName, serviceName, secondRequestId, selection);
  BOOST_CHECK_EQUAL(executions.load(), 1);
}

BOOST_AUTO_TEST_SUITE_END() // Spec182Registration

namespace {

using ndnsf::di::ExecutionLeaseRequestContext;
using ndnsf::di::ExecutionLeaseService;
using ndnsf::di::LeaseOperation;
using ndnsf::di::LeaseOperationRequest;
using ndnsf::di::LeaseOperationResponse;
using ndnsf::di::SharedExecutionLeaseState;

constexpr char HOST_PROVIDER_NAME[] = "/provider/Host";
constexpr char HOST_EPOCH[] = "host-epoch";
constexpr char MODEL_A_NAME[] = "/Inference/ModelA";
constexpr char MODEL_B_NAME[] = "/Inference/ModelB";

const ndn::Buffer PROOF_A{1, 2, 3};
const ndn::Buffer PROOF_B{4, 5, 6};

// One physical compute slot: both targets resolve to the same conflict key,
// so slot contention is visible across services of the same host.
auto
sameSlotResolver(const ndnsf::di::LeaseOperationRequest&,
                 const ndnsf::di::ExecutionLeaseRequestContext&)
{
  return std::vector<std::string>{"compute-slot:0"};
}

LeaseOperationResponse
leaseHandle(ExecutionLeaseService& service, const std::string& requester,
            const std::string& routeRequestId, const LeaseOperationRequest& request,
            uint64_t nowMs)
{
  ExecutionLeaseRequestContext context{requester, HOST_PROVIDER_NAME,
                                       ndnsf::di::EXECUTION_LEASE_SERVICE_NAME,
                                       routeRequestId};
  return ndnsf::di::decodeLeaseOperationResponse(
    service.handle(context, ndnsf::di::encodeLeaseOperationRequest(request), nowMs));
}

LeaseOperationRequest
prepareFor(const std::string& requestId, const std::string& planDigest,
           const std::string& idempotencyKey, const std::string& targetService,
           const ndn::Buffer& proof)
{
  LeaseOperationRequest request;
  request.operation = LeaseOperation::Prepare;
  request.requestId = requestId;
  request.planDigest = planDigest;
  request.idempotencyKey = idempotencyKey;
  request.targetServiceName = targetService;
  request.resourceBindingProof = proof;
  request.roles = {"/Backbone"};
  request.expiresAtMs = 100000;
  return request;
}

LeaseOperationRequest
leaseIdOperation(LeaseOperation operation, const std::string& leaseId,
                 const std::string& idempotencyKey, const std::string& targetService,
                 const std::string& providerEpoch, uint64_t expiresAtMs = 0)
{
  LeaseOperationRequest request;
  request.operation = operation;
  request.requestId = "route-holder";
  request.planDigest = "plan-holder";
  request.idempotencyKey = idempotencyKey;
  request.targetServiceName = targetService;
  request.leaseId = leaseId;
  request.providerEpoch = providerEpoch;
  request.expiresAtMs = expiresAtMs;
  return request;
}

std::shared_ptr<SharedExecutionLeaseState>
sharedHostLeaseState()
{
  return std::make_shared<SharedExecutionLeaseState>(HOST_EPOCH);
}

ExecutionLeaseService
makeModelAService(const std::shared_ptr<SharedExecutionLeaseState>& shared)
{
  return ExecutionLeaseService(HOST_PROVIDER_NAME, MODEL_A_NAME, sameSlotResolver, shared);
}

ExecutionLeaseService
makeModelBService(const std::shared_ptr<SharedExecutionLeaseState>& shared)
{
  return ExecutionLeaseService(HOST_PROVIDER_NAME, MODEL_B_NAME, sameSlotResolver, shared);
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec182SharedLease)

BOOST_AUTO_TEST_CASE(PrepareReplaysBeforeSelectingAnAvailableSlot)
{
  const auto shared = sharedHostLeaseState();
  unsigned resolutions = 0;
  uint64_t nowMs = 1000;
  ExecutionLeaseService service(HOST_PROVIDER_NAME, MODEL_A_NAME,
    [&](const auto&, const auto&) {
      ++resolutions;
      return shared->table.hasActiveConflictKey("compute-slot:0", nowMs)
        ? std::vector<std::string>{} : std::vector<std::string>{"compute-slot:0"};
    }, shared);
  const auto handle = [&](const LeaseOperationRequest& request) {
    return leaseHandle(service, "/user/one", "route-a1", request, nowMs);
  };
  auto original = prepareFor("req-a1", "plan-a1", "prep-a1", MODEL_A_NAME, PROOF_A);
  original.providerEpoch = "retired-boot";
  BOOST_CHECK_EQUAL(handle(original).reasonCode, "LEASE_STALE_EPOCH");
  BOOST_CHECK_EQUAL(resolutions, 0U);
  BOOST_CHECK_EQUAL(shared->table.counters(nowMs).activePrepared, 0U);
  original.providerEpoch = HOST_EPOCH;
  const auto prepared = handle(original);
  BOOST_REQUIRE(prepared.status);
  BOOST_CHECK_EQUAL(resolutions, 1U);

  ++nowMs;
  const auto replay = handle(original);
  BOOST_REQUIRE(replay.status);
  BOOST_CHECK_EQUAL(replay.leaseId, prepared.leaseId);
  BOOST_CHECK_EQUAL(resolutions, 1U);
  BOOST_CHECK_EQUAL(shared->table.counters(nowMs).activePrepared, 1U);

  auto changed = original;
  changed.roles = {"/different-role"};
  const auto conflict = handle(changed);
  BOOST_CHECK(!conflict.status);
  BOOST_CHECK_EQUAL(conflict.reasonCode, "LEASE_IDEMPOTENCY_CONFLICT");
  BOOST_CHECK(conflict.leaseId.empty());
  BOOST_CHECK(conflict.conflictKeys.empty());
  const auto foreign = leaseHandle(service, "/user/two", "route-a1", original, nowMs);
  BOOST_CHECK_EQUAL(foreign.reasonCode, "LEASE_IDEMPOTENCY_CONFLICT");
  BOOST_CHECK(foreign.leaseId.empty());
  BOOST_CHECK_EQUAL(resolutions, 1U);

  const auto another = prepareFor("req-a2", "plan-a2", "prep-a2", MODEL_A_NAME, PROOF_A);
  BOOST_CHECK_EQUAL(handle(another).reasonCode, "LEASE_CAPACITY_REJECTED");
  const auto aborted = handle(leaseIdOperation(LeaseOperation::Abort, prepared.leaseId,
                                              "abort-a1", MODEL_A_NAME, HOST_EPOCH));
  BOOST_REQUIRE(aborted.status);
  BOOST_CHECK_EQUAL(shared->table.counters(nowMs).activePrepared, 0U);
  BOOST_CHECK_EQUAL(handle(original).reasonCode, "LEASE_INVALID_TRANSITION");
  BOOST_CHECK_EQUAL(resolutions, 2U);
  BOOST_CHECK(handle(another).status);
  BOOST_CHECK_EQUAL(resolutions, 3U);
}

// 两个 targets 争同一槽只允许一个 Prepare 成功；host epoch 共享，任一 target
// 不能通过单独重置表绕过预留；槽释放后另一 target 的等待者续订成功。
BOOST_AUTO_TEST_CASE(Spec182SharedLeaseCrossServiceConflict)
{
  const auto shared = sharedHostLeaseState();
  auto serviceA = makeModelAService(shared);
  auto serviceB = makeModelBService(shared);

  // Same underlying host table and epoch across both targets.
  BOOST_REQUIRE_EQUAL(&serviceA.table(), &serviceB.table());
  BOOST_CHECK_EQUAL(serviceA.table().providerEpoch(), HOST_EPOCH);
  BOOST_CHECK_EQUAL(serviceB.table().providerEpoch(), HOST_EPOCH);

  // A reserves the only slot.
  const auto preparedA = leaseHandle(serviceA, "/user/one", "route-a1",
                                     prepareFor("req-a1", "plan-a1", "prep-a1",
                                                MODEL_A_NAME, PROOF_A),
                                     1000);
  BOOST_REQUIRE(preparedA.status);
  BOOST_CHECK_EQUAL(preparedA.reasonCode, "OK");
  BOOST_CHECK_EQUAL(preparedA.providerEpoch, HOST_EPOCH);
  BOOST_REQUIRE_EQUAL(preparedA.conflictKeys.size(), 1);
  BOOST_CHECK_EQUAL(preparedA.conflictKeys.front(), "compute-slot:0");
  const std::string leaseA = preparedA.leaseId;

  // B wants the same slot through the shared table: waitlisted, not granted.
  const auto waitlistedB = leaseHandle(serviceB, "/user/two", "route-b1",
                                       prepareFor("req-b1", "plan-b1", "prep-b1",
                                                  MODEL_B_NAME, PROOF_B),
                                       1100);
  BOOST_REQUIRE(!waitlistedB.status);
  BOOST_CHECK_EQUAL(waitlistedB.reasonCode, "LEASE_CAPACITY_REJECTED");
  BOOST_CHECK_EQUAL(waitlistedB.retryAfterMs, 100);
  BOOST_CHECK(waitlistedB.leaseId.empty());

  // The host cannot double-book its own physical slot either; the probe joins
  // the shared waitlist behind B.
  const auto waitlistedA = leaseHandle(serviceA, "/user/one", "route-a2",
                                       prepareFor("req-a2", "plan-a2", "prep-a2",
                                                  MODEL_A_NAME, PROOF_A),
                                       1200);
  BOOST_CHECK(!waitlistedA.status);
  BOOST_CHECK_EQUAL(waitlistedA.reasonCode, "LEASE_CAPACITY_REJECTED");

  // A cleans up its own lease (Abort of a Prepared row).
  const auto abortedA = leaseHandle(serviceA, "/user/one", "route-a1",
                                    leaseIdOperation(LeaseOperation::Abort, leaseA,
                                                     "abort-a1", MODEL_A_NAME, HOST_EPOCH),
                                    1300);
  BOOST_REQUIRE(abortedA.status);
  BOOST_CHECK_EQUAL(abortedA.reasonCode, "OK");

  // B's retry of the same request now succeeds on the freed slot.
  const auto preparedB = leaseHandle(serviceB, "/user/two", "route-b1",
                                     prepareFor("req-b1", "plan-b1", "prep-b1",
                                                MODEL_B_NAME, PROOF_B),
                                     1400);
  BOOST_REQUIRE(preparedB.status);
  BOOST_CHECK_EQUAL(preparedB.reasonCode, "OK");
  BOOST_CHECK_EQUAL(preparedB.providerEpoch, HOST_EPOCH);
  BOOST_CHECK_EQUAL(preparedB.leaseId, "host-epoch-lease-2");

  // Symmetric direction: B holds the slot (A's queued probe waits in FIFO
  // order), then B cleans up its own lease and A's retry is granted.
  const auto queuedA = leaseHandle(serviceA, "/user/one", "route-a2",
                                   prepareFor("req-a2", "plan-a2", "prep-a2",
                                              MODEL_A_NAME, PROOF_A),
                                   1500);
  BOOST_REQUIRE(!queuedA.status);
  BOOST_CHECK_EQUAL(queuedA.reasonCode, "LEASE_CAPACITY_REJECTED");
  const auto abortedB = leaseHandle(serviceB, "/user/two", "route-b1",
                                    leaseIdOperation(LeaseOperation::Abort,
                                                     preparedB.leaseId, "abort-b1",
                                                     MODEL_B_NAME, HOST_EPOCH),
                                    1600);
  BOOST_REQUIRE(abortedB.status);
  const auto preparedA2 = leaseHandle(serviceA, "/user/one", "route-a2",
                                      prepareFor("req-a2", "plan-a2", "prep-a2",
                                                 MODEL_A_NAME, PROOF_A),
                                      1700);
  BOOST_REQUIRE(preparedA2.status);
  BOOST_CHECK_EQUAL(preparedA2.leaseId, "host-epoch-lease-3");

  // The waitlist round trip is fully symmetric: B is now the queued party
  // (fresh request; replaying the aborted prep-b1 idempotency is refused by
  // Core's state revalidation, not by the waitlist).
  const auto queuedB = leaseHandle(serviceB, "/user/two", "route-b2",
                                   prepareFor("req-b2", "plan-b2", "prep-b2",
                                              MODEL_B_NAME, PROOF_B),
                                   1800);
  BOOST_REQUIRE(!queuedB.status);
  BOOST_CHECK_EQUAL(queuedB.reasonCode, "LEASE_CAPACITY_REJECTED");
  BOOST_CHECK_EQUAL(queuedB.retryAfterMs, 100);
}

// 另一 target 不能 Commit/Abort/Renew/Release 前者 lease；未知 lease 保持 Core
// 缺失处理；同一 target 上 Core 的 requester/epoch/重放验证不被 find 替代。
BOOST_AUTO_TEST_CASE(Spec182SharedLeaseTargetBinding)
{
  const auto shared = sharedHostLeaseState();
  auto serviceA = makeModelAService(shared);
  auto serviceB = makeModelBService(shared);

  const auto preparedA = leaseHandle(serviceA, "/user/one", "route-a1",
                                     prepareFor("req-a1", "plan-a1", "prep-a1",
                                                MODEL_A_NAME, PROOF_A),
                                     1000);
  BOOST_REQUIRE(preparedA.status);
  const std::string leaseA = preparedA.leaseId;

  const auto committedA = leaseHandle(serviceA, "/user/one", "route-a1",
                                      leaseIdOperation(LeaseOperation::Commit, leaseA,
                                                       "com-a1", MODEL_A_NAME, HOST_EPOCH),
                                      1100);
  BOOST_REQUIRE(committedA.status);
  BOOST_CHECK_EQUAL(committedA.state, "COMMITTED");

  // Same-target idempotent replay of the commit is still served while the
  // row is in the recorded state (Core replay validation untouched).
  const auto replayedCommit = leaseHandle(serviceA, "/user/one", "route-a1",
                                          leaseIdOperation(LeaseOperation::Commit, leaseA,
                                                           "com-a1", MODEL_A_NAME,
                                                           HOST_EPOCH),
                                          1150);
  BOOST_REQUIRE(replayedCommit.status);
  BOOST_CHECK_EQUAL(replayedCommit.reasonCode, "OK");

  // Production activation path (table accessor): Committed -> Executing.
  ndn_service_framework::ExecutionLeaseBinding binding;
  binding.requesterName = "/user/one";
  binding.requestId = "req-a1";
  binding.serviceName = MODEL_A_NAME;
  binding.planDigest = "plan-a1";
  binding.resourceBindingSchema = "ndnsf-di-binding-v1";
  binding.resourceBindingProof = PROOF_A;
  const auto activated = serviceA.table().validateAndActivate(
    leaseA, HOST_EPOCH, binding, "act-a1", 1200, 100000);
  BOOST_REQUIRE(activated.status);

  // The true lease owner itself is refused through the other target's route:
  // the row is pinned to ModelA before any requester/epoch/state check.
  for (LeaseOperation operation : {LeaseOperation::Commit, LeaseOperation::Abort,
                                   LeaseOperation::Renew, LeaseOperation::Release}) {
    const auto crossTarget = leaseHandle(
      serviceB, "/user/one", "route-b1",
      leaseIdOperation(operation, leaseA, "x-" + std::to_string(static_cast<int>(operation)),
                       MODEL_B_NAME, HOST_EPOCH, 50000),
      1300);
    BOOST_CHECK(!crossTarget.status);
    BOOST_CHECK_EQUAL(crossTarget.reasonCode, "LEASE_SERVICE_MISMATCH");
    // No lease detail of the other service's row leaks through this route.
    BOOST_CHECK(crossTarget.leaseId.empty());
    BOOST_CHECK(crossTarget.state.empty());
    BOOST_CHECK(crossTarget.conflictKeys.empty());
  }

  // The cross-target attempts never touched the row.
  const auto preserved = serviceB.table().find(leaseA);
  BOOST_REQUIRE(preserved);
  BOOST_CHECK(preserved->state == ndn_service_framework::ExecutionLeaseState::Executing);

  // Unknown lease keeps Core's missing handling, not a target verdict.
  const auto unknown = leaseHandle(serviceB, "/user/two", "route-b1",
                                   leaseIdOperation(LeaseOperation::Release,
                                                    "host-epoch-lease-404", "rel-x",
                                                    MODEL_B_NAME, HOST_EPOCH),
                                   1300);
  BOOST_REQUIRE(!unknown.status);
  BOOST_CHECK_EQUAL(unknown.reasonCode, "LEASE_NOT_FOUND");

  // Same target still delegates authorization to Core.
  const auto wrongRequester = leaseHandle(serviceA, "/user/nine", "route-a9",
                                          leaseIdOperation(LeaseOperation::Abort, leaseA,
                                                           "abort-z", MODEL_A_NAME,
                                                           HOST_EPOCH),
                                          1300);
  BOOST_REQUIRE(!wrongRequester.status);
  BOOST_CHECK_EQUAL(wrongRequester.reasonCode, "LEASE_REQUESTER_MISMATCH");
  BOOST_CHECK(wrongRequester.leaseId.empty());
  BOOST_CHECK(wrongRequester.state.empty());
  BOOST_CHECK(wrongRequester.conflictKeys.empty());
  const auto staleEpoch = leaseHandle(serviceA, "/user/one", "route-a1",
                                      leaseIdOperation(LeaseOperation::Commit, leaseA,
                                                       "com-stale", MODEL_A_NAME,
                                                       "epoch-stale"),
                                      1300);
  BOOST_REQUIRE(!staleEpoch.status);
  BOOST_CHECK_EQUAL(staleEpoch.reasonCode, "LEASE_STALE_EPOCH");

  // Remote cleanup cannot race activation and free a running Provider's slot.
  const auto early = leaseHandle(serviceA, "/user/one", "route-a1",
                                 leaseIdOperation(LeaseOperation::Release, leaseA,
                                                  "rel-a1", MODEL_A_NAME, HOST_EPOCH),
                                 1400);
  BOOST_REQUIRE(!early.status);
  BOOST_CHECK_EQUAL(early.reasonCode, "LEASE_INVALID_TRANSITION");
  BOOST_CHECK_EQUAL(early.state, "EXECUTING");
  BOOST_REQUIRE(serviceA.table().release(leaseA, HOST_EPOCH, "/user/one", "rel-a1", 1450).status);

  // Same-target idempotent replay of the release is still served (row kept in
  // the recorded Released state) — Core replay tombstones are not bypassed by
  // the target pre-check.
  const auto replayedRelease = leaseHandle(serviceA, "/user/one", "route-a1",
                                           leaseIdOperation(LeaseOperation::Release, leaseA,
                                                            "rel-a1", MODEL_A_NAME,
                                                            HOST_EPOCH),
                                           1500);
  BOOST_REQUIRE(replayedRelease.status);
  BOOST_CHECK_EQUAL(replayedRelease.reasonCode, "OK");

  const auto stillBound = leaseHandle(serviceB, "/user/one", "route-b1",
                                      leaseIdOperation(LeaseOperation::Commit, leaseA,
                                                       "com-a1", MODEL_B_NAME, HOST_EPOCH),
                                      1600);
  BOOST_CHECK(!stillBound.status);
  BOOST_CHECK_EQUAL(stillBound.reasonCode, "LEASE_SERVICE_MISMATCH");
}

// 关闭 target A 的 service 实例不提前释放其执行中槽：shared state 保留该行，
// B 无法操作或盗用该槽；重新 serve A 也不能继承；只有 A target 自身的 owner
// 流（Abort/Release）能在安全点清理旧 lease，之后 B 继续 Prepare/执行。
BOOST_AUTO_TEST_CASE(Spec182ClosingServicePreservesSharedLeaseOwner)
{
  const auto shared = sharedHostLeaseState();
  auto serviceB = makeModelBService(shared);
  const std::string leaseA = [&] {
    auto serviceA = makeModelAService(shared);
    const auto preparedA = leaseHandle(serviceA, "/user/one", "route-a1",
                                       prepareFor("req-a1", "plan-a1", "prep-a1",
                                                  MODEL_A_NAME, PROOF_A),
                                       1000);
    BOOST_REQUIRE(preparedA.status);
    const auto committedA = leaseHandle(serviceA, "/user/one", "route-a1",
                                        leaseIdOperation(LeaseOperation::Commit,
                                                         preparedA.leaseId, "com-a1",
                                                         MODEL_A_NAME, HOST_EPOCH),
                                        1100);
    BOOST_REQUIRE(committedA.status);
    ndn_service_framework::ExecutionLeaseBinding binding;
    binding.requesterName = "/user/one";
    binding.requestId = "req-a1";
    binding.serviceName = MODEL_A_NAME;
    binding.planDigest = "plan-a1";
    binding.resourceBindingSchema = "ndnsf-di-binding-v1";
    binding.resourceBindingProof = PROOF_A;
    const auto activated = serviceA.table().validateAndActivate(
      preparedA.leaseId, HOST_EPOCH, binding, "act-a1", 1200, 100000);
    BOOST_REQUIRE(activated.status);
    return preparedA.leaseId;
  }(); // serviceA closed here: its instance is gone while its lease executes.

  // Closing the instance did not free the executing row from the shared state.
  const auto preserved = serviceB.table().find(leaseA);
  BOOST_REQUIRE(preserved);
  BOOST_CHECK(preserved->state == ndn_service_framework::ExecutionLeaseState::Executing);
  BOOST_CHECK_EQUAL(serviceB.table().providerEpoch(), HOST_EPOCH);

  // B still cannot take or clean the closed target's executing slot.
  const auto waitlistedB = leaseHandle(serviceB, "/user/two", "route-b1",
                                       prepareFor("req-b1", "plan-b1", "prep-b1",
                                                  MODEL_B_NAME, PROOF_B),
                                       1300);
  BOOST_REQUIRE(!waitlistedB.status);
  BOOST_CHECK_EQUAL(waitlistedB.reasonCode, "LEASE_CAPACITY_REJECTED");
  for (LeaseOperation operation : {LeaseOperation::Abort, LeaseOperation::Release}) {
    const auto crossTarget = leaseHandle(
      serviceB, "/user/one", "route-b1",
      leaseIdOperation(operation, leaseA, "x-" + std::to_string(static_cast<int>(operation)),
                       MODEL_B_NAME, HOST_EPOCH),
      1300);
    BOOST_REQUIRE(!crossTarget.status);
    BOOST_CHECK_EQUAL(crossTarget.reasonCode, "LEASE_SERVICE_MISMATCH");
  }

  // Re-serving A over the same shared state cannot steal the old executing
  // slot either.
  auto serviceA2 = makeModelAService(shared);
  const auto waitlistedA2 = leaseHandle(serviceA2, "/user/two", "route-a2",
                                        prepareFor("req-a2", "plan-a2", "prep-a2",
                                                   MODEL_A_NAME, PROOF_B),
                                        1400);
  BOOST_REQUIRE(!waitlistedA2.status);
  BOOST_CHECK_EQUAL(waitlistedA2.reasonCode, "LEASE_CAPACITY_REJECTED");

  // Re-registering the target does not authorize a remote release either.
  const auto early = leaseHandle(serviceA2, "/user/one", "route-a1",
                                 leaseIdOperation(LeaseOperation::Release, leaseA,
                                                  "rel-a1", MODEL_A_NAME, HOST_EPOCH),
                                 1500);
  BOOST_REQUIRE(!early.status);
  BOOST_CHECK_EQUAL(early.reasonCode, "LEASE_INVALID_TRANSITION");
  BOOST_CHECK_EQUAL(early.state, "EXECUTING");
  BOOST_REQUIRE(shared->table.release(leaseA, HOST_EPOCH, "/user/one", "rel-a1", 1550).status);

  // The freed slot serves B normally: closing A never blocks B's execution.
  const auto preparedB = leaseHandle(serviceB, "/user/two", "route-b1",
                                     prepareFor("req-b1", "plan-b1", "prep-b1",
                                                MODEL_B_NAME, PROOF_B),
                                     1600);
  BOOST_REQUIRE(preparedB.status);
  BOOST_CHECK_EQUAL(preparedB.reasonCode, "OK");
  BOOST_CHECK_EQUAL(preparedB.providerEpoch, HOST_EPOCH);
}

BOOST_AUTO_TEST_SUITE_END() // Spec182SharedLease

namespace {

using ndnsf::di::NativeAdapterRegistry;
using ndnsf::di::NativeInferenceProvider;
using ndnsf::di::NativeProviderHandlerConfig;
using ndnsf::di::NativeServiceDefinition;
using ndnsf::di::NativeServiceRegistration;

constexpr const char* NATIVE_HOST_PROVIDER_NAME = HOST_PROVIDER_NAME;
constexpr char NATIVE_HOST_BOOT_ID[] = "host-boot-epoch";
constexpr char HOST_SERVICE_A[] = "/Inference/Spec182HostA";
constexpr char HOST_SERVICE_B[] = "/Inference/Spec182HostB";

// host.serve 组装 runtime 时只要求 runnerFactory 非空；生命周期 suite 从不
// dispatch 到 handler（collab 真实执行留 T016），factory 一律不得被调用。
class UnusedRunnerFactory final : public ndnsf::di::NativeModelRunnerFactory
{
public:
  std::shared_ptr<ndnsf::di::NativeModelRunner>
  create(const ndnsf::di::NativeModelRunnerSpec&) const override
  {
    throw std::logic_error("runner factory must not be called by host "
                           "lifecycle tests");
  }
};

NativeProviderHandlerConfig
makeHostConfig(const std::string& serviceName,
               std::size_t workerCount = 1,
               bool leaseOn = false)
{
  NativeProviderHandlerConfig config;
  config.plan.executionPolicy = "DATA_DRIVEN_V2";
  config.executionPolicy = "DATA_DRIVEN_V2";
  config.localProviderName = NATIVE_HOST_PROVIDER_NAME;
  config.providerBootId = NATIVE_HOST_BOOT_ID;
  config.workerCount = workerCount;
  config.runnerFactory = std::make_shared<UnusedRunnerFactory>();
  if (leaseOn) {
    // Host injects the shared lease table; the caller only binds the target.
    config.executionLeaseTable = nullptr;
    config.executionLeaseTargetService = serviceName;
  }
  return config;
}

NativeServiceDefinition
makeHostService(const std::string& serviceName,
                ServiceProvider::AckStrategyHandler ackHandler)
{
  NativeServiceDefinition service;
  service.serviceName = serviceName;
  service.allowedRoles = {"/Backbone"};
  service.ackHandler = std::move(ackHandler);
  return service;
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec182ProviderHost)

BOOST_AUTO_TEST_CASE(Spec236LeaseCanOnlyShortenHandlerWork)
{
  ndn::security::KeyChain keyChain("pib-memory:spec236-lease-time", "tpm-memory:spec236-lease-time");
  ndn::DummyClientFace face(keyChain);
  auto providerCert = makeRsaIdentity(keyChain, ndn::Name(HOST_PROVIDER_NAME));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec236/authority"));
  RegistrationCollabProvider provider(face, ndn::Name("/spec236/group"), providerCert, aaCert);
  const auto now = std::chrono::steady_clock::now();
  ServiceProvider::CollaborationAssignment assignment;
  assignment.service = ndn::Name(HOST_SERVICE_A);
  assignment.workDeadline = now + std::chrono::seconds(45);
  ServiceProvider::CollaborationContext context(
    provider, ndn::Name("/spec236/requester"), ndn::Name("/spec236/request"),
    makeRequestMessageWithUserToken("short-lease"), assignment);
  const auto limit = now + std::chrono::seconds(24);
  context.limitWorkDeadline(limit);
  context.limitWorkDeadline(assignment.workDeadline);
  BOOST_CHECK(context.assignment().workDeadline == limit);
  context.limitWorkDeadline(now);
  BOOST_CHECK(!context.hasCurrentWorkAuthority());
}

BOOST_AUTO_TEST_CASE(Spec236RoleFreeHostRequiresProtectedSelection)
{
  ndn::security::KeyChain keyChain("pib-memory:spec236-role-free",
                                   "tpm-memory:spec236-role-free");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name providerName(HOST_PROVIDER_NAME);
  const ndn::Name serviceName(HOST_SERVICE_A);
  const ndn::Name requesterName("/spec236/requester");
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec236/authority"));
  auto provider = std::make_shared<RegistrationCollabProvider>(
    face, ndn::Name("/spec236/group"), providerCert, aaCert);
  auto host = std::make_shared<NativeInferenceProvider>(
    provider, std::make_shared<NativeAdapterRegistry>());
  auto service = makeHostService(HOST_SERVICE_A, makeAcceptingAckHandler());
  service.allowedRoles.clear();

  auto config = makeHostConfig(HOST_SERVICE_A, 1, true);
  BOOST_CHECK_THROW(host->serve(service, config), std::invalid_argument);
  std::atomic<unsigned> preparations{0};
  std::atomic<unsigned> grantVerifications{0};
  config.runnerPreparationFactory = [&](auto&, const auto&, const auto&) {
    ++preparations;
    return ndnsf::di::NativeModelRunnerSpec{};
  };
  config.protectedRuntimeFactory = [&](auto&, const auto&, const auto&, const auto&) {
    ++grantVerifications;
    return std::shared_ptr<ndnsf::di::ProtectedRuntime>{};
  };
  auto preconfigured = config;
  preconfigured.plan.roles = {"startup-role"};
  BOOST_CHECK_THROW(host->serve(service, preconfigured), std::invalid_argument);
  auto registration = host->serve(service, config);
  BOOST_REQUIRE(registration.valid());
  BOOST_CHECK_EQUAL(preparations.load(), 0U);
  BOOST_CHECK_EQUAL(grantVerifications.load(), 0U);

  const auto checkRejected = [&](const std::string& label, const std::string& reason) {
    const auto requestId = ndn::Name("/spec236/request").append(label);
    const auto digest = selectionDigestFor(makeSelectionBuffer(requestId, "spec236-token"));
    BOOST_REQUIRE(!digest.empty());
    provider->dispatchCollabForTest(requesterName, requestId, serviceName,
      ndn::Name("/spec236/legacy"), "selected-role", digest);
    BOOST_REQUIRE(waitUntil([&] {
      pumpFace(face, ndn::time::milliseconds(1));
      const auto status = provider->getSelectionExecutionStatus(digest);
      return status && status->state == SelectionExecutionState::Failed;
    }, std::chrono::seconds(2)));
    BOOST_CHECK_NE(provider->getSelectionExecutionStatus(digest)->message.find(reason),
                   std::string::npos);
  };
  checkRejected("unauthorized", "lacks controller-authorized service");
  provider->applyPermissionResponse(makePermissionResponse(
    providerName, tlv::ProviderPermission, providerName, serviceName));
  checkRejected("no-projection", "DI_PROTECTED_SELECTION_REQUIRED");
  BOOST_CHECK_EQUAL(preparations.load(), 0U);
  BOOST_CHECK_EQUAL(grantVerifications.load(), 0U);
}

// host.serve 通过真实 addScopedService/addScopedCollaborationHandler 安装：
// 双 target 同 host 共存、各自 registration 有效；active 同名重复 serve 被
// host gate 拒绝且不波及其它 target。
BOOST_AUTO_TEST_CASE(Spec182ProviderHostDualTargetSharedHostFencesDuplicate)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-host-dual",
                                   "tpm-memory:spec182-host-dual");
  ndn::DummyClientFace face(keyChain);
  auto providerCert = makeRsaIdentity(keyChain, ndn::Name(HOST_PROVIDER_NAME));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-host-dual"));
  auto provider = std::make_shared<LocalServiceProvider>(
    face, ndn::Name("/spec182/group"), providerCert, aaCert);

  auto host = std::make_shared<NativeInferenceProvider>(
    provider, std::make_shared<NativeAdapterRegistry>());
  auto serviceA = makeHostService(HOST_SERVICE_A, makeAcceptingAckHandler());
  auto serviceB = makeHostService(HOST_SERVICE_B, makeAcceptingAckHandler());

  NativeServiceRegistration regA = host->serve(
    serviceA, makeHostConfig(HOST_SERVICE_A));
  NativeServiceRegistration regB = host->serve(
    serviceB, makeHostConfig(HOST_SERVICE_B));
  BOOST_REQUIRE(regA.valid());
  BOOST_REQUIRE(regB.valid());
  BOOST_CHECK(!regA.closed());
  BOOST_CHECK(!regB.closed());
  BOOST_CHECK_EQUAL(regA.serviceName(), HOST_SERVICE_A);
  BOOST_CHECK_EQUAL(regB.serviceName(), HOST_SERVICE_B);
  BOOST_CHECK_GT(regA.generation(), 0);
  BOOST_CHECK_GT(regB.generation(), 0);

  // Active duplicate: refused by the host gate; sibling unaffected.
  BOOST_CHECK_THROW(
    host->serve(serviceA, makeHostConfig(HOST_SERVICE_A)), std::logic_error);
  BOOST_CHECK(!regB.closed());
}

BOOST_AUTO_TEST_CASE(Spec182ProviderHostFirstServeFailureRollsBackHost)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-host-rollback",
                                   "tpm-memory:spec182-host-rollback");
  ndn::DummyClientFace face(keyChain);
  auto providerCert = makeRsaIdentity(keyChain, ndn::Name(HOST_PROVIDER_NAME));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-host-rollback"));
  auto provider = std::make_shared<LocalServiceProvider>(
    face, ndn::Name("/spec182/group"), providerCert, aaCert);
  auto host = std::make_shared<NativeInferenceProvider>(
    provider, std::make_shared<NativeAdapterRegistry>());
  auto service = makeHostService(HOST_SERVICE_A, makeAcceptingAckHandler());
  service.runtimeObserver = [] (const auto&) {
    throw std::runtime_error("intentional runtime observer failure");
  };

  BOOST_CHECK_THROW(host->serve(service, makeHostConfig(HOST_SERVICE_A)),
                    std::runtime_error);

  // A failed first serve must not pin the failed identity or leave the fixed
  // lease entry registered. A clean retry with the normal host identity must
  // create a usable target.
  service.runtimeObserver = {};
  auto registration = host->serve(service, makeHostConfig(HOST_SERVICE_A));
  BOOST_REQUIRE(registration.valid());
  BOOST_CHECK(!registration.closed());
}

BOOST_AUTO_TEST_CASE(Spec182ProviderHostRejectsUnboundIdentityBeforeHostCreation)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-host-identity",
                                   "tpm-memory:spec182-host-identity");
  ndn::DummyClientFace face(keyChain);
  auto providerCert = makeRsaIdentity(keyChain, ndn::Name(HOST_PROVIDER_NAME));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-host-identity"));
  auto provider = std::make_shared<LocalServiceProvider>(
    face, ndn::Name("/spec182/group"), providerCert, aaCert);
  auto host = std::make_shared<NativeInferenceProvider>(
    provider, std::make_shared<NativeAdapterRegistry>());
  auto service = makeHostService(HOST_SERVICE_A, makeAcceptingAckHandler());

  auto missingIdentity = makeHostConfig(HOST_SERVICE_A);
  missingIdentity.localProviderName.clear();
  BOOST_CHECK_THROW(host->serve(service, missingIdentity), std::invalid_argument);

  auto foreignIdentity = makeHostConfig(HOST_SERVICE_A);
  foreignIdentity.localProviderName = "/provider/OtherHost";
  BOOST_CHECK_THROW(host->serve(service, foreignIdentity), std::invalid_argument);

  auto missingBoot = makeHostConfig(HOST_SERVICE_A);
  missingBoot.providerBootId.clear();
  BOOST_CHECK_THROW(host->serve(service, missingBoot), std::invalid_argument);

  // Rejections happen before host publication; a valid retry still creates a
  // usable registration and does not inherit a foreign identity or epoch.
  auto registration = host->serve(service, makeHostConfig(HOST_SERVICE_A));
  BOOST_REQUIRE(registration.valid());
  BOOST_CHECK(!registration.closed());
}

// Host 共享 boot 身份与 compute-slot 范围：后续 serve 不得悄悄重塑。
BOOST_AUTO_TEST_CASE(Spec182ProviderHostHostConfigConsistencyFences)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-host-config",
                                   "tpm-memory:spec182-host-config");
  ndn::DummyClientFace face(keyChain);
  auto providerCert = makeRsaIdentity(keyChain, ndn::Name(HOST_PROVIDER_NAME));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-host-config"));
  auto provider = std::make_shared<LocalServiceProvider>(
    face, ndn::Name("/spec182/group"), providerCert, aaCert);
  auto host = std::make_shared<NativeInferenceProvider>(
    provider, std::make_shared<NativeAdapterRegistry>());
  auto serviceA = makeHostService(HOST_SERVICE_A, makeAcceptingAckHandler());
  NativeServiceRegistration regA = host->serve(
    serviceA, makeHostConfig(HOST_SERVICE_A));
  BOOST_REQUIRE(regA.valid());

  auto renamedConfig = makeHostConfig(HOST_SERVICE_A);
  renamedConfig.localProviderName = "/spec182/provider/other";
  BOOST_CHECK_THROW(host->serve(serviceA, renamedConfig),
                    std::invalid_argument);

  auto rebootingConfig = makeHostConfig(HOST_SERVICE_A);
  rebootingConfig.providerBootId = "other-boot-epoch";
  BOOST_CHECK_THROW(host->serve(serviceA, rebootingConfig),
                    std::invalid_argument);

  auto resizedConfig = makeHostConfig(HOST_SERVICE_A, /*workerCount=*/2);
  BOOST_CHECK_THROW(host->serve(serviceA, resizedConfig),
                    std::invalid_argument);

  // The active duplicate gate fires before config checks on the same name.
  BOOST_CHECK_THROW(host->serve(serviceA, makeHostConfig(HOST_SERVICE_A)),
                    std::logic_error);
}

// close 幂等且 fence 该 target；同 serviceName 立即可重新 serve（draining
// record 被替换，不继承旧 target 的 lease/fence/bindings）。
BOOST_AUTO_TEST_CASE(Spec182ProviderHostCloseAllowsSameNameReServe)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-host-reserve",
                                   "tpm-memory:spec182-host-reserve");
  ndn::DummyClientFace face(keyChain);
  auto providerCert = makeRsaIdentity(keyChain, ndn::Name(HOST_PROVIDER_NAME));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-host-reserve"));
  auto provider = std::make_shared<LocalServiceProvider>(
    face, ndn::Name("/spec182/group"), providerCert, aaCert);
  auto host = std::make_shared<NativeInferenceProvider>(
    provider, std::make_shared<NativeAdapterRegistry>());
  auto serviceA = makeHostService(HOST_SERVICE_A, makeAcceptingAckHandler());

  NativeServiceRegistration reg1 = host->serve(
    serviceA, makeHostConfig(HOST_SERVICE_A));
  const auto generation1 = reg1.generation();
  reg1.close();
  BOOST_CHECK(reg1.closed());
  BOOST_CHECK_NO_THROW(reg1.close()); // idempotent

  // Draining record replaced: a fresh serve of the same name is accepted.
  NativeServiceRegistration reg2 = host->serve(
    serviceA, makeHostConfig(HOST_SERVICE_A));
  BOOST_REQUIRE(reg2.valid());
  BOOST_CHECK(!reg2.closed());
  BOOST_CHECK_GT(reg2.generation(), generation1);
  BOOST_CHECK(reg1.closed()); // old handle stays closed

  // And a duplicate of the fresh registration is again refused.
  BOOST_CHECK_THROW(host->serve(serviceA, makeHostConfig(HOST_SERVICE_A)),
                    std::logic_error);
}

// close 一个 target 不影响 sibling；stop 幂等关闭全部并 fence 后续 serve；
// host 释放顺序（外部 provider owner 先 reset）不提前关闭 registration。
BOOST_AUTO_TEST_CASE(Spec182ProviderHostStopClosesAllAndFencesServe)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-host-stop",
                                   "tpm-memory:spec182-host-stop");
  ndn::DummyClientFace face(keyChain);
  auto providerCert = makeRsaIdentity(keyChain, ndn::Name(HOST_PROVIDER_NAME));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-host-stop"));
  auto provider = std::make_shared<LocalServiceProvider>(
    face, ndn::Name("/spec182/group"), providerCert, aaCert);
  auto host = std::make_shared<NativeInferenceProvider>(
    provider, std::make_shared<NativeAdapterRegistry>());
  auto serviceA = makeHostService(HOST_SERVICE_A, makeAcceptingAckHandler());
  auto serviceB = makeHostService(HOST_SERVICE_B, makeAcceptingAckHandler());

  NativeServiceRegistration regA = host->serve(
    serviceA, makeHostConfig(HOST_SERVICE_A));
  NativeServiceRegistration regB = host->serve(
    serviceB, makeHostConfig(HOST_SERVICE_B));

  // Close A only: B stays open until host stop.
  regA.close();
  BOOST_CHECK(regA.closed());
  BOOST_CHECK(!regB.closed());

  // The host outlives the external provider owner: registration is held by
  // the host/closure chain, not by the caller's provider shared_ptr.
  provider.reset();
  BOOST_CHECK(!regB.closed());

  host->stop();
  BOOST_CHECK(regA.closed());
  BOOST_CHECK(regB.closed());
  BOOST_CHECK_NO_THROW(host->stop()); // idempotent
  BOOST_CHECK_THROW(host->serve(serviceA, makeHostConfig(HOST_SERVICE_A)),
                    std::runtime_error);

  // Host destruction also stops; remaining registration handle stays safe.
  host.reset();
  BOOST_CHECK(regB.closed());
  BOOST_CHECK_NO_THROW(regB.close());
}

// The retired registration reaches Core's negative ACK boundary without invoking
// the application ACK policy again. A preseeded token is not an admitted registration.
BOOST_AUTO_TEST_CASE(Spec182ProviderHostLateAckAfterCloseHitsCoreBoundary)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-host-fence",
                                   "tpm-memory:spec182-host-fence");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec182/user/alice");
  const ndn::Name serviceName(HOST_SERVICE_A);
  const ndn::Name requestId1("/request/host-fence-1");
  const ndn::Name requestId2("/request/host-fence-2");
  auto providerCert = makeRsaIdentity(keyChain, ndn::Name(HOST_PROVIDER_NAME));
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-host-fence"));
  auto provider = std::make_shared<RegistrationCollabProvider>(
    face, ndn::Name("/spec182/group"), providerCert, aaCert);
  provider->applyPermissionResponse(
    makePermissionResponse(ndn::Name(HOST_PROVIDER_NAME),
                           tlv::ProviderPermission,
                           ndn::Name(HOST_PROVIDER_NAME),
                           serviceName));

  std::atomic<int> ackCalls{0};
  auto host = std::make_shared<NativeInferenceProvider>(
    provider, std::make_shared<NativeAdapterRegistry>());
  auto serviceA = makeHostService(
    HOST_SERVICE_A,
    ServiceProvider::AckStrategyHandler(
      [&ackCalls] (const RequestMessage&) {
        ++ackCalls;
        ServiceProvider::AckDecision decision;
        decision.status = true;
        decision.message = "accept";
        return decision;
      }));
  NativeServiceRegistration reg = host->serve(
    serviceA, makeHostConfig(HOST_SERVICE_A));

  // Real accept R1 through the host-installed registration.
  const auto [request1, requestWire1] =
    makeAuthenticatedRequestWire("payload-before-close", "spec182-host-token-1");
  provider->addPendingRequestForTokenTest(
    requesterName, serviceName, requestId1, request1, "provider-token-1");
  injectRequest(*provider, requesterName, serviceName, requestId1, requestWire1);
  BOOST_REQUIRE(provider->hasPendingRequestForTokenTest(
    requesterName, serviceName, requestId1));
  BOOST_REQUIRE(waitUntil([&] {
    pumpFace(face, ndn::time::milliseconds(1));
    return ackCalls.load() == 1;
  }, std::chrono::seconds(5)));
  waitForRegistrationAcceptance(*provider, face, requesterName, serviceName, requestId1);

  reg.close();
  BOOST_CHECK(reg.closed());

  // Late R2 has a fresh token and requestId, but its scoped registration is closed.
  const auto [request2, requestWire2] =
    makeAuthenticatedRequestWire("payload-after-close", "spec182-host-token-2");
  provider->addPendingRequestForTokenTest(
    requesterName, serviceName, requestId2, request2, "provider-token-2");
  injectRequest(*provider, requesterName, serviceName, requestId2, requestWire2);
  BOOST_REQUIRE(waitUntil([&] {
    pumpFace(face, ndn::time::milliseconds(1));
    const auto status = provider->getProviderRequestStatus(requestId2);
    return status && status->state == ServiceProvider::ProviderRequestLifecycleState::ACK_PUBLISHED;
  }, std::chrono::seconds(5)));
  BOOST_CHECK_EQUAL(ackCalls.load(), 1);
  BOOST_CHECK(!provider->hasAcceptedRegistrationForTest(requesterName, serviceName, requestId2));
  // The token helper's preseed remains until cleanup; it must not become an execution binding.
  BOOST_CHECK(provider->hasPendingRequestForTokenTest(
    requesterName, serviceName, requestId2));
  BOOST_CHECK(reg.closed());
  BOOST_CHECK_NO_THROW(reg.close()); // late-ack window never breaks the host
}

// 固定 lease 入口真实路由（Core request/selection 全链）：单入口服务双
// target；target close 后 sibling 继续可用（PO-014 shared service）；draining
// target 与 re-serve 后的新 target 都不破坏固定入口。
BOOST_AUTO_TEST_CASE(Spec182ProviderHostFixedLeaseEntryRoutesRealDispatch)
{
  ndn::security::KeyChain keyChain("pib-memory:spec182-host-lease-route",
                                   "tpm-memory:spec182-host-lease-route");
  ndn::DummyClientFace face(keyChain);
  const ndn::Name requesterName("/spec182/user/alice");
  const ndn::Name providerName(HOST_PROVIDER_NAME);
  const ndn::Name leaseEntryName(ndnsf::di::EXECUTION_LEASE_SERVICE_NAME);
  auto providerCert = makeRsaIdentity(keyChain, providerName);
  auto aaCert = makeRsaIdentity(keyChain, ndn::Name("/spec182/aa-host-lease-route"));
  auto provider = std::make_shared<LocalServiceProvider>(
    face, ndn::Name("/spec182/group"), providerCert, aaCert);
  provider->applyPermissionResponse(
    makePermissionResponse(providerName,
                           tlv::ProviderPermission,
                           providerName,
                           leaseEntryName));

  auto host = std::make_shared<NativeInferenceProvider>(
    provider, std::make_shared<NativeAdapterRegistry>());
  auto serviceA = makeHostService(HOST_SERVICE_A, makeAcceptingAckHandler());
  auto serviceB = makeHostService(HOST_SERVICE_B, makeAcceptingAckHandler());
  NativeServiceRegistration regA = host->serve(
    serviceA, makeHostConfig(HOST_SERVICE_A, /*workerCount=*/1,
                             /*leaseOn=*/true));
  NativeServiceRegistration regB = host->serve(
    serviceB, makeHostConfig(HOST_SERVICE_B, /*workerCount=*/1,
                             /*leaseOn=*/true));

  // 真实投递并等待该 selection 的 dispatch 落定（成功 = Completed）。
  auto dispatchLeaseRequest = [&] (const std::string& tag,
                                   const std::string& userToken,
                                   const std::string& providerToken,
                                   const ndn::Name& requestIdName,
                                   const std::string& targetService) {
    ndnsf::di::LeaseOperationRequest operation;
    operation.operation = ndnsf::di::LeaseOperation::Prepare;
    operation.requestId = "lease-req-" + tag;
    operation.planDigest = "plan-" + tag;
    operation.idempotencyKey = "idem-" + tag;
    operation.targetServiceName = targetService;
    operation.resourceBindingProof = ndn::Buffer{1, 2, 3};
    operation.roles = {"/Backbone"};
    operation.expiresAtMs = 200000;
    const auto [request, requestWire] = makeAuthenticatedRequestWire(
      ndnsf::di::encodeLeaseOperationRequest(operation), userToken);
    provider->addPendingRequestForTokenTest(
      requesterName, leaseEntryName, requestIdName, request, providerToken);
    injectRequest(*provider, requesterName, leaseEntryName, requestIdName,
                  requestWire);
    BOOST_REQUIRE(provider->hasPendingRequestForTokenTest(
      requesterName, leaseEntryName, requestIdName));
    const auto selection = makeSelectionBuffer(requestIdName, providerToken);
    const auto digest = selectionDigestFor(selection);
    BOOST_REQUIRE(!digest.empty());
    provider->OnServiceSelectionMessageDecryptionSuccessCallbackV2(
      requesterName, providerName, leaseEntryName, requestIdName, selection);
    const auto status = provider->getSelectionExecutionStatus(digest);
    BOOST_REQUIRE_MESSAGE(
      status != std::nullopt,
      "lease dispatch for " << tag << " never reached a terminal state");
    return status;
  };

  // R_A: A 与 B 并存时,Prepare(A) 经单固定入口路由到 A 的 lease instance。
  auto statusA = dispatchLeaseRequest(
    "a", "spec182-lease-token-a", "provider-lease-token-a",
    ndn::Name("/request/lease-a"), HOST_SERVICE_A);
  BOOST_CHECK(statusA->state == SelectionExecutionState::Completed);
  BOOST_CHECK(statusA->message.find("exception") == std::string::npos);

  regA.close();

  // R_B: A close 后共享固定入口仍为 sibling B 路由（另一个共享服务可用）。
  auto statusB = dispatchLeaseRequest(
    "b", "spec182-lease-token-b", "provider-lease-token-b",
    ndn::Name("/request/lease-b"), HOST_SERVICE_B);
  BOOST_CHECK(statusB->state == SelectionExecutionState::Completed);
  BOOST_CHECK(statusB->message.find("exception") == std::string::npos);

  // R_A2: draining target 的晚到 Prepare 由 router 应答（不崩溃、不牵连
  // 固定入口）。
  auto statusA2 = dispatchLeaseRequest(
    "a2", "spec182-lease-token-a2", "provider-lease-token-a2",
    ndn::Name("/request/lease-a2"), HOST_SERVICE_A);
  BOOST_CHECK(statusA2->state == SelectionExecutionState::Completed);
  BOOST_CHECK(statusA2->message.find("exception") == std::string::npos);

  // Re-serve A: 旧 draining record 被替换;固定入口继续把 Prepare 路由到
  // 新 target 的 lease instance（旧行残留不影响新注册的 Core 面）。
  NativeServiceRegistration regA2 = host->serve(
    serviceA, makeHostConfig(HOST_SERVICE_A, /*workerCount=*/1,
                             /*leaseOn=*/true));
  BOOST_REQUIRE(regA2.valid());
  auto statusA3 = dispatchLeaseRequest(
    "a3", "spec182-lease-token-a3", "provider-lease-token-a3",
    ndn::Name("/request/lease-a3"), HOST_SERVICE_A);
  BOOST_CHECK(statusA3->state == SelectionExecutionState::Completed);
  BOOST_CHECK(statusA3->message.find("exception") == std::string::npos);
}

BOOST_AUTO_TEST_SUITE_END() // Spec182ProviderHost

namespace {

struct Spec231ScopedFixture
{
  explicit Spec231ScopedFixture(const std::string& suffix)
    : keyChain("pib-memory:spec231-scoped-" + suffix,
               "tpm-memory:spec231-scoped-" + suffix)
    , face(keyChain)
    , providerName(HOST_PROVIDER_NAME)
    , requesterName("/spec231/scoped/user")
    , peerName("/spec231/scoped/peer")
    , serviceName("/Inference/Spec231Scoped/" + suffix)
    , providerCert(makeRsaIdentity(keyChain, providerName))
    , authorityCert(makeRsaIdentity(keyChain, ndn::Name("/spec231/scoped/authority")))
    , peerCert(makeRsaIdentity(keyChain, peerName))
    , requesterCert(makeRsaIdentity(keyChain, requesterName))
    , trust{providerCert, authorityCert, peerCert, requesterCert}
    , provider(std::make_shared<RegistrationCollabProvider>(
        face, ndn::Name("/spec231/scoped/group"), providerCert, authorityCert,
        trust.schemaPath()))
    , releaseFuture(releasePromise.get_future().share())
  {
    auto permissions = makePermissionResponse(
      providerName, tlv::ProviderPermission, providerName, serviceName);
    PermissionEntry role;
    role.setProviderName(providerName.toUri());
    role.setServiceName(ndn::Name(serviceName).append("ROLE").append("Backbone").toUri());
    role.setVersion(1);
    role.setTtl(0);
    role.setToken("");
    permissions.addEntry(role);
    provider->applyPermissionResponse(permissions);
    provider->setHandlerThreads(1);
  }

  ~Spec231ScopedFixture()
  {
    cleanup();
  }

  void cleanup()
  {
    if (cleaned) {
      return;
    }
    cleaned = true;
    if (closeRegistration) {
      closeRegistration();
    }
    release();
    // A failed assertion must still keep Face/keys alive until the original
    // bounded read exits. This cleanup allowance is not the test's oracle.
    const bool drained = pumpUntil([&] {
      return !waitForHandlers || waitForHandlers(std::chrono::milliseconds::zero());
    }, std::chrono::seconds(35));
    BOOST_CHECK_MESSAGE(drained, "scoped fixture could not drain owned handler work");
    if (provider) provider->setHandlerThreads(0);
    pumpFace(face, ndn::time::milliseconds(1));
  }

  void release()
  {
    if (!released) {
      released = true;
      releasePromise.set_value();
    }
  }

  template<typename Predicate>
  bool pumpUntil(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::seconds(2))
  {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) {
      pumpFace(face, ndn::time::milliseconds(10));
    }
    return predicate();
  }

  void install(ServiceProvider::CollaborationHandler handler)
  {
    registration = provider->addScopedCollaborationHandler(
      serviceName, {}, makeAcceptingAckHandler(),
      ServiceProvider::AsyncAckStrategyHandler{}, std::move(handler));
    waitForHandlers = registration.makeCollaborationHandlerDrainWaiter();
    closeRegistration = [this] { registration.close(); };
  }

  void dispatch(const ndn::Buffer& assignment = {}, const std::string& role = "reader",
                const ndn::Name& requestId = ndn::Name("/spec231/scoped/request"),
                std::map<KeyScope, ndn::Name> scopeKeyDataNames = {})
  {
    const auto digest = selectionDigestFor(makeSelectionBuffer(requestId, "spec231-token"));
    BOOST_REQUIRE(!digest.empty());
    provider->dispatchCollabForTest(requesterName, requestId, serviceName,
      ndn::Name("/spec231/scoped/payload"), role, digest, assignment, std::move(scopeKeyDataNames));
  }

  ndn::security::KeyChain keyChain;
  ndn::DummyClientFace face;
  ndn::Name providerName;
  ndn::Name requesterName;
  ndn::Name peerName;
  ndn::Name serviceName;
  ndn::security::Certificate providerCert;
  ndn::security::Certificate authorityCert;
  ndn::security::Certificate peerCert;
  ndn::security::Certificate requesterCert;
  IsolatedTestTrust trust;
  std::shared_ptr<RegistrationCollabProvider> provider;
  ServiceProvider::ServiceRegistration registration;
  ServiceProvider::ServiceRegistration::CollaborationHandlerDrainWaiter waitForHandlers;
  std::function<void()> closeRegistration;
  std::promise<void> releasePromise;
  std::shared_future<void> releaseFuture;
  bool released = false;
  bool cleaned = false;
};

BOOST_AUTO_TEST_CASE(CollaborationDeferredResumesOnOwnedWorkerAndSettlesOnce)
{
  using Context = ServiceProvider::CollaborationContext;
  using State = ServiceProvider::ProviderRequestLifecycleState;
  const ndn::Name requestId("/spec231/scoped/request");
  const auto ready = std::make_shared<std::promise<Context::Resume>>();
  const auto otherRan = std::make_shared<std::promise<void>>();
  auto resumeReady = ready->get_future();
  auto otherReady = otherRan->get_future();
  Spec231ScopedFixture fixture("deferred-worker");
  fixture.install([ready, otherRan](Context& ctx, const RequestMessage&) {
    if (ctx.role() == "other") {
      otherRan->set_value();
      return;
    }
    ready->set_value(ctx.defer());
  });
  fixture.provider->setProviderLifecycleForTest(requestId, fixture.serviceName, State::EXECUTION_STARTED);
  fixture.dispatch();
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return resumeReady.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready;
  }));
  const auto resume = resumeReady.get();
  BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
  fixture.dispatch({}, "other", ndn::Name("/spec231/scoped/other"));
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return otherReady.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready;
  }));
  BOOST_REQUIRE(fixture.provider->getProviderRequestStatus(requestId));
  BOOST_CHECK_EQUAL(fixture.provider->getProviderRequestStatus(requestId)->executionDoneTimestampUs, 0U);

  const auto observed = std::make_shared<std::promise<std::string>>();
  auto observation = observed->get_future();
  BOOST_REQUIRE(resume([observed](Context& ctx) {
    const auto continueAgain = ctx.defer();
    BOOST_CHECK(continueAgain([observed](Context& next) { observed->set_value(next.role()); }));
  }));
  BOOST_CHECK(!resume([](Context&) {}));
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    const auto status = fixture.provider->getProviderRequestStatus(requestId);
    return status && status->state == State::EXECUTION_DONE;
  }));
  BOOST_REQUIRE(observation.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready);
  BOOST_CHECK_EQUAL(observation.get(), "reader");
  BOOST_CHECK(fixture.waitForHandlers(std::chrono::seconds(1)));
}

BOOST_AUTO_TEST_CASE(CollaborationDeferredCloseOrDeadlineDrainsWithoutResume)
{
  using Context = ServiceProvider::CollaborationContext;
  using State = ServiceProvider::ProviderRequestLifecycleState;
  const ndn::Name requestId("/spec231/scoped/request");
  for (const bool expire : {false, true}) {
    const auto ready = std::make_shared<std::promise<Context::Resume>>();
    auto resumeReady = ready->get_future();
    Spec231ScopedFixture fixture(expire ? "deferred-deadline" : "deferred-close");
    fixture.install([ready](Context& ctx, const RequestMessage&) {
      ready->set_value(ctx.defer());
    });
    fixture.provider->setProviderLifecycleForTest(requestId, fixture.serviceName,
                                               State::EXECUTION_STARTED);
    if (expire) {
      fixture.provider->armCollaborationDeadline(fixture.requesterName, fixture.serviceName, requestId);
    }
    fixture.dispatch();
    BOOST_REQUIRE(fixture.pumpUntil([&] {
      return resumeReady.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready;
    }));
    const auto resume = resumeReady.get();
    BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
    if (expire) {
      BOOST_REQUIRE(fixture.pumpUntil([&] {
        const auto status = fixture.provider->getProviderRequestStatus(requestId);
        return fixture.waitForHandlers(std::chrono::milliseconds::zero()) &&
               status && status->state == State::PROVIDER_REQUEST_EXPIRED;
      }));
    }
    else {
      fixture.registration.close();
      BOOST_CHECK(fixture.waitForHandlers(std::chrono::seconds(1)));
      fixture.install([](Context&, const RequestMessage&) {});
      BOOST_REQUIRE(fixture.provider->getProviderRequestStatus(requestId));
      BOOST_CHECK_EQUAL(fixture.provider->getProviderRequestStatus(requestId)
                          ->executionDoneTimestampUs, 0U);
    }
    BOOST_CHECK(!resume([](Context&) { BOOST_FAIL("retired continuation ran"); }));
  }
}

BOOST_AUTO_TEST_CASE(CollaborationDeferredDeadlineSettlesQueuedAndRunningSteps)
{
  using Context = ServiceProvider::CollaborationContext;
  using State = ServiceProvider::ProviderRequestLifecycleState;
  const ndn::Name requestId("/spec231/scoped/request");
  for (const bool stepRunsBeforeExpiry : {false, true}) {
    const auto ready = std::make_shared<std::promise<Context::Resume>>();
    const auto started = std::make_shared<std::promise<void>>();
    auto resumeReady = ready->get_future();
    auto stepStarted = started->get_future();
    Spec231ScopedFixture fixture(stepRunsBeforeExpiry ? "deferred-running" : "deferred-queued");
    fixture.install([ready](Context& ctx, const RequestMessage&) {
      ready->set_value(ctx.defer());
    });
    fixture.provider->armCollaborationDeadline(fixture.requesterName, fixture.serviceName, requestId);
    const auto afterExpiry = std::chrono::steady_clock::now() + std::chrono::milliseconds(650);
    fixture.dispatch();
    BOOST_REQUIRE(fixture.pumpUntil([&] {
      return resumeReady.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready;
    }));
    if (!stepRunsBeforeExpiry) {
      BOOST_REQUIRE(fixture.provider->postHandlerForTest(
        [release = fixture.releaseFuture] { release.wait(); }));
    }
    BOOST_REQUIRE(resumeReady.get()([started, release = fixture.releaseFuture](Context&) {
      started->set_value();
      release.wait();
    }));
    if (stepRunsBeforeExpiry) {
      BOOST_REQUIRE(fixture.pumpUntil([&] {
        return stepStarted.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready;
      }));
      BOOST_REQUIRE(fixture.pumpUntil([&] { return std::chrono::steady_clock::now() >= afterExpiry; }));
      BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
      fixture.release();
    }
    else {
      // The worker sees the deadline before the Face is allowed to run its timer.
      std::this_thread::sleep_until(afterExpiry);
      fixture.release();
      fixture.provider->drainHandlerWorker();
      BOOST_CHECK(stepStarted.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready);
    }
    BOOST_REQUIRE(fixture.pumpUntil([&] {
      const auto status = fixture.provider->getProviderRequestStatus(requestId);
      return fixture.waitForHandlers(std::chrono::milliseconds::zero()) &&
             status && status->state == State::PROVIDER_REQUEST_EXPIRED;
    }));
  }
}

BOOST_AUTO_TEST_CASE(CollaborationDeferredWorkRetainsRegistrationUntilDrained)
{
  using Context = ServiceProvider::CollaborationContext;
  using State = ServiceProvider::ProviderRequestLifecycleState;
  using DeferredWork = std::pair<Context::Resume, std::shared_ptr<void>>;
  const ndn::Name requestId("/spec231/scoped/request");
  enum class Stop { CLOSE, DEADLINE, COMPLETE };
  for (const auto stop : {Stop::CLOSE, Stop::DEADLINE, Stop::COMPLETE}) {
    Spec231ScopedFixture fixture("retained-" + std::to_string(static_cast<int>(stop)));
    const auto ready = std::make_shared<std::promise<DeferredWork>>();
    auto workReady = ready->get_future();
    fixture.install([ready](Context& ctx, const RequestMessage&) {
      BOOST_CHECK_THROW(ctx.retainDeferredWork(), std::logic_error);
      auto resume = ctx.defer();
      auto lease = ctx.retainDeferredWork();
      BOOST_CHECK_THROW(ctx.retainDeferredWork(), std::logic_error);
      ready->set_value({std::move(resume), std::move(lease)});
    });
    fixture.provider->setProviderLifecycleForTest(requestId, fixture.serviceName,
                                                State::EXECUTION_STARTED);
    if (stop == Stop::DEADLINE) {
      fixture.provider->armCollaborationDeadline(fixture.requesterName, fixture.serviceName,
                                                requestId);
    }
    const auto afterExpiry = std::chrono::steady_clock::now() + std::chrono::milliseconds(650);
    fixture.dispatch();
    BOOST_REQUIRE(fixture.pumpUntil([&] {
      return workReady.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready;
    }));
    auto [resume, lease] = workReady.get();
    if (stop == Stop::DEADLINE) {
      BOOST_REQUIRE(fixture.pumpUntil([&] { return std::chrono::steady_clock::now() >= afterExpiry; }));
    }
    else if (stop == Stop::CLOSE) {
      fixture.registration.close();
    }
    else {
      BOOST_REQUIRE(resume([](Context&) {}));
      fixture.provider->drainHandlerWorker();
      pumpFace(fixture.face, ndn::time::milliseconds(10));
    }
    BOOST_CHECK(!resume([](Context&) { BOOST_FAIL("retired collaboration ran"); }));
    BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
    const auto status = fixture.provider->getProviderRequestStatus(requestId);
    BOOST_REQUIRE(status);
    BOOST_CHECK(status->state == State::EXECUTION_STARTED);
    lease.reset();
    BOOST_CHECK(fixture.waitForHandlers(std::chrono::seconds(1)));
    if (stop != Stop::CLOSE) {
      const auto expected = stop == Stop::DEADLINE ? State::PROVIDER_REQUEST_EXPIRED
                                                  : State::EXECUTION_DONE;
      BOOST_CHECK(fixture.pumpUntil([&] {
        const auto final = fixture.provider->getProviderRequestStatus(requestId);
        return final && final->state == expected;
      }));
    }
  }
}

BOOST_AUTO_TEST_CASE(CollaborationOwnedCompletionDrainsOnHandlerWhenClosedAndQueueFull)
{
  using Context = ServiceProvider::CollaborationContext;
  using Work = std::tuple<Context::Resume, std::shared_ptr<void>, std::thread::id>;
  Spec231ScopedFixture fixture("owned-completion-close");
  const auto ready = std::make_shared<std::promise<Work>>();
  auto readyResult = ready->get_future();
  fixture.install([ready](Context& ctx, const RequestMessage&) {
    auto resume = ctx.deferOwnedWork();
    ready->set_value({std::move(resume), ctx.retainDeferredWork(), std::this_thread::get_id()});
  });
  fixture.dispatch();
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return readyResult.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready;
  }));
  auto [resume, lease, worker] = readyResult.get();

  BOOST_REQUIRE(fixture.provider->postHandlerForTest(
    [release = fixture.releaseFuture] { release.wait(); }));
  while (fixture.provider->postHandlerForTest([] {})) {
    // Fill the unreserved queue while the worker is held.
  }
  fixture.registration.close();
  BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));

  const auto drained = std::make_shared<std::promise<std::thread::id>>();
  auto drainResult = drained->get_future();
  auto work = std::shared_ptr<void>(nullptr, [lease = std::move(lease), drained](void*) mutable {
    lease.reset();
    drained->set_value(std::this_thread::get_id());
  });
  BOOST_REQUIRE(resume([work = std::move(work)](Context&) {
    BOOST_FAIL("closed owned continuation ran");
  }));
  BOOST_CHECK(drainResult.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready);
  fixture.release();
  BOOST_REQUIRE(drainResult.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  BOOST_CHECK(drainResult.get() == worker);
  BOOST_CHECK(fixture.waitForHandlers(std::chrono::seconds(1)));
}

BOOST_AUTO_TEST_CASE(CollaborationOwnedCompletionDrainsBeforeInputNotifiesOnClose)
{
  using Context = ServiceProvider::CollaborationContext;
  using Notification = std::pair<std::function<void()>, std::thread::id>;
  Spec231ScopedFixture fixture("owned-input-close");
  const auto ready = std::make_shared<std::promise<Notification>>();
  auto readyResult = ready->get_future();
  const auto discarded = std::make_shared<std::promise<std::thread::id>>();
  auto discardResult = discarded->get_future();
  fixture.install([ready, discarded](Context& ctx, const RequestMessage&) {
    auto lease = std::make_shared<std::shared_ptr<void>>();
    auto work = std::shared_ptr<void>(nullptr, [lease, discarded](void*) {
      lease->reset();
      discarded->set_value(std::this_thread::get_id());
    });
    auto notify = ctx.deferOwnedWork([work = std::move(work)](Context&) {
      BOOST_FAIL("closed input continuation ran");
    });
    *lease = ctx.retainDeferredWork();
    ready->set_value({std::move(notify), std::this_thread::get_id()});
  });
  fixture.dispatch();
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return readyResult.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready;
  }));
  auto [notify, worker] = readyResult.get();
  fixture.registration.close();
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return discardResult.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready;
  }));
  BOOST_CHECK(discardResult.get() == worker);
  BOOST_CHECK(fixture.waitForHandlers(std::chrono::seconds(1)));
  BOOST_CHECK_NO_THROW(notify());
}

BOOST_AUTO_TEST_CASE(CollaborationRetirementTurnRetainsClosedRegistration)
{
  using Context = ServiceProvider::CollaborationContext;
  using Work = std::pair<Context::WorkRetirement, std::thread::id>;
  Spec231ScopedFixture fixture("reserved-retirement-close");
  const auto ready = std::make_shared<std::promise<Work>>();
  auto work = ready->get_future();
  fixture.install([ready] (Context& ctx, const RequestMessage&) {
    ready->set_value({ctx.reserveOwnedWork(), std::this_thread::get_id()});
  });
  fixture.dispatch();
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return work.wait_for(std::chrono::seconds::zero()) == std::future_status::ready;
  }));
  auto [post, handler] = work.get();
  BOOST_REQUIRE(fixture.provider->postHandlerForTest(
    [release = fixture.releaseFuture] { release.wait(); }));
  while (fixture.provider->postHandlerForTest([] {})) {
    // Fill normal admission; retirement already owns its slot.
  }
  fixture.registration.close();
  BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
  const auto drained = std::make_shared<std::promise<std::thread::id>>();
  auto result = drained->get_future();
  post([drained] { drained->set_value(std::this_thread::get_id()); });
  BOOST_CHECK_THROW(post([] {}), std::logic_error);
  post = {};
  BOOST_CHECK(result.wait_for(std::chrono::seconds::zero()) == std::future_status::timeout);
  fixture.release();
  BOOST_REQUIRE(result.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  BOOST_CHECK(result.get() == handler);
  BOOST_CHECK(fixture.waitForHandlers(std::chrono::seconds(1)));
}

BOOST_AUTO_TEST_CASE(CollaborationCompletionRespectsRegistrationAndTerminalState)
{
  using State = ServiceProvider::ProviderRequestLifecycleState;
  for (const auto initial : {State::SELECTION_RECEIVED, State::RESPONSE_PUBLISHED,
                             State::PROVIDER_REQUEST_EXPIRED, State::EXECUTION_STARTED}) {
    Spec231ScopedFixture fixture("completion-" + std::to_string(static_cast<int>(initial)));
    const ndn::Name requestId("/spec231/scoped/request");
    fixture.install([] (ServiceProvider::CollaborationContext&, const RequestMessage&) {});
    fixture.dispatch();
    // The worker posts completion before this sentinel, while Face remains paused.
    fixture.provider->drainHandlerWorker();
    if (initial == State::EXECUTION_STARTED) {
      const auto previous = fixture.registration.generation();
      fixture.registration.close();
      fixture.install([] (ServiceProvider::CollaborationContext&, const RequestMessage&) {});
      BOOST_REQUIRE_GT(fixture.registration.generation(), previous);
    }
    fixture.provider->setProviderLifecycleForTest(requestId, fixture.serviceName, initial);
    pumpFace(fixture.face, ndn::time::milliseconds(10));
    const auto status = fixture.provider->getProviderRequestStatus(requestId);
    BOOST_REQUIRE(status);
    const auto expected = initial == State::SELECTION_RECEIVED ? State::EXECUTION_DONE : initial;
    BOOST_CHECK(status->state == expected);
    if (initial == State::EXECUTION_STARTED) {
      BOOST_CHECK_EQUAL(status->executionDoneTimestampUs, 0U);
    }
    else {
      BOOST_CHECK_GT(status->executionDoneTimestampUs, 0U);
    }
  }
}

BOOST_AUTO_TEST_CASE(CollaborationCompletionNotifiesBeforeFollowingFaceTransition)
{
  using State = ServiceProvider::ProviderRequestLifecycleState;
  const ndn::Name requestId("/spec231/scoped/request");
  std::vector<State> observed;
  Spec231ScopedFixture fixture("completion-order");
  fixture.provider->setProviderRequestLifecycleCallback(
    [&] (const ServiceProvider::ProviderRequestLifecycleStatus& status) {
      if (status.requestId == requestId) observed.push_back(status.state);
    });
  fixture.install([] (ServiceProvider::CollaborationContext&, const RequestMessage&) {});
  fixture.dispatch();
  fixture.provider->drainHandlerWorker();
  boost::asio::post(fixture.face.getIoContext(), [&] {
    fixture.provider->setProviderLifecycleForTest(
      requestId, fixture.serviceName, State::RESPONSE_PUBLISHED);
  });
  pumpFace(fixture.face, ndn::time::milliseconds(10));
  BOOST_REQUIRE_EQUAL(observed.size(), 2U);
  BOOST_CHECK(observed[0] == State::EXECUTION_DONE);
  BOOST_CHECK(observed[1] == State::RESPONSE_PUBLISHED);
}

BOOST_AUTO_TEST_CASE(CollaborationCompletionObserverCanDestroyProvider)
{
  using State = ServiceProvider::ProviderRequestLifecycleState;
  bool notified = false;
  Spec231ScopedFixture fixture("completion-observer-close");
  fixture.provider->setProviderRequestLifecycleCallback(
    [&] (const ServiceProvider::ProviderRequestLifecycleStatus& status) {
      if (status.state == State::EXECUTION_DONE) {
        fixture.registration.close();
        fixture.provider.reset();
        notified = true;
      }
    });
  fixture.install([] (ServiceProvider::CollaborationContext&, const RequestMessage&) {});
  fixture.dispatch();
  fixture.provider->drainHandlerWorker();
  pumpFace(fixture.face, ndn::time::milliseconds(10));
  BOOST_CHECK(notified);
  BOOST_CHECK(!fixture.provider);
}

/** Declared after callback inputs so cleanup precedes their destruction. */
struct Spec231ScopedCleanup
{
  explicit Spec231ScopedCleanup(Spec231ScopedFixture& value)
    : fixture(value)
  {
  }
  ~Spec231ScopedCleanup() { fixture.cleanup(); }
  Spec231ScopedFixture& fixture;
};

void
enableTestWithdrawal(NativeServiceDefinition& definition)
{
  definition.withdrawalPersistencePolicyId = "empty-service-policy";
  definition.handoffOwnerContextResolver = [](
    const ndn::Name&, const ndn::Name&, const std::string&)
    -> ndnsf::di::NativeConversationHandoffOwnerContextV1 {
    throw std::runtime_error("empty withdrawal must not resolve an Owner");
  };
}

ndnsf::di::NativeWithdrawalOptionsV1
testWithdrawalOptions()
{
  ndnsf::di::NativeWithdrawalOptionsV1 options;
  options.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  options.drainDeadline = options.deadline + std::chrono::milliseconds(250);
  options.maxConversations = 1;
  options.maxTotalBytes = 1024;
  options.persistencePolicyId = "empty-service-policy";
  return options;
}

void
runSpec231HostScopedDrainCase(bool reServe, bool withdraw = false)
{
  Spec231ScopedFixture fixture(reServe ? "host-replace" : "host-stop");
  auto host = std::make_shared<NativeInferenceProvider>(
    fixture.provider, std::make_shared<NativeAdapterRegistry>());
  auto definition = makeHostService(fixture.serviceName.toUri(), makeAcceptingAckHandler());
  if (withdraw)
    enableTestWithdrawal(definition);
  auto config = makeHostConfig(fixture.serviceName.toUri());
  std::atomic<bool> observerEntered{false};
  std::string observedFailure;
  config.nativeFailureObserver =
    std::make_shared<NativeProviderHandlerConfig::NativeFailureObserver>(
    [&] (const std::string&, const std::string& failure) {
      observedFailure = failure;
      observerEntered.store(true, std::memory_order_release);
      fixture.releaseFuture.wait();
    });
  // An intentionally invalid Native assignment reaches the production failure
  // observer. Holding this application callback keeps the real scoped handler
  // alive; no runner or protocol decision is replaced by the fixture.
  auto registration = std::make_shared<NativeServiceRegistration>(host->serve(definition, config));
  fixture.closeRegistration = [registration] { registration->close(); };
  fixture.waitForHandlers = [registration](std::chrono::milliseconds timeout) {
    return registration->drain(timeout);
  };
  Spec231ScopedCleanup cleanup(fixture);
  fixture.dispatch(ndn::Buffer{'{', '}'}, "/Backbone");
  BOOST_REQUIRE(fixture.pumpUntil([&] { return observerEntered.load(std::memory_order_acquire); }));
  BOOST_CHECK(!observedFailure.empty());
  if (withdraw) {
    const auto handle = registration->withdraw(testWithdrawalOptions());
    const auto result = handle.result(std::chrono::seconds(3));
    BOOST_CHECK(!result.closed);
    BOOST_CHECK_EQUAL(result.reason, "DRAIN_TIMEOUT");
    BOOST_CHECK(handle.status() == ndnsf::di::NativeWithdrawalStatusV1::Failed);
  }
  registration->close();
  BOOST_CHECK(!registration->drain(std::chrono::milliseconds::zero()));
  if (reServe) {
    BOOST_CHECK_THROW(host->serve(definition, config), std::logic_error);
  }
  else {
    BOOST_CHECK(!host->drain(std::chrono::milliseconds::zero()));
  }
  fixture.release();
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return registration->drain(std::chrono::milliseconds::zero());
  }));
  if (reServe) {
    auto successor = host->serve(definition, config);
    BOOST_REQUIRE(successor.valid());
    BOOST_CHECK(successor.drain(std::chrono::milliseconds::zero()));
  }
  BOOST_CHECK(host->drain(std::chrono::milliseconds::zero()));
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec231ScopedDrain)

BOOST_AUTO_TEST_CASE(WaitsForRunningHandlerAndKeepsTargetedWaiterSeparate)
{
  Spec231ScopedFixture fixture("running");
  std::atomic<bool> entered{false};
  Spec231ScopedCleanup cleanup(fixture);
  fixture.install([&] (ServiceProvider::CollaborationContext&, const RequestMessage&) {
    entered.store(true);
    fixture.releaseFuture.wait();
  });
  auto targeted = fixture.registration.makeTargetedHandlerDrainWaiter();
  fixture.dispatch();
  BOOST_REQUIRE(fixture.pumpUntil([&] { return entered.load(); }));
  BOOST_CHECK(targeted(std::chrono::milliseconds::zero()));
  BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
  fixture.registration.close();
  BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
  fixture.release();
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return fixture.waitForHandlers(std::chrono::milliseconds::zero());
  }));
  BOOST_CHECK_THROW(fixture.waitForHandlers(std::chrono::milliseconds(-1)), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(RegistrationCloseCancelsPendingExactRead)
{
  Spec231ScopedFixture fixture("read");
  std::atomic<bool> readStarted{false};
  std::atomic<bool> accepted{false};
  std::atomic<bool> exited{false};
  const auto missing = ndn::Name(fixture.peerName).append("missing-tensor");
  Spec231ScopedCleanup cleanup(fixture);
  fixture.install([&] (ServiceProvider::CollaborationContext& context, const RequestMessage&) {
    const auto result = context.fetchSignedExactData("held-tensor", missing,
      fixture.peerName, 5000, [] { return false; }, nullptr,
      [&] (std::exception_ptr error) {
        if (!error) { readStarted.store(true); }
      });
    accepted.store(result.has_value());
    exited.store(true);
  });
  fixture.dispatch();
  BOOST_REQUIRE(fixture.pumpUntil([&] { return readStarted.load(); }));
  BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
  fixture.registration.close();
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return fixture.waitForHandlers(std::chrono::milliseconds::zero());
  }));
  BOOST_CHECK(exited.load());
  BOOST_CHECK(!accepted.load());
}

static void
checkPreparationReadProgressAndDrain(bool holdMessageKey, bool shareCoreHandler = false)
{
  Spec231ScopedFixture fixture(holdMessageKey ? "mixed-key-fetch" : "mixed-body-fetch");
  if (shareCoreHandler) {
    fixture.provider->enableHandlerForCollaborationCompletions();
  }
  std::promise<std::function<bool(std::function<void()>)>> submitterPromise;
  auto submitterFuture = submitterPromise.get_future();
  std::atomic_bool readyRan{false};
  std::atomic_size_t unexpectedHandlers{0};
  const auto initialRequest = ndn::Name("/spec231/scoped/initial");
  const auto firstWaiter = ndn::Name("/spec231/scoped/missing-assignment-0");
  const auto secondWaiter = ndn::Name("/spec231/scoped/missing-scope-key");
  const auto queuedWaiter = ndn::Name("/spec231/scoped/missing-assignment-1");
  const auto makeReference = [&] (const std::string& label) {
    LargeDataReference reference;
    reference.dataName = makeProducerDataPrefix(fixture.requesterName, "NDNSF", "blob");
    reference.dataName.append(makeNamingLabelComponent(label))
      .append(makeNamingDigestComponent(std::string(64, 'a')))
      .append(makeNamingDigestComponent(std::string(64, 'b'))).append("PROTECTED")
      .append(makeNamingDigestComponent(std::string(64, 'c'))).append("DATA");
    reference.digest = "sha256:" + std::string(64, 'b');
    reference.objectType = "application/vnd.ndnsf.collaboration-assignment-v1";
    reference.plaintextSize = 16;
    return reference;
  };
  const auto first = makeReference("missing-assignment-0");
  const auto second = makeReference("missing-scope-key");
  const auto queued = makeReference("missing-assignment-1");
  const auto attribute = makeAbeServiceAttribute(fixture.serviceName, "SERVICE");
  const auto firstEpoch = "0000000000000001";
  const auto secondEpoch = "0000000000000002";
  const auto keyPrefix = [&](const std::string& epoch) {
    return makeHybridMessageKeyDataName(fixture.serviceName, fixture.requesterName, attribute, epoch);
  };
  const auto firstKey = keyPrefix(firstEpoch);
  const auto secondKey = keyPrefix(secondEpoch);
  const auto makeBody = [&](const ndn::Name& name, const std::string& epoch) {
    HybridMessageEnvelope envelope;
    envelope.setKeyId(makeHybridMessageKeyName(fixture.serviceName, fixture.requesterName,
      attribute, epoch).toUri(ndn::name::UriFormat::CANONICAL));
    envelope.setEpochId(epoch);
    envelope.setMessageType("REQUEST-LARGE");
    // This fixture withholds the MessageKey after the signed body is received.
    envelope.setNonce(ndn::Buffer(HybridMessageCrypto::NONCE_SIZE));
    envelope.setCipherText(ndn::Buffer(16));
    envelope.setAuthTag(ndn::Buffer(HybridMessageCrypto::TAG_SIZE));
    const auto wire = envelope.WireEncode();
    auto data = std::make_shared<ndn::Data>(ndn::Name(name).appendSegment(0));
    data->setContent(ndn::span<const uint8_t>(wire.data(), wire.size()));
    data->setFinalBlock(ndn::name::Component::fromSegment(0));
    fixture.keyChain.sign(*data, ndn::security::signingByCertificate(fixture.requesterCert));
    return data;
  };
  const auto firstBody = holdMessageKey ? makeBody(first.dataName, firstEpoch) : nullptr;
  const auto secondBody = holdMessageKey ? makeBody(second.dataName, secondEpoch) : nullptr;
  bool firstInterest = false;
  bool secondInterest = false;
  bool queuedInterest = false;
  ndn::signal::ScopedConnection observe = fixture.face.onSendInterest.connect(
    [&] (const ndn::Interest& interest) {
      const auto& name = interest.getName();
      if (holdMessageKey) {
        for (const auto& body : {firstBody, secondBody}) {
          if (name.isPrefixOf(body->getName())) {
            boost::asio::post(fixture.face.getIoContext(), [&, body] { fixture.face.receive(*body); });
          }
        }
        firstInterest |= firstKey.isPrefixOf(name);
        secondInterest |= secondKey.isPrefixOf(name);
      }
      else {
        firstInterest |= first.dataName.isPrefixOf(name);
        secondInterest |= second.dataName.isPrefixOf(name);
      }
      queuedInterest |= queued.dataName.isPrefixOf(name);
    });
  Spec231ScopedCleanup cleanup(fixture);
  fixture.install([&] (ServiceProvider::CollaborationContext& ctx, const RequestMessage&) {
    if (ctx.role() == "initial") {
      submitterPromise.set_value(ctx.makeDependencyCompletionSubmitter(shareCoreHandler));
    }
    else {
      ++unexpectedHandlers;
    }
  });
  fixture.dispatch({}, "initial", initialRequest);
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return submitterFuture.wait_for(std::chrono::milliseconds::zero()) == std::future_status::ready;
  }));
  const auto submit = submitterFuture.get();
  fixture.dispatch(encodeLargeDataReferencePayload(first), "reader", firstWaiter);
  fixture.dispatch({}, "reader", secondWaiter, {{"input-scope", second.dataName}});
  BOOST_REQUIRE(fixture.pumpUntil([&] { return firstInterest && secondInterest; }));
  BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
  fixture.dispatch(encodeLargeDataReferencePayload(queued), "reader", queuedWaiter);
  BOOST_REQUIRE(submit([&] { readyRan.store(true); }));
  BOOST_REQUIRE(fixture.pumpUntil([&] { return readyRan.load(); }));
  BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
  BOOST_CHECK(!queuedInterest);
  fixture.registration.close();
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return readyRan.load() && fixture.waitForHandlers(std::chrono::milliseconds::zero());
  }));
  BOOST_CHECK(!queuedInterest);
  BOOST_CHECK_EQUAL(unexpectedHandlers.load(), 0U);
}

BOOST_AUTO_TEST_CASE(CloseDuringExternalAssignmentPreparationDrainsWithoutHandler)
{
  checkPreparationReadProgressAndDrain(false);
}

BOOST_AUTO_TEST_CASE(ColdPreparationKeysDoNotBlockReadyDependencies)
{
  checkPreparationReadProgressAndDrain(true);
}

BOOST_AUTO_TEST_CASE(ColdPreparationKeysReleaseTheCoreHandler)
{
  checkPreparationReadProgressAndDrain(true, true);
}

BOOST_AUTO_TEST_CASE(ClosedQueuedHandlerReleasesItsLeaseWithoutExecution)
{
  Spec231ScopedFixture fixture("queued");
  std::atomic<bool> blocked{false};
  std::atomic<size_t> handlers{0};
  Spec231ScopedCleanup cleanup(fixture);
  BOOST_REQUIRE(fixture.provider->postHandlerForTest([&] {
    blocked.store(true);
    fixture.releaseFuture.wait();
  }));
  BOOST_REQUIRE(fixture.pumpUntil([&] { return blocked.load(); }));
  fixture.install([&] (ServiceProvider::CollaborationContext&, const RequestMessage&) {
    ++handlers;
  });
  fixture.dispatch();
  BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
  fixture.registration.close();
  BOOST_CHECK(!fixture.waitForHandlers(std::chrono::milliseconds::zero()));
  fixture.release();
  BOOST_REQUIRE(fixture.pumpUntil([&] {
    return fixture.waitForHandlers(std::chrono::milliseconds::zero());
  }));
  BOOST_CHECK_EQUAL(handlers.load(), 0U);
}

BOOST_AUTO_TEST_CASE(RejectedQueueAndThrowingHandlerReleaseTheirLeases)
{
  {
    Spec231ScopedFixture fixture("queue-full");
    std::atomic<bool> blocked{false};
    std::atomic<size_t> handlers{0};
    Spec231ScopedCleanup cleanup(fixture);
    BOOST_REQUIRE(fixture.provider->postHandlerForTest([&] {
      blocked.store(true);
      fixture.releaseFuture.wait();
    }));
    BOOST_REQUIRE(fixture.pumpUntil([&] { return blocked.load(); }));
    size_t queued = 0;
    while (queued < 2048 && fixture.provider->postHandlerForTest([] {})) {
      ++queued;
    }
    BOOST_REQUIRE_LT(queued, 2048U);
    fixture.install([&] (ServiceProvider::CollaborationContext&, const RequestMessage&) {
      ++handlers;
    });
    fixture.dispatch();
    BOOST_CHECK(fixture.waitForHandlers(std::chrono::milliseconds::zero()));
    BOOST_CHECK_EQUAL(handlers.load(), 0U);
  }
  {
    Spec231ScopedFixture fixture("throw");
    std::atomic<bool> entered{false};
    Spec231ScopedCleanup cleanup(fixture);
    fixture.install([&] (ServiceProvider::CollaborationContext&, const RequestMessage&) {
      entered.store(true);
      throw std::runtime_error("expected scoped handler failure");
    });
    fixture.dispatch();
    BOOST_REQUIRE(fixture.pumpUntil([&] { return entered.load(); }));
    BOOST_REQUIRE(fixture.pumpUntil([&] {
      return fixture.waitForHandlers(std::chrono::milliseconds::zero());
    }));
  }
}

BOOST_AUTO_TEST_CASE(EmptyWithdrawalWaitsForOrdinaryHandler)
{
  runSpec231HostScopedDrainCase(false, true);
}

BOOST_AUTO_TEST_CASE(EmptyWithdrawalClosesAnIdleRegistration)
{
  Spec231ScopedFixture fixture("withdraw-idle");
  auto host = std::make_shared<NativeInferenceProvider>(
    fixture.provider, std::make_shared<NativeAdapterRegistry>());
  auto definition = makeHostService(fixture.serviceName.toUri(), makeAcceptingAckHandler());
  enableTestWithdrawal(definition);
  auto registration = host->serve(definition, makeHostConfig(fixture.serviceName.toUri()));
  const auto handle = registration.withdraw(testWithdrawalOptions());
  const auto result = handle.result(std::chrono::seconds(3));
  BOOST_CHECK(result.closed);
  BOOST_CHECK(!result.forced);
  BOOST_CHECK_EQUAL(result.reason, "EMPTY");
  BOOST_CHECK(registration.closed());
  BOOST_CHECK(host->drain(std::chrono::seconds(2)));
}

BOOST_AUTO_TEST_CASE(NativeServiceAndHostDrainWaitForOrdinaryHandler)
{
  runSpec231HostScopedDrainCase(false);
}

BOOST_AUTO_TEST_CASE(NativeHostRejectsReplacementUntilOldOrdinaryHandlerDrains)
{
  runSpec231HostScopedDrainCase(true);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndn_service_framework::test
