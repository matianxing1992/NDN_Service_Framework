#include "dynamic-common.hpp"
#include <algorithm>
#include <openssl/sha.h>
#include <set>
#include <string_view>

namespace {
std::string
sha256Hex(const std::string& bytes)
{
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest);
  std::ostringstream text;
  for (auto value : digest)
    text << std::hex << std::setw(2) << std::setfill('0') << unsigned(value);
  return text.str();
}
} // namespace

int main(int argc,char** argv) try {
  using namespace dynamic204;
  Options options(argc,argv);
  const auto mode=options.get("--mode"),session=options.get("--session"),originPath=options.get("--origin");
  const bool participationStudy = options.number("--participation-study", 0) == 1;
  if (participationStudy && mode != "SOLICIT")
    throw std::invalid_argument("participation study requires SOLICIT");
  const auto flag = [&](const std::string& name) {
    const int value = options.number(name, 0);
    if (value != 0 && value != 1) throw std::invalid_argument(name + " must be 0 or 1");
    return value == 1;
  };
  const bool excludeDeclined = flag("--exclude-declined");
  const bool filterResources = flag("--filter-resources");
  if ((excludeDeclined || filterResources) && (!participationStudy || mode != "SOLICIT"))
    throw std::invalid_argument("feedback strategy requires SOLICIT participation study");
  if (filterResources && !excludeDeclined)
    throw std::invalid_argument("resource filtering requires decline exclusion");
  // Opt-in equal-budget control: two attempts only for the non-participation
  // SOLICIT arm.  NSC and gRPC are already bounded by their two peers.
  const bool equalAttempts = flag("--equal-attempts");
  if (equalAttempts && (mode != "SOLICIT" || participationStudy))
    throw std::invalid_argument("equal attempts requires non-participation SOLICIT");
  const int maxAttempts = equalAttempts ? 2 : 3;
  // Opt-in collection window study.  Only the normal V3 F/U policy is valid.
  const auto studyWindow = options.get("--study-ack-ms");
  if (options.values.count("--study-ack-ms") && studyWindow != "175" && studyWindow != "250")
    throw std::invalid_argument("study ack window must be 175 or 250");
  const int studyAckMs = options.number("--study-ack-ms", 0);
  if (studyAckMs && (!participationStudy || mode != "SOLICIT"
                     || !excludeDeclined || !filterResources))
    throw std::invalid_argument("window study requires SOLICIT F/U policy");
  // Opt-in last-attempt timing policy.  It only applies to the paired ACK
  // window study and is never enabled by an older profile or matrix.
  const bool reserveLastRetry = flag("--reserve-last-retry");
  if (reserveLastRetry && (!studyAckMs || !participationStudy
                           || mode != "SOLICIT" || !excludeDeclined
                           || !filterResources))
    throw std::invalid_argument("reserve-last-retry requires SOLICIT F/U window study");
  if(mode!="SOLICIT" && mode!="ADS100" && mode!="ADS1000" && mode!="ADS_EVENT"
      && mode!="ADS_COARSE")
    throw std::invalid_argument("mode");
  const bool closeOnBest = flag("--close-on-best");
  if (closeOnBest &&
      (studyAckMs != 250 || reserveLastRetry || !participationStudy || !excludeDeclined))
    throw std::invalid_argument(
      "best closure requires the immediate 250 ms participation study");
  const ndn::Name identity("/example/hello/user"),controller("/example/hello/controller"),service("/HELLO");
  const ndn::Name group(options.get("--group"));
  const std::vector<ndn::Name> providers{ndn::Name("/example/hello/provider/A"),ndn::Name("/example/hello/provider/B")};
  const auto windowMs=options.number("--window-ms",60000);
  const auto periodMs=options.number("--period-ms",4700);
  if (studyAckMs && (windowMs != 60000 || periodMs != 4700))
    throw std::invalid_argument("window study schedule");
  if(periodMs!=100 && periodMs!=1000 && periodMs!=4700)
    throw std::invalid_argument("unsupported period");
  if(windowMs<1000 || windowMs>60000 || session.empty()) throw std::invalid_argument("window/session");
  std::ifstream planFile(options.get("--task-plan"));
  if (!planFile) throw std::invalid_argument("missing frozen task plan");
  std::string planText(131073, '\0');
  planFile.read(planText.data(), planText.size());
  planText.resize(static_cast<size_t>(planFile.gcount()));
  if (planText.size() > 131072) throw std::invalid_argument("task plan too large");
  const auto taskPlan = decodeTaskPlan(Json::parse(planText), windowMs, periodMs);
  Records records(options.get("--records"));
  // v2 only: record the strategy values this process actually parsed, so an
  // archive cannot silently claim an arm other than the executed one.
  if (excludeDeclined)
    records.write({{"event","strategy"},{"mode",mode},
      {"participation_study",participationStudy},{"filter_resources",filterResources},
      {"close_on_best",closeOnBest},
      {"exclude_declined",excludeDeclined},
      {"retry_policy",reserveLastRetry ? "reserve-last-empty-v1"
                                       : "exclude-confirmed-decline-v1"},
      {"attempt_ms",600},{"ack_ms",studyAckMs ? studyAckMs : 250},
      {"max_attempts",3},{"mono_ns",nowNs()}});
  // Bounded window-study observations; the callback performs no I/O.
  constexpr size_t LIFECYCLE_LIMIT = 117;
  std::vector<Json> lifecycleRows;
  std::mutex lifecycleMutex;
  size_t lifecycleOverflow = 0;
  bool lifecycleRegistered = false;
  auto recordLifecycle = [&](const nsf::ServiceUser::RequestLifecycleStatus& status) {
    using State = nsf::ServiceUser::RequestLifecycleState;
    if (status.state != State::REQUEST_PUBLISHED && status.state != State::ACK_MATCHED) return;
    const auto mono = nowNs();
    std::lock_guard<std::mutex> lock(lifecycleMutex);
    if (lifecycleRows.size() >= LIFECYCLE_LIMIT) { ++lifecycleOverflow; return; }
    lifecycleRows.push_back({{"event","ack_lifecycle"},
      {"state",nsf::ServiceUser::requestLifecycleStateToString(status.state)},
      {"request_id",status.requestId.toUri()},{"mono_ns",mono}});
  };
  // Record only authenticated public binding metadata, never token key material.
  const auto responseBinding = [](const nsf::ResponseMessage& response) {
    Json binding = Json::object();
    const auto expiry = response.getValidatedBatchExpiryMs();
    const auto boot = response.getProviderBootEpoch();
    const auto generation = response.getRegistrationGeneration();
    binding["targeted.providerBootEpoch"] = boot ? Json(std::to_string(boot)) : Json(nullptr);
    binding["targeted.registrationGeneration"] = generation ? Json(std::to_string(generation)) : Json(nullptr);
    binding["targeted.expiresAtMs"] = expiry ? Json(std::to_string(*expiry)) : Json(nullptr);
    binding["targeted.batchCount"] = response.getValidatedBatchCount();
    return binding;
  };
  ndn::Face face;ndn::KeyChain keys;ndn::Scheduler scheduler(face.getIoContext());
  const auto cert=certificate(keys,identity);keys.setDefaultIdentity(keys.getPib().getIdentity(identity));
  nsf::CertificatePublisher publisher(face,keys,identity);
  std::map<ndn::Name,ndn::security::Certificate> certs;
  for(const auto& name:providers)certs.emplace(name,certificate(keys,name));
  std::map<ndn::Name,Snapshot> cache;
  std::map<ndn::Name,Snapshot> statusCache;
  uint64_t invalid=0,sequence=0,terminals=0,t0=0,t1=0;
  bool started=false,draining=false,warmReady=false;
  auto accept=[&](const ndn::Data& data,const ndn::Name& producer,const char* source) {
    try {
      const bool coarseAd=mode=="ADS_COARSE" && std::string_view(source)=="SVS-advertisement";
      auto& destination=mode=="ADS_COARSE" && std::string_view(source)=="fresh-status"
        ? statusCache : cache;
      const auto s=verifySnapshot(data,certs.at(producer),session,nowNs(),
                                  coarseAd ? COARSE_AD_TTL_NS : TTL_NS);
      const auto old=destination.find(producer);
      if(old!=destination.end() && s.sequence<=old->second.sequence) {
        records.write({{"event","advertisement_rejected"},{"reason","old_or_duplicate_sequence"},
                       {"provider",producer.toUri()},{"mono_ns",nowNs()}});return;
      }
      destination.insert_or_assign(producer,s);
      records.write({{"event","snapshot_accepted"},{"source",source},{"snapshot",snapshotJson(s)},
                     {"mono_ns",nowNs()}});
    }catch(const std::exception& e) {
      // Malformed/stale input is rejected, never used for selection.
      records.write({{"event","advertisement_rejected"},{"reason",e.what()},
                     {"provider",producer.toUri()},{"mono_ns",nowNs()}});
    }
  };
  std::unique_ptr<AdvertisementBus> discovery;
  if(mode!="SOLICIT") discovery=std::make_unique<AdvertisementBus>(group,identity,session,face,keys,cert,
    [&](const ndn::svs::SVSPubSub::SubscriptionData& publication) {
      // Copy off the library callback; cache ownership remains on the Face IO.
      if(publication.data.empty() || publication.data.size()>8192)return;
      ndn::Buffer owned(publication.data.begin(),publication.data.end());
      boost::asio::post(face.getIoContext(),[&,owned=std::move(owned)] {
        try {
          const auto& bytes=owned;
          if(bytes.empty() || bytes.size()>8192)throw std::runtime_error("advertisement wire length");
          ndn::Block block(ndn::span<const uint8_t>{bytes.data(),bytes.size()});
          if(block.size()!=bytes.size())throw std::runtime_error("trailing inner wire bytes");
          ndn::Data data(block);
          ndn::Name producer;
          for(const auto& p:providers)if(statusPrefix(p).isPrefixOf(data.getName()))producer=p;
          if(producer.empty())throw std::runtime_error("unexpected advertisement producer");
          accept(data,producer,"SVS-advertisement");
        }catch(const std::exception& e) {
          records.write({{"event","advertisement_rejected"},{"reason",e.what()},{"mono_ns",nowNs()}});
        }
      });
    });
  struct Refresh {
    int pending = 2;
    bool resumed = false;
    ndn::scheduler::ScopedEventId timer;
    std::vector<ndn::ScopedPendingInterestHandle> interests;
  };
  struct Task {
    uint64_t sequence,begin,deadline;std::string command;int attempts=0;
    TaskDescription description{1, false, false};
    std::set<ndn::Name> unansweredTargets;
    // Only a confirmed admission rejection of this task may add a name here.
    std::set<ndn::Name> declinedProviders;
    int successAttempt=0;std::string successProvider,successRequestId;uint64_t successResponseNs=0;
    bool terminal=false;ndn::scheduler::ScopedEventId timer;
    // Consecutive actual empty settlements; any other outcome resets it.
    size_t emptyStreak=0;
    // Owned last-attempt reservation timer; finish() and teardown cancel it.
    ndn::scheduler::ScopedEventId reserveTimer;
    std::shared_ptr<Refresh> refreshOwner;
  };
  struct Attempt {
    std::shared_ptr<Task> task;int index;uint64_t begin,deadline;
    bool settled=false;ndn::Name target;ndn::scheduler::EventId timer;
    std::mutex selectionMutex;ndn::Name selected;bool ackDecisionComplete=false;
    ndn::Name requestId;
    // Effective ACK collection window actually handed to the Core.
    uint64_t ackWindowNs=0;
    // Value snapshot at submission; the ACK worker never reads mutable Task state.
    std::set<ndn::Name> excluded;
  };
  std::function<void()> next;
  std::function<void(std::shared_ptr<Task>)> submit,refresh;
  std::function<void(std::shared_ptr<Task>,std::string)> finish;
  std::function<void(std::shared_ptr<Attempt>,const nsf::ResponseMessage*)> settle;
  std::shared_ptr<Task> activeTask;
  size_t arrivalIndex = 0;
  ndn::scheduler::ScopedEventId arrivalTimer;
  ndn::scheduler::ScopedEventId drainTimer;
  // Native workers join before all callback-owned experiment state is released.
  {
    nsf::ServiceUser user(face,group,cert,certificate(keys,controller),options.get("--trust"));
    user.init();user.setUseTokens(true);user.fetchPermissionsFromController(controller);
    finish=[&](const std::shared_ptr<Task>& task,std::string outcome) {
      if(task->terminal)return;
      const auto now=nowNs();
      if(outcome=="success" && now>=task->deadline)outcome="timeout";
      task->terminal=true;task->timer.cancel();++terminals;
      task->reserveTimer.cancel();
      task->refreshOwner.reset();
      if (activeTask == task) activeTask.reset();
      records.write({{"event","terminal"},{"sequence",task->sequence},{"command",task->command},
                     {"mode",mode},{"begin_ns",task->begin},{"deadline_ns",task->deadline},
                     {"terminal_ns",now},{"terminal",outcome},{"attempts",task->attempts},
                     {"success_attempt",task->successAttempt},{"success_provider",task->successProvider},
                     {"success_request_id",task->successRequestId},{"success_response_ns",task->successResponseNs}});
    };
    refresh=[&](const std::shared_ptr<Task>& task) {
      if(task->terminal)return;
      const auto now=nowNs();if(now>=task->deadline){finish(task,"timeout");return;}
      auto round=std::make_shared<Refresh>();
      task->refreshOwner = round;
      const std::weak_ptr<Task> weakTask = task;
      const std::weak_ptr<Refresh> weakRound = round;
      auto resume=[&,weakTask,weakRound] {
        const auto task = weakTask.lock();
        const auto round = weakRound.lock();
        if (!task || !round || task->terminal || task->refreshOwner != round) return;
        if(round->resumed)return;round->resumed=true;round->timer.cancel();
        round->interests.clear();
        task->refreshOwner.reset();
        if(!task->terminal)submit(task);
      };
      const auto budget=std::min<uint64_t>(120,(task->deadline-now)/1000000);
      if (!budget) {
        // Less than one millisecond remains; the owned deadline timer closes the task.
        task->refreshOwner.reset();
        return;
      }
      round->timer=scheduler.schedule(ndn::time::milliseconds(budget),resume);
      for(const auto& producer:providers) {
        ndn::Interest interest(ndn::Name(statusPrefix(producer)).append(session)
          .appendNumber(task->sequence).appendNumber(task->attempts).appendVersion(now));
        interest.setMustBeFresh(true);interest.setInterestLifetime(ndn::time::milliseconds(budget));
        records.write({{"event","refresh_interest"},{"provider",producer.toUri()},
                       {"sequence",task->sequence},{"mono_ns",nowNs()}});
        auto complete = [weakRound,resume] {
          if (const auto round = weakRound.lock()) {
            if (!round->resumed && --round->pending == 0) resume();
          }
        };
        round->interests.emplace_back(face.expressInterest(interest,
          [&,producer,weakTask,weakRound,complete](const auto&,const ndn::Data& data) {
            const auto task = weakTask.lock();
            const auto round = weakRound.lock();
            if (!task || !round || task->terminal || task->refreshOwner != round) return;
            accept(data,producer,"fresh-status");complete();
          },[complete](const auto&,const auto&) {complete();},
          [complete](const auto&) {complete();}));
      }
    };
    settle=[&](const std::shared_ptr<Attempt>& attempt,const nsf::ResponseMessage* response) {
      const auto task=attempt->task;
      bool success=false;
      bool explicitNonExecution=false;
      bool responseLate=false;
      uint64_t responseNs=0;
      ndn::Name selected;
      if(response) {
        const auto name=ndn::Name(response->getProviderIdentity());
        ndn::Name expected=attempt->target;
        if(mode=="SOLICIT") {
          std::lock_guard<std::mutex> lock(attempt->selectionMutex);expected=attempt->selected;
        }
        selected=expected;
        const bool identityOk=certs.count(name) && !response->getDataName().empty()
          && name.isPrefixOf(ndn::Name(response->getDataName())) && !response->getWireDigest().empty()
          && !expected.empty() && expected==name;
        const bool echo=stringPayload(response->getPayload())==task->command;
        success=response->getStatus() && identityOk && echo;
        explicitNonExecution=!response->getStatus() && identityOk && echo
          && response->getErrorInfo()=="task ineligible at admission";
        const bool contradicts=(!response->getProviderIdentity().empty()
          && (!certs.count(name) || expected.empty() || expected!=name))
          || (!response->getDataName().empty()
              && (name.empty() || !name.isPrefixOf(ndn::Name(response->getDataName()))));
        if(contradicts || (response->getStatus() && !success))++invalid;
        const auto observed=nowNs();
        responseNs=observed;
        responseLate=attempt->settled || task->terminal
          || observed>=(mode=="SOLICIT" ? task->deadline : attempt->deadline);
        Json record{{"event","attempt_response"},{"sequence",task->sequence},{"attempt",attempt->index},
          {"provider",response->getProviderIdentity()},{"status",response->getStatus()},
          {"request_id",attempt->requestId.toUri()},
          {"identity_verified",identityOk},{"echo_verified",echo},
          {"late",responseLate},
          {"error",response->getErrorInfo()},{"mono_ns",observed},
          {"data_name",response->getDataName()},
          {"wire_digest",response->getWireDigest()},
          {"response_binding",responseBinding(*response)}};
        if (excludeDeclined) record["echo_sha256"] = sha256Hex(stringPayload(response->getPayload()));
        records.write(record);
      }
      if(attempt->settled)return;
      bool executionPossible=false;
      if(mode=="SOLICIT") {
        std::lock_guard<std::mutex> lock(attempt->selectionMutex);
        selected=attempt->selected;
        executionPossible=!attempt->ackDecisionComplete || !selected.empty();
      }
      const auto now=nowNs();
      if(mode=="SOLICIT" && !response && executionPossible && now<task->deadline
         && !task->terminal) {
        // A local timeout cannot prove that a selected Provider did not execute.
        attempt->timer.cancel();
        attempt->timer=scheduler.schedule(
          ndn::time::nanoseconds(task->deadline-now),[&,attempt]{settle(attempt,nullptr);});
        records.write({{"event","uncertain_execution_wait"},{"sequence",task->sequence},
          {"attempt",attempt->index},{"request_id",attempt->requestId.toUri()},
          {"deadline_ns",task->deadline},{"mono_ns",now}});
        return;
      }
      if(mode=="ADS_COARSE" && !response && !attempt->target.empty())
        task->unansweredTargets.insert(attempt->target);
      attempt->settled=true;attempt->timer.cancel();
      const auto successDeadline=mode=="SOLICIT" ? task->deadline : attempt->deadline;
      std::string reason;
      if(task->terminal) reason=now>=task->deadline ? "expired" : "uncertain";
      else if(success && now<successDeadline) reason="success";
      else if(now>=task->deadline) reason="expired";
      else if(mode=="SOLICIT" && explicitNonExecution && !responseLate) reason="declined";
      else if(mode=="SOLICIT" && !executionPossible && !response) reason="empty";
      else reason="uncertain";
      if(excludeDeclined && reason=="declined" && !selected.empty())
        task->declinedProviders.insert(selected);
      task->emptyStreak = reason=="empty" ? task->emptyStreak + 1 : 0;
      // v2 only; v1 archives keep their original event set.
      if (excludeDeclined)
        records.write({{"event","attempt_settled"},{"sequence",task->sequence},
          {"attempt",attempt->index},{"request_id",attempt->requestId.toUri()},
          {"settled_ns",now},{"reason",reason}});
      if(task->terminal)return;
      if(reason=="success") {
        task->successAttempt=attempt->index;task->successProvider=response->getProviderIdentity();
        task->successRequestId=attempt->requestId.toUri();task->successResponseNs=excludeDeclined ? responseNs : now;
        finish(task,"success");return;
      }
      if(mode=="SOLICIT" && executionPossible && !explicitNonExecution) {
        finish(task,excludeDeclined && reason=="expired" ? "timeout" : "uncertain_execution");
        return;
      }
      if(excludeDeclined && response && !executionPossible) {
        // A response without a published selection is contradictory; never retry.
        finish(task,"uncertain_execution");return;
      }
      if(now>=task->deadline){finish(task,"timeout");return;}
      if(task->attempts>=maxAttempts){finish(task,"attempts_exhausted");return;}
      if (reserveLastRetry && reason=="empty" && task->attempts==2
          && task->emptyStreak>=2 && attempt->ackWindowNs) {
        // Only two known empty settlements reserve the last attempt.  Preserve
        // one full ACK window inside the remaining hold and otherwise retry now.
        const auto remaining = task->deadline - now;
        if (remaining >= 2 * attempt->ackWindowNs) {
          const std::weak_ptr<Task> weakTask = task;
          task->reserveTimer = scheduler.schedule(
            ndn::time::nanoseconds(remaining / 2), [&,weakTask] {
              if (const auto task = weakTask.lock(); task && !task->terminal)
                submit(task);
            });
          return;
        }
      }
      if(mode=="SOLICIT")submit(task);else refresh(task);
    };
    submit=[&](const std::shared_ptr<Task>& task) {
      if(task->terminal)return;
      const auto now=nowNs();
      if(now>=task->deadline){finish(task,"timeout");return;}
      if(task->attempts>=maxAttempts){finish(task,"attempts_exhausted");return;}
      auto attempt=std::make_shared<Attempt>();attempt->task=task;attempt->index=task->attempts+1;
      attempt->begin=now;attempt->deadline=std::min<uint64_t>(task->deadline,now+600000000ULL);
      attempt->excluded=task->declinedProviders;
      std::map<ndn::Name,Snapshot> visible;
      if(mode!="SOLICIT") {
        int bestScore = 0;
        int untriedScore = 0;
        ndn::Name untried;
        visible=cache;
        if(mode=="ADS_COARSE") {
          for(const auto& entry:statusCache) {
            if(entry.second.expires>now) visible.insert_or_assign(entry.first,entry.second);
          }
        }
        for(const auto& entry:visible) {
          const auto& s=entry.second;if(!s.available || s.expires<=now)continue;
          const int score = taskScore(task->description, s.available,
                                      s.computeUnits, s.memoryUnits);
          if (score > bestScore) {
            bestScore = score;
            attempt->target = entry.first;
          }
          if (score > untriedScore && !task->unansweredTargets.count(entry.first)) {
            untriedScore = score;
            untried = entry.first;
          }
        }
        if (!untried.empty()) attempt->target = untried;
        if(attempt->target.empty()) {
          records.write({{"event","no_cached_candidate"},{"sequence",task->sequence},{"attempt",attempt->index},{"mono_ns",now}});
          refresh(task);return;
        }
      }
      const int budget=std::max<int>(1,(attempt->deadline-now)/1000000);
      // First logical task protects the initial trust/history warm-up; every
      // later task uses the configured study window, always clipped to budget.
      const int effectiveAckMs = studyAckMs
        ? std::min<int>(task->sequence == 1 ? 250 : studyAckMs, budget)
        : std::min(250, budget);
      attempt->ackWindowNs = static_cast<uint64_t>(effectiveAckMs) * 1000000ULL;
      ++task->attempts;
      attempt->timer=scheduler.schedule(ndn::time::milliseconds(budget),[&,attempt]{settle(attempt,nullptr);});
      nsf::RequestMessage request;
      ndn::Buffer payload(reinterpret_cast<const uint8_t*>(task->command.data()),task->command.size());
      request.setPayload(payload,payload.size());
      const auto descriptor = taskJson(task->description).dump();
      request.setDiscoveryPayload(ndn::Buffer(
        reinterpret_cast<const uint8_t*>(descriptor.data()), descriptor.size()));
      auto timeout=[&,attempt](const ndn::Name&) {boost::asio::post(face.getIoContext(),[&,attempt]{settle(attempt,nullptr);});};
      auto response=[&,attempt](const nsf::ResponseMessage& response) {
        boost::asio::post(face.getIoContext(),[&,attempt,response]{settle(attempt,&response);});
      };
      try {
        ndn::Name id;
        if (mode == "SOLICIT") {
          // The hint and the final decision use the same eligibility checks.
          // Recheck freshness at selection, after any outstanding decryptions.
          const auto eligible = [&, attempt](const nsf::AckSelectionCandidate& c,
                                             uint64_t at, size_t& sufficient,
                                             size_t& excluded) {
            try {
              const auto j = Json::parse(stringPayload(c.ack.getPayload()));
              const auto observed = unsignedField(j, "observed_ns");
              const int score = participationStudy && !excludeDeclined ? 1 :
                taskScore(attempt->task->description, j.at("available").get<bool>(),
                          resourceUnits(j, "compute_units"), resourceUnits(j, "memory_units"));
              const bool declined = excludeDeclined && attempt->excluded.count(c.providerName);
              sufficient += score > 0;
              excluded += declined;
              return c.authenticationEvidence.trustSchemaValidated &&
                     c.authenticationEvidence.signerIdentity == c.providerName.toUri() &&
                     certs.count(c.providerName) && c.ack.getStatus() &&
                     j.at("task") == taskJson(attempt->task->description) &&
                     (!excludeDeclined || observed >= attempt->begin) &&
                     observed <= at && at - observed < TTL_NS &&
                     ((!filterResources && participationStudy) || score > 0) && !declined;
            }
            catch (const std::exception&) {
              return false;
            }
          };
          struct CoverageObservation
          {
            size_t calls = 0;
            bool closed = false;
          };
          const auto coverageObservation = std::make_shared<CoverageObservation>();
          nsf::CollaborationAckCoverageHandler coverage;
          if (closeOnBest && task->sequence > 1) {
            // This study orders eligible offers by name. A provider that has
            // not replied can still win. A provider that already replied and
            // fails the same eligibility check cannot send a second ACK for
            // this request, so it no longer constrains the best possible offer.
            coverage = [eligible, providers, attempt, coverageObservation](
                         const auto& candidates) {
              ++coverageObservation->calls;
              const auto at = nowNs();
              std::optional<ndn::Name> bestPossible;
              bool bestAlreadyEligible = false;
              for (const auto& name : providers) {
                if (attempt->excluded.count(name)) {
                  continue;
                }
                const auto candidate = std::find_if(
                  candidates.begin(), candidates.end(),
                  [&name](const auto& item) { return item.providerName == name; });
                bool alreadyEligible = false;
                if (candidate != candidates.end()) {
                  size_t sufficient = 0;
                  size_t excluded = 0;
                  alreadyEligible = eligible(*candidate, at, sufficient, excluded);
                  if (!alreadyEligible) {
                    continue;
                  }
                }
                if (!bestPossible || name < *bestPossible) {
                  bestPossible = name;
                  bestAlreadyEligible = alreadyEligible;
                }
              }
              coverageObservation->closed = bestPossible && bestAlreadyEligible;
              return coverageObservation->closed;
            };
          }
          auto select = [&, attempt, eligible, coverageObservation](
                          const std::vector<nsf::AckSelectionCandidate>& candidates) {
            std::vector<nsf::AckSelectionCandidate> selected;
            Json observed=Json::array();
            const auto selectionNow = nowNs();
            size_t resourceEligible=0, excluded=0;
            for(const auto& c:candidates) {
              observed.push_back({{"provider",c.providerName.toUri()},{"authenticated",c.authenticationEvidence.trustSchemaValidated},
                {"signer",c.authenticationEvidence.signerIdentity},{"status",c.ack.getStatus()},
                {"message",stringPayload(c.ack.getPayload())},
                {"request_id",c.requestId.toUri()},{"service",c.serviceName.toUri()}});
              if (eligible(c, selectionNow, resourceEligible, excluded))
                selected.push_back(c);
            }
            std::sort(selected.begin(),selected.end(),[&](const auto& a,const auto& b) {
              if (participationStudy) return a.providerName < b.providerName;
              const auto left = Json::parse(stringPayload(a.ack.getPayload()));
              const auto right = Json::parse(stringPayload(b.ack.getPayload()));
              const auto leftScore = taskScore(attempt->task->description, true,
                resourceUnits(left,"compute_units"), resourceUnits(left,"memory_units"));
              const auto rightScore = taskScore(attempt->task->description, true,
                resourceUnits(right,"compute_units"), resourceUnits(right,"memory_units"));
              return leftScore == rightScore ? a.providerName < b.providerName : leftScore > rightScore;
            });
            const size_t remaining = selected.size();
            if(selected.size()>1)selected.resize(1);
            {std::lock_guard<std::mutex> lock(attempt->selectionMutex);
             attempt->ackDecisionComplete=true;
             if(!selected.empty())attempt->selected=selected.front().providerName;}
            Json record{{"event","ack_selection"},{"sequence",attempt->task->sequence},
              {"attempt",attempt->index},{"candidates",observed},
              {"selected",selected.empty()?"":selected.front().providerName.toUri()},
              {"mono_ns",selectionNow}};
            if (closeOnBest) {
              record.update(Json{{"coverage_calls",coverageObservation->calls},
                                 {"coverage_closed",coverageObservation->closed}});
            }
            if (excludeDeclined) {
              Json excludedNames = Json::array();
              for (const auto& name : attempt->excluded) excludedNames.push_back(name.toUri());
              record.update(Json{{"filter_resources",filterResources},{"exclude_declined",true},
                {"excluded",excludedNames},{"candidate_count",observed.size()},
                {"resource_eligible",resourceEligible},{"excluded_count",excluded},
                {"remaining",remaining}});
            }
            records.write(record);
            return selected;
          };
          id = user.RequestService(providers, service, request, effectiveAckMs, std::move(select),
                                   std::move(coverage), std::max<int>(1, (task->deadline-now)/1000000),
                                   timeout, response, nsf::tlv::FirstResponding);
        }
        else id=user.RequestServiceTargeted(attempt->target,service,request,budget,timeout,response);
        attempt->requestId=id;
        Json submitted{{"event","attempt_submitted"},{"sequence",task->sequence},
          {"attempt",attempt->index},{"request_id",id.toUri()},
          {"target",attempt->target.toUri()},{"begin_ns",now},
          {"deadline_ns",attempt->deadline}};
        if (studyAckMs) submitted["effective_ack_ms"] = effectiveAckMs;
        records.write(submitted);
        if(!attempt->target.empty()) {
          Json observations = Json::array();
          for (const auto& entry : visible) observations.push_back(snapshotJson(entry.second));
          records.write({{"event","advertisement_selection"},
            {"sequence",task->sequence},{"attempt",attempt->index},
            {"snapshot",snapshotJson(visible.at(attempt->target))},{"candidates",observations},
            {"mono_ns",nowNs()}});
        }
        if(id.empty())settle(attempt,nullptr);
      }catch(const std::exception& e) {
        records.write({{"event","submit_exception"},{"error",e.what()},{"mono_ns",nowNs()}});settle(attempt,nullptr);
      }
    };
    next=[&] {
      while (arrivalIndex < taskPlan.size()
             && t0 + taskPlan[arrivalIndex].arrivalMs * 1000000 <= nowNs()) {
        const auto& planned = taskPlan[arrivalIndex++];
        auto task = std::make_shared<Task>();
        task->sequence = ++sequence;
        task->description = planned.description;
        task->begin = t0 + planned.arrivalMs * 1000000;
        task->deadline = task->begin + 2000000000ULL;
        task->command = taskInput(task->description);
        const auto dispatchNow = nowNs();
        records.write({{"event","arrival"},{"sequence",task->sequence},
          {"task",taskJson(task->description)},{"planned_ns",task->begin},{"dispatch_ns",dispatchNow}});
        if (activeTask && !activeTask->terminal && dispatchNow >= activeTask->deadline) {
          const auto expired = activeTask;
          finish(expired,"timeout");
        }
        if (dispatchNow >= task->deadline) {
          finish(task,"timeout");
        }
        else if (activeTask && !activeTask->terminal) {
          finish(task,"rejected");
        }
        else {
          activeTask = task;
          const auto waitMs = (task->deadline - dispatchNow + 999999) / 1000000;
          const std::weak_ptr<Task> weakTask = task;
          task->timer = scheduler.schedule(ndn::time::milliseconds(waitMs),[&,weakTask] {
            if (const auto task = weakTask.lock()) finish(task,"timeout");
          });
          submit(task);
        }
      }
      if(arrivalIndex == taskPlan.size() && nowNs()>=t1) {
        if(!draining) {
          draining=true;records.write({{"event","cohort_closed"},{"t0_ns",t0},{"t1_ns",t1},
            {"tasks",sequence},{"terminals",terminals},{"invalid",invalid},{"mono_ns",nowNs()}});
          const auto drainEnd = t1 + 3000000000ULL;
          const auto drainNow = nowNs();
          const auto drainMs = drainEnd > drainNow ? (drainEnd - drainNow + 999999) / 1000000 : 0;
          drainTimer = scheduler.schedule(ndn::time::milliseconds(drainMs),[&]{shutdownFace(face);});
        }return;
      }
      const auto due = arrivalIndex < taskPlan.size()
        ? t0 + taskPlan[arrivalIndex].arrivalMs * 1000000 : t1;
      const auto afterDispatch = nowNs();
      const auto waitMs = due > afterDispatch ? (due - afterDispatch + 999999) / 1000000 : 0;
      arrivalTimer = scheduler.schedule(ndn::time::milliseconds(waitMs),[&]{next();});
    };
    const auto readyStart=Clock::now();int warmed=0;bool warming=false;
    std::function<void()> check;
    check=[&] {
      if(!warmReady && Clock::now()-readyStart>std::chrono::seconds(45)) {
        records.write({{"event","warmup_readiness_timeout"}});shutdownFace(face);return;
      }
      if(!user.isRequestBootstrapReady(service,providers)) {
        if(Clock::now()-readyStart>std::chrono::seconds(45)) {shutdownFace(face);return;}
      }else if(warmed<2 && !warming) {
        warming=true;nsf::RequestMessage request;
        const TaskDescription warmTask{static_cast<uint64_t>(warmed + 1), false, true};
        const auto warmInput = taskInput(warmTask);
        ndn::Buffer payload(reinterpret_cast<const uint8_t*>(warmInput.data()), warmInput.size());
        request.setPayload(payload,payload.size());
        const auto descriptor = taskJson(warmTask).dump();
        request.setDiscoveryPayload(ndn::Buffer(
          reinterpret_cast<const uint8_t*>(descriptor.data()), descriptor.size()));
        const auto target=providers.at(warmed);
        const auto warmId=user.RequestServiceTargeted(target,service,request,3000,
          [&](const ndn::Name&){boost::asio::post(face.getIoContext(),[&]{++invalid;shutdownFace(face);});},
          [&,target,warmInput](const nsf::ResponseMessage& response) {
            boost::asio::post(face.getIoContext(),[&,target,response,warmInput] {
              if(!response.getStatus() || response.getProviderIdentity()!=target.toUri()
                 || stringPayload(response.getPayload())!=warmInput){++invalid;shutdownFace(face);return;}
              records.write({{"event", "warmup_response"}, {"provider", target.toUri()},
                             {"mono_ns", nowNs()}, {"response_binding", responseBinding(response)}});
              ++warmed;warming=false;
            });
          });
        if(warmId.empty()) {
          records.write({{"event","warmup_submit_rejected"},{"provider",target.toUri()}});
          ++invalid;shutdownFace(face);return;
        }
      }else if(warmed==2) {
        if(!warmReady){warmReady=true;std::cout<<"SPEC204_USER_WARM_READY"<<std::endl;}
        // Register only after the directed warm-up and before the first next().
        if (studyAckMs && !lifecycleRegistered) {
          user.setRequestLifecycleCallback(recordLifecycle);
          lifecycleRegistered = true;
        }
        const auto origin=readOrigin(originPath);
        if(origin && nowNs()>=origin) {
          started=true;t0=origin;t1=t0+uint64_t(windowMs)*1000000;
          Json window{{"event","window"},{"t0_ns",t0},{"t1_ns",t1},{"mode",mode},
                      {"period_ms",periodMs}};
          if(equalAttempts)window["max_attempts"]=maxAttempts;
          records.write(window);next();return;
        }
      }
      scheduler.schedule(ndn::time::milliseconds(20),check);
    };
    scheduler.schedule(ndn::time::milliseconds(20),check);
    boost::asio::signal_set signals(face.getIoContext(),SIGINT,SIGTERM);
    signals.async_wait([&](const auto&,int){shutdownFace(face);});face.processEvents();
    arrivalTimer.cancel();
    drainTimer.cancel();
    if (activeTask) {
      activeTask->timer.cancel();
      activeTask->reserveTimer.cancel();
      activeTask->refreshOwner.reset();
      activeTask->terminal = true;
    }
  }
  bool lifecycleFailed = false;
  if (studyAckMs) {
    // Workers have joined; emit the bounded observations before shutdown.
    std::lock_guard<std::mutex> lock(lifecycleMutex);
    for (const auto& row : lifecycleRows) records.write(row);
    if (lifecycleOverflow || !lifecycleRegistered) {
      lifecycleFailed = true;
      records.write({{"event","ack_lifecycle_overflow"},{"count",lifecycleOverflow},
                     {"registered",lifecycleRegistered},{"mono_ns",nowNs()}});
    }
  }
  discovery.reset();records.write({{"event","shutdown"},{"started",started},{"tasks",sequence},
    {"planned_tasks",taskPlan.size()},{"terminals",terminals},{"invalid",invalid}});
  return started && draining && sequence==taskPlan.size() && sequence==terminals
    && !invalid && !lifecycleFailed?0:2;
}catch(const std::exception& e){std::cerr<<"SPEC204_USER_ERROR "<<e.what()<<std::endl;return 2;}
