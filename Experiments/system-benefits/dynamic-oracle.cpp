#include "dynamic-common.hpp"
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <openssl/sha.h>
#include <ndn-service-framework/utils.hpp>
#include <set>

namespace {
using namespace dynamic204;

void
check(bool condition, const std::string& reason)
{
  if (!condition) throw std::runtime_error(reason);
}

std::vector<Json>
readRecords(const std::filesystem::path& path)
{
  check(std::filesystem::file_size(path) <= 16 * 1024 * 1024,"record file too large");
  std::ifstream input(path);
  check(static_cast<bool>(input),"missing record file");
  std::vector<Json> rows;
  std::string line;
  while (std::getline(input,line)) {
    check(line.size() <= 16384 && rows.size() < 100000,"record bounds");
    rows.push_back(Json::parse(line));
  }
  check(input.eof(),"record read failure");
  return rows;
}

uint64_t
bindingNumber(const Json& row, const char* field)
{
  const auto value = row.at("response_binding").at(field).get<std::string>();
  check(!value.empty() && value.find_first_not_of("0123456789") == std::string::npos,
        "invalid response binding number");
  size_t consumed = 0;
  const auto result = std::stoull(value, &consumed);
  check(consumed == value.size() && result != 0, "empty response binding identity");
  return result;
}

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

void
checkRecoveryRecords(const Json& manifest, const Json& run,
                     const std::vector<PlannedTask>& tasks,
                     const std::vector<Json>& users, const std::vector<Json>& providers)
{
  const auto condition = manifest.at("recovery_condition").get<std::string>();
  check(condition == "prepared" || condition == "reregister", "invalid recovery condition");
  const auto origin = unsignedField(run, "origin_ns");
  const auto& anchor = manifest.at("clock_anchor");
  const auto anchorMono = unsignedField(anchor, "mono_ns");
  check(origin >= anchorMono, "recovery clock origin");
  std::map<std::string, Json> warm, preparation, warmExecutions;
  for (const auto& row : users) {
    if (row.at("event") == "warmup_response")
      check(warm.emplace(row.at("provider").get<std::string>(), row).second,
            "duplicate warmup response");
  }
  for (const auto& row : providers) {
    if (row.at("event") == "recovery_prepared")
      check(preparation.emplace(row.at("provider").get<std::string>(), row).second,
            "duplicate recovery preparation");
    if (row.at("event") == "execution"
        && decodeTaskInput(row.at("command").get<std::string>()).warmup)
      check(warmExecutions.emplace(row.at("provider").get<std::string>(), row).second,
            "duplicate recovery warmup execution");
  }
  check(warm.size() == 2 && preparation.size() == 2 && warmExecutions.size() == 2,
        "missing recovery prerequisites");
  for (const auto& name : {"/example/hello/provider/A", "/example/hello/provider/B"}) {
    const auto& response = warm.at(name);
    const auto& prepared = preparation.at(name);
    const auto before = unsignedField(prepared, "before_generation");
    const auto after = unsignedField(prepared, "after_generation");
    check(prepared.at("condition") == condition && before > 0
          && (condition == "prepared" ? after == before : after > before),
          "recovery generation transition");
    const auto schema = manifest.value("schema",std::string{});
    if (schema == "ndnsf-feedback-ablation-v2"
        || schema == "ndnsf-feedback-window-v1") {
      const auto mode = unsignedField(warmExecutions.at(name),"request_mode");
      check(mode == nsf::tlv::TargetedRequest || mode == nsf::tlv::TargetedBootstrapRequest,
            "feedback-v2 targeted warmup mode");
      check(unsignedField(response.at("response_binding"),"targeted.batchCount") > 0,
            "feedback-v2 warmup batch");
    }
    check(unsignedField(warmExecutions.at(name), "registration_generation") == before
          && bindingNumber(response, "targeted.registrationGeneration") == before,
          "warmup registration mismatch");
    check(unsignedField(warmExecutions.at(name), "end_ns") <= unsignedField(response, "mono_ns")
          && unsignedField(response, "mono_ns") < unsignedField(prepared, "mono_ns")
          && unsignedField(prepared, "mono_ns") < origin, "recovery preparation order");
    const bool isB = std::string(name).back() == 'B';
    const bool crossing = schema == "ndnsf-feedback-window-v1"
                          && manifest.at("availability_trace").at("profile") == "window-crossing";
    const auto first = std::find_if(tasks.begin(), tasks.end(), [&](const PlannedTask& task) {
      if (crossing) {
        // A compute-only plan alternates sole eligibility after the common first task.
        const auto seed = unsignedField(manifest, "seed");
        const bool bFirst = seed != 30399 && seed % 2 == 1;
        return task.description.id == (bFirst == isB ? 2U : 3U);
      }
      return task.description.memory == isB;
    });
    check(first != tasks.end() || unsignedField(manifest, "window_ms") == 3000,
          "missing recovery-sensitive planned visit");
    if (first != tasks.end()) {
      const auto firstWallMs = (unsignedField(anchor, "wall_ns") + origin - anchorMono) / 1000000
        + first->arrivalMs;
      check(bindingNumber(response, "targeted.expiresAtMs") > firstWallMs + 1000,
            "warmup material expires before planned recovery visit");
    }
    const auto boot = response.at("response_binding").at("targeted.providerBootEpoch").get<std::string>();
    check(boot == prepared.at("boot_epoch") &&
          boot == std::to_string(bindingNumber(response, "targeted.providerBootEpoch")),
          "warmup boot identity mismatch");
    for (const auto& row : providers) {
      if (row.at("event") != "execution" || row.at("provider") != name) continue;
      if (decodeTaskInput(row.at("command").get<std::string>()).warmup) continue;
      check(unsignedField(row, "registration_generation") == after,
            "execution used wrong recovery generation");
      const auto mode = unsignedField(row, "request_mode");
      const bool normalArm = run.at("arm") == "SOLICIT" || run.at("arm") == "FEEDBACK"
        || run.at("arm") == "ACK_ALL" || run.at("arm") == "ACK_ALL_USER_FILTER";
      check(normalArm ? mode == nsf::tlv::NormalRequest
            : mode == nsf::tlv::TargetedRequest || mode == nsf::tlv::TargetedBootstrapRequest,
            "invalid actual request mode");
    }
    for (const auto& row : users) {
      if (row.at("event") != "attempt_response" || row.at("provider") != name
          || row.at("status") != true) continue;
      const auto execution = std::find_if(providers.begin(), providers.end(), [&](const Json& entry) {
        return entry.at("event") == "execution" && entry.at("provider") == name
          && entry.at("request_id") == row.at("request_id");
      });
      check(execution != providers.end(), "response lacks bound recovery execution");
      const auto& binding = row.at("response_binding");
      if (unsignedField(*execution, "request_mode") == nsf::tlv::NormalRequest
          && binding.at("targeted.registrationGeneration").is_null()
          && binding.at("targeted.providerBootEpoch").is_null()
          && binding.at("targeted.expiresAtMs").is_null()) continue;
      check(bindingNumber(row, "targeted.registrationGeneration") == after
            && row.at("response_binding").at("targeted.providerBootEpoch") == boot,
            "response recovery identity mismatch");
    }
  }
}

using TaskKey = std::pair<uint64_t,uint64_t>;

struct FeedbackV2View
{
  const Json& manifest;
  const Json& run;
  const std::vector<PlannedTask>& tasks;
  const std::map<uint64_t,Json>& terminals;
  const std::map<TaskKey,Json>& attempts;
  const std::map<TaskKey,Json>& selections;
  const std::map<TaskKey,Json>& settlements;
  const std::map<std::string,std::vector<Json>>& executions;
  const std::map<std::string,TaskKey>& requestKeys;
  const std::vector<Json>& responses;
  const std::vector<Json>& acknowledgments;
  const std::vector<Json>& users;
  uint64_t origin;
  std::function<int(const TaskDescription&,const std::string&,const Json&,uint64_t)> score;
};

// Independent replay of the v2 three-arm policy: it never calls the User
// selector, and it derives every exclusion from a validated prior settlement.
Json
checkFeedbackV2(const FeedbackV2View& view)
{
  const auto schema = view.manifest.value("schema", std::string{});
  const bool windowStudy = schema == "ndnsf-feedback-window-v1";
  check(schema == "ndnsf-feedback-ablation-v2" || windowStudy,
        "feedback-v2 schema");
  const auto retryPolicy = view.manifest.value("retry_policy", std::string{});
  const bool reserveLastRetry = retryPolicy == "reserve-last-empty-v1";
  check(retryPolicy == "exclude-confirmed-decline-v1"
        || (windowStudy && reserveLastRetry),
        "feedback-v2 retry policy");
  const auto arm = view.run.at("arm").get<std::string>();
  check(arm == "FEEDBACK" || arm == "ACK_ALL_USER_FILTER"
        || (!windowStudy && arm == "ACK_ALL"),
        "feedback-v2 arm identity");
  const bool ackAll = arm != "FEEDBACK";
  const bool filterResources = windowStudy || arm != "ACK_ALL";
  uint64_t windowAckMs = 250;
  bool crossing = false;
  bool closeOnBest = false;
  size_t earlyCoverageClosures = 0;
  if (windowStudy) {
    // The per-run cell is authoritative; there is no manifest-wide window.
    check(!view.manifest.contains("ack_ms"), "feedback-window manifest ack_ms");
    check(view.run.contains("cell") && view.run.at("cell").is_string(),
          "feedback-window cell");
    const auto cell = view.run.at("cell").get<std::string>();
    closeOnBest = cell == "F250best";
    check(closeOnBest || cell == "F250" || cell == "U250" || cell == "F175" || cell == "U175",
          "feedback-window cell");
    windowAckMs = cell.compare(1,3,"250") == 0 ? 250 : 175;
    check(arm == (cell[0] == 'F' ? "FEEDBACK" : "ACK_ALL_USER_FILTER"),
          "feedback-window cell arm");
    check(view.run.contains("ack_ms") && view.run.at("ack_ms").is_number_unsigned()
          && view.run.at("ack_ms").get<uint64_t>() == windowAckMs,
          "feedback-window cell window");
    const auto& reference = view.manifest.at("availability_trace");
    crossing = reference.at("profile") == "window-crossing";
    check(!closeOnBest || (crossing && !reserveLastRetry), "best closure profile");
    check(reference.at("profile") == "window-paired"
          || reference.at("profile") == "fast"
          || crossing
          || reference.at("profile") == "shortage",
          "feedback-window availability profile");
  }
  check(view.manifest.contains("post_selection_wait")
        && view.manifest.at("post_selection_wait") == true,
        "feedback-v2 post-selection wait");
  check(view.run.contains("ack_all") && view.run.at("ack_all").is_boolean()
        && view.run.at("ack_all").get<bool>() == ackAll
        && view.run.contains("filter_resources")
        && view.run.at("filter_resources").is_boolean()
        && view.run.at("filter_resources").get<bool>() == filterResources
        && view.run.contains("exclude_declined")
        && view.run.at("exclude_declined") == true,
        "feedback-v2 arm configuration");
  check(!reserveLastRetry
        || (view.run.at("filter_resources") == true
            && view.run.at("exclude_declined") == true),
        "reserve-last-empty retry policy flags");

  std::vector<Json> strategies;
  for (const auto& row : view.users)
    if (row.at("event") == "strategy") strategies.push_back(row);
  check(strategies.size() == 1, "feedback-v2 startup strategy record");
  const auto& strategy = strategies.front();
  check(strategy.contains("close_on_best") ? strategy.at("close_on_best") == closeOnBest
                                           : !closeOnBest, "best closure strategy");
  check(strategy.at("mode") == "SOLICIT" && strategy.at("participation_study") == true
        && strategy.at("filter_resources") == filterResources
        && strategy.at("exclude_declined") == true
        && strategy.at("attempt_ms") == 600
        && strategy.at("ack_ms") == (windowStudy ? windowAckMs : 250)
        && strategy.at("max_attempts") == 3 && unsignedField(strategy,"mono_ns") < view.origin
        && strategy.at("retry_policy") == retryPolicy,
        "feedback-v2 startup strategy");

  std::map<std::string,std::vector<const Json*>> lifecycles;
  size_t lifecycleRows = 0;
  bool shutdownSeen = false;
  for (const auto& row : view.users) {
    if (row.at("event") == "shutdown") shutdownSeen = true;
    check(row.at("event") != "ack_lifecycle_overflow",
          "feedback-window lifecycle overflow");
    if (row.at("event") != "ack_lifecycle") continue;
    check(windowStudy, "unexpected lifecycle record");
    check(!shutdownSeen, "feedback-window lifecycle after shutdown");
    ++lifecycleRows;
    check(row.contains("state") && row.at("state").is_string()
          && row.contains("request_id") && row.at("request_id").is_string(),
          "feedback-window lifecycle shape");
    unsignedField(row,"mono_ns");
    lifecycles[row.at("request_id").get<std::string>()].push_back(&row);
  }
  check(lifecycleRows <= 117, "feedback-window lifecycle bound");
  for (const auto& entry : lifecycles)
    check(view.requestKeys.count(entry.first), "feedback-window lifecycle request identity");

  check(!view.acknowledgments.empty(), "feedback-v2 missing Provider decisions");
  std::set<std::string> decided;
  for (const auto& ack : view.acknowledgments) {
    check(ack.at("ack_all") == ackAll, "feedback-v2 Provider ack_all mismatch");
    check(ack.at("decision_status").is_boolean(), "feedback-v2 Provider decision status");
    check(ack.at("invocation_v3") == true, "feedback-v2 ack_handler invocation view");
    const auto& state = ack.at("state");
    check(state.contains("task") && state.contains("available")
          && state.contains("compute_units") && state.contains("memory_units"),
          "feedback-v2 Provider decision state");
    const auto task = decodeTask(state.at("task").dump());
    const auto observed = unsignedField(state,"observed_ns");
    check(observed == unsignedField(ack,"mono_ns"), "feedback-v2 Provider clock");
    if (crossing && ack.at("provider") == "/example/hello/provider/B") {
      const auto seed = unsignedField(view.manifest, "seed");
      const auto rotation = seed == 30399 ? 0 : seed - 30400;
      constexpr uint64_t delays[] = {0, 0, 165, 165, 230, 230};
      const auto delay = task.warmup || task.id == 1 ? 0 : delays[(rotation + task.id - 2) % 6];
      const auto ready = unsignedField(ack, "ready_ns");
      check(unsignedField(ack, "delay_ms") == delay && ready >= observed
            && ready - observed >= delay * 1000000, "crossing ACK preparation time");
    }
    else {
      check(!ack.contains("delay_ms") && !ack.contains("ready_ns"),
            "unexpected ACK preparation delay");
    }
    if (task.warmup) {
      check(observed < view.origin, "feedback-v2 warmup decision time");
    }
    else {
      check(task.id <= view.tasks.size()
            && taskJson(view.tasks.at(task.id - 1).description) == state.at("task")
            && observed >= view.origin + view.tasks.at(task.id - 1).arrivalMs * 1000000,
            "feedback-v2 Provider task");
    }
    const int score = view.score(task,ack.at("provider").get<std::string>(),state,
                                 unsignedField(state,"observed_ns"));
    check(ack.at("decision_status") == (ackAll || score > 0),
          "feedback-v2 Provider decision contradicts resources");
    decided.insert(ack.at("provider").get<std::string>());
  }
  check(decided.count("/example/hello/provider/A")
        && decided.count("/example/hello/provider/B"),
        "feedback-v2 Provider decision coverage");
  for (const auto& entry : view.executions) {
    for (const auto& execution : entry.second)
      check(execution.value("invocation_v3",false), "feedback-v2 execution invocation view");
  }

  std::map<TaskKey,const Json*> responses;
  for (const auto& response : view.responses) {
    const TaskKey key{unsignedField(response,"sequence"),unsignedField(response,"attempt")};
    check(responses.emplace(key,&response).second, "feedback-v2 duplicate response");
    const auto id = unsignedField(response,"sequence");
    check(id > 0 && id <= view.tasks.size(), "feedback-v2 response task");
    check(response.contains("data_name") && response.at("data_name").is_string()
          && response.contains("wire_digest") && response.at("wire_digest").is_string()
          && response.contains("echo_sha256") && response.at("echo_sha256").is_string(),
          "feedback-v2 response binding fields");
    if (response.at("status") == true || response.at("error") == "task ineligible at admission") {
      check(response.at("echo_verified") == true && response.at("echo_sha256")
            == sha256Hex(taskInput(view.tasks.at(id - 1).description)),
            "feedback-v2 response echo digest");
      const ndn::Name data(response.at("data_name").get<std::string>());
      check(view.selections.count(key), "feedback-v2 response without selection");
      const auto selected = view.selections.at(key).at("selected").get<std::string>();
      check(!selected.empty() && response.at("provider") == selected
            && response.at("identity_verified") == true, "feedback-v2 response identity");
      const auto logical = nsf::makeResponseNameV2(ndn::Name(selected),
        ndn::Name("/example/hello/user"), ndn::Name("/HELLO"),
        ndn::Name(view.attempts.at(key).at("request_id").get<std::string>()));
      check(data == logical || (logical.isPrefixOf(data) && data.size() == logical.size() + 2
            && data[-2].isVersion() && data[-1].isSegment()),
            "feedback-v2 response data/wire binding");
      const auto digest = response.at("wire_digest").get<std::string>();
      check(digest.size() == 71 && digest.compare(0,7,"sha256:") == 0
            && digest.find_first_not_of("0123456789abcdef",7) == std::string::npos,
            "feedback-v2 response wire digest");
    }
  }
  for (const auto& entry : view.settlements)
    check(view.attempts.count(entry.first), "feedback-v2 unbound settlement");
  std::set<const Json*> matched;
  size_t confirmedDeclines = 0, emptySettlements = 0, successSettlements = 0;
  size_t uncertainSettlements = 0, expiredSettlements = 0;
  size_t ineligibleCandidates = 0, filteredCandidates = 0, excludedCandidates = 0;
  Json taskResults = Json::array(), retryEdges = Json::array();
  for (const auto& planned : view.tasks) {
    const auto id = planned.description.id;
    const auto arrival = view.origin + planned.arrivalMs * 1000000;
    const auto deadline = arrival + 2000000000ULL;
    const auto& terminal = view.terminals.at(id);
    std::set<std::string> declined;
    size_t attemptCount = 0;
    for (const auto& entry : view.attempts)
      if (entry.first.first == id) ++attemptCount;
    if (attemptCount == 0) {
      check(terminal.at("terminal") == "timeout" || terminal.at("terminal") == "rejected",
            "feedback-v2 task without submission");
      taskResults.push_back({{"sequence",id},{"attempts",0},{"declined",0},{"empty",0},
        {"eligible_executions",0},{"late_executions",0},
        {"success",false},{"terminal",terminal.at("terminal")},
        {"terminal_ns",unsignedField(terminal,"terminal_ns")},
        {"declined_providers",Json::array()}});
      continue;
    }
    size_t emptyCount = 0, declinedCount = 0;
    for (uint64_t number = 1; number <= attemptCount; ++number) {
      const TaskKey key{id,number};
      check(view.attempts.count(key), "feedback-v2 missing attempt");
      const auto& attempt = view.attempts.at(key);
      const auto begin = unsignedField(attempt,"begin_ns");
      const auto request = attempt.at("request_id").get<std::string>();
      const auto terminalNs = unsignedField(terminal,"terminal_ns");
      check(request != "/" && !request.empty(), "feedback-v2 attempt request identity");
      check(unsignedField(attempt,"deadline_ns") == std::min<uint64_t>(deadline,begin+600000000),
            "feedback-v2 attempt deadline");
      uint64_t plannedAckNs = 0;
      uint64_t publishNs = 0;
      bool published = false;
      if (windowStudy) {
        check(attempt.contains("effective_ack_ms")
              && attempt.at("effective_ack_ms").is_number_unsigned(),
              "feedback-window effective ACK");
        const auto localDeadline = std::min<uint64_t>(deadline,begin+600000000);
        const int budget = localDeadline > begin
          ? static_cast<int>((localDeadline-begin)/1000000) : 0;
        const int plannedAck = std::min<int>(id == 1 ? 250
          : static_cast<int>(windowAckMs),std::max(1,budget));
        check(attempt.at("effective_ack_ms") == plannedAck,
              "feedback-window effective ACK");
        plannedAckNs = static_cast<uint64_t>(plannedAck) * 1000000ULL;
        const bool hasSelection = view.selections.count(key) != 0;
        const uint64_t decision = hasSelection
          ? unsignedField(view.selections.at(key),"mono_ns") : deadline;
        const auto found = lifecycles.find(request);
        size_t publishes = 0, matched = 0;
        uint64_t earliestMatch = 0;
        if (found != lifecycles.end()) {
          for (const Json* row : found->second) {
            const auto state = row->at("state").get<std::string>();
            const auto observed = unsignedField(*row,"mono_ns");
            check(observed >= begin && observed <= decision,
                  "feedback-window lifecycle timing");
            if (state == "REQUEST_PUBLISHED") {
              check(++publishes == 1, "feedback-window duplicate publish");
              publishNs = observed;
              published = true;
            }
            else if (state == "ACK_MATCHED") {
              if (matched == 0 || observed < earliestMatch) earliestMatch = observed;
              ++matched;
            }
            else throw std::runtime_error("feedback-window lifecycle state");
          }
        }
        check((!hasSelection && !matched) || publishes == 1, "feedback-window lifecycle publish");
        check(!publishes || !matched || publishNs <= earliestMatch,
              "feedback-window lifecycle order");
        check(hasSelection ? matched == view.selections.at(key).at("candidates").size()
                           : matched <= 2,
              "feedback-window lifecycle match count");
      }
      const bool timeout = number == attemptCount && terminal.at("terminal") == "timeout"
                           && terminalNs >= deadline;
      if (!view.selections.count(key)) {
        check(timeout && !responses.count(key) && !view.executions.count(request),
              "feedback-v2 missing selection");
        if (view.settlements.count(key)) {
          const auto& expiry = view.settlements.at(key);
          check(expiry.at("request_id") == request && expiry.at("reason") == "expired"
                && unsignedField(expiry,"settled_ns") >= deadline,
                "feedback-v2 unresolved selection retried");
          ++expiredSettlements;
        }
        continue;
      }
      const auto& selection = view.selections.at(key);
      const auto decision = unsignedField(selection,"mono_ns");
      check(selection.at("event") == "ack_selection", "feedback-v2 selection mechanism");
      check(selection.at("filter_resources") == filterResources
            && selection.at("exclude_declined") == true,
            "feedback-v2 selection policy record");
      const bool harmlessLate = windowStudy && timeout && !view.executions.count(request)
                                && !responses.count(key);
      check(decision >= begin && (decision < deadline || harmlessLate),
            "feedback-v2 selection time");
      std::set<std::string> snapshot;
      check(selection.contains("excluded") && selection.at("excluded").is_array(),
            "feedback-v2 excluded snapshot");
      for (const auto& excluded : selection.at("excluded")) {
        check(excluded.is_string(), "feedback-v2 excluded snapshot");
        check(snapshot.insert(excluded.get<std::string>()).second,
              "feedback-v2 duplicate excluded snapshot");
      }
      check(snapshot == declined, "feedback-v2 excluded snapshot");

      std::map<std::string,int> scores;
      std::set<std::string> advertised;
      std::string chosen;
      size_t eligible = 0, excludedCount = 0, remaining = 0;
      for (const auto& candidate : selection.at("candidates")) {
        const auto name = candidate.at("provider").get<std::string>();
        check(advertised.insert(name).second, "feedback-v2 duplicate candidate");
        check(candidate.at("request_id") == request, "feedback-v2 ACK request binding");
        check(candidate.at("service") == "/HELLO", "feedback-v2 ACK service binding");
        check(candidate.at("authenticated") == true && candidate.at("signer") == name,
              "feedback-v2 candidate trust");
        const auto state = Json::parse(candidate.at("message").get<std::string>());
        const auto observed = unsignedField(state,"observed_ns");
        check(begin <= observed && observed <= decision, "feedback-v2 candidate time");
        check(candidate.at("status") == true, "feedback-v2 ACK without positive status");
        check(state.at("task") == taskJson(planned.description),
              "feedback-v2 candidate task");
        const int score = view.score(planned.description,name,state,observed);
        if (!ackAll) check(score > 0, "feedback-v2 FEEDBACK admitted ineligible ACK");
        const Json* match = nullptr;
        for (const auto& ack : view.acknowledgments) {
          if (ack.at("provider") != name || ack.at("state") != state
              || ack.at("decision_status") != true) continue;
          check(!match, "feedback-v2 ambiguous Provider decision");
          match = &ack;
        }
        check(match && matched.insert(match).second, "feedback-v2 unbound Provider decision");
        if (score > 0) ++eligible;
        scores[name] = score;
        const bool valid = decision - observed < TTL_NS;
        if (score <= 0) ++ineligibleCandidates;
        if (valid && filterResources && candidate.at("status") == true && score <= 0)
          ++filteredCandidates;
        if (declined.count(name)) ++excludedCount;
        else if (valid && (!filterResources || score > 0)) {
          ++remaining;
          if (chosen.empty() || name < chosen) chosen = name;
        }
      }
      excludedCandidates += excludedCount;
      check(selection.at("candidate_count") == advertised.size()
            && selection.at("resource_eligible") == eligible
            && selection.at("excluded_count") == excludedCount
            && selection.at("remaining") == remaining, "feedback-v2 candidate counts");
      if (closeOnBest) {
        check(selection.contains("coverage_calls")
              && selection.at("coverage_calls").is_number_unsigned()
              && selection.contains("coverage_closed")
              && selection.at("coverage_closed").is_boolean(),
              "best closure observation");
        const auto coverageCalls = selection.at("coverage_calls").get<uint64_t>();
        check(advertised.empty() || unsignedField(selection, "sequence") == 1 ||
              coverageCalls > 0,
              "best closure hook missing for received offers");
        if (selection.at("coverage_closed").get<bool>()) {
          // The ACK window starts at publication, not at submission.  A hook
          // may only claim an early closure if the decision really preceded
          // that window; otherwise the flag hides a full wait and the
          // mechanism comparison would silently pass.
          const uint64_t windowStart = published ? publishNs : begin;
          check(decision < windowStart
                  + static_cast<uint64_t>(windowAckMs) * 1000000ULL,
                "best closure did not shorten collection");
          ++earlyCoverageClosures;
        }
      }
      const auto actual = selection.at("selected").get<std::string>();
      check(actual.empty() || advertised.count(actual),
            "feedback-v2 selected unknown candidate");
      if (filterResources && !actual.empty() && scores.at(actual) <= 0)
        throw std::runtime_error(arm == "FEEDBACK"
          ? "feedback-v2 FEEDBACK admitted ineligible ACK"
          : "feedback-v2 ACK_ALL_USER_FILTER admitted ineligible ACK");
      check(chosen == actual, "feedback-v2 selection differs from arm policy");

      if (view.executions.count(request))
        for (const auto& execution : view.executions.at(request))
          check(execution.at("provider") == actual, "wrong Provider executed");
      const auto found = responses.find(key);
      const Json* response = found == responses.end() ? nullptr : found->second;
      if (actual.empty() && response)
        throw std::runtime_error("feedback-v2 empty settlement with response");
      if (!view.settlements.count(key)) {
        check(timeout && !response, "feedback-v2 missing settlement");
        continue;
      }
      const auto& settlement = view.settlements.at(key);
      const auto settled = unsignedField(settlement,"settled_ns");
      const auto observed = response ? unsignedField(*response,"mono_ns") : 0;
      const bool late = response && observed >= deadline;
      check(!response || (decision <= observed && response->at("late") == late
            && (late || observed <= settled)), "feedback-v2 response timing");
      std::string expected;
      if (settled >= deadline) expected = "expired";
      else if (!response && actual.empty()) expected = "empty";
      else if (response && !late && response->at("status") == true) expected = "success";
      else if (response && !late && response->at("error") == "task ineligible at admission")
        expected = "declined";
      else {
        check(response && !late, "feedback-v2 early unresolved settlement");
        expected = "uncertain";
      }
      check(settlement.at("reason") == expected, "feedback-v2 settlement reason");
      check(settlement.at("request_id") == request,
            "feedback-v2 settlement request binding");
      check(settled >= decision, "feedback-v2 settlement precedes selection");
      check(expected == "expired" ? timeout : settled <= terminalNs,
            "feedback-v2 settlement deadline");
      if (expected == "declined") {
        const auto evidence = view.executions.find(request);
        check(evidence != view.executions.end(),
              "feedback-v2 decline without execution evidence");
        const Json* rejection = nullptr;
        size_t effects = 0;
        for (const auto& execution : evidence->second) {
          if (execution.at("provider") != actual) continue;
          if (execution.at("eligible") == true) { ++effects; continue; }
          check(execution.at("payload_valid") == true,
                "feedback-v2 decline without execution evidence");
          check(rejection == nullptr, "feedback-v2 duplicate decline execution");
          rejection = &execution;
        }
        check(rejection != nullptr && effects == 0,
              "feedback-v2 decline without execution evidence");
        const auto executionBegin = unsignedField(*rejection,"begin_ns");
        const auto executionEnd = unsignedField(*rejection,"end_ns");
        check(decision <= executionBegin && executionEnd <= unsignedField(*response,"mono_ns"),
              "feedback-v2 decline execution timing");
        declined.insert(actual);
        ++confirmedDeclines;
        ++declinedCount;
      }
      else if (expected == "empty") {
        check(!response, "feedback-v2 empty settlement with response");
        if (reserveLastRetry && number < attemptCount) {
          // Submission uses a whole-millisecond timer, clipped at the task deadline.
          const auto local = unsignedField(attempt, "deadline_ns");
          check(local >= begin && settled >= begin + (local - begin) / 1000000 * 1000000,
                "feedback-v2 premature empty settlement");
        }
        const auto evidence = view.executions.find(request);
        check(evidence == view.executions.end() || evidence->second.empty(),
              "feedback-v2 empty settlement with execution");
        ++emptySettlements;
        ++emptyCount;
      }
      else if (expected == "success") {
        check(response && response->at("status") == true
              && response->at("identity_verified") == true
              && response->at("echo_verified") == true
              && response->at("late") == false,
              "feedback-v2 success without verified response");
        check(terminal.at("success_provider") == actual
              && terminal.at("success_request_id") == request
              && unsignedField(terminal,"success_response_ns") == observed
              && unsignedField(terminal,"success_attempt") == number
              && (timeout || terminal.at("terminal") == "success"),
              "feedback-v2 success binding");
        const auto evidence = view.executions.find(request);
        check(evidence != view.executions.end(),
              "feedback-v2 success without business execution");
        check(std::any_of(evidence->second.begin(),evidence->second.end(),
          [&](const Json& execution) {
            return execution.at("provider") == actual && execution.at("eligible") == true
              && unsignedField(execution,"end_ns") <= unsignedField(*response,"mono_ns");
          }),"feedback-v2 success response precedes business execution");
        ++successSettlements;
      }
      else if (expected == "uncertain") {
        check(terminal.at("terminal") == "uncertain_execution","feedback-v2 uncertain outcome");
        ++uncertainSettlements;
      }
      else if (expected == "expired") ++expiredSettlements;

      if (number < attemptCount) {
        check(expected == "empty" || expected == "declined",
              "feedback-v2 retry after unsafe settlement");
        const auto next = unsignedField(view.attempts.at({id,number + 1}),"begin_ns");
        check(next >= settled && next < deadline, "feedback-v2 retry timing");
        if (reserveLastRetry && number == 2 && emptyCount == 2) {
          // Independent lower bound: only two consecutive known empty
          // settlements reserve attempt three, and the reservation must leave
          // at least the full ACK window in the remaining hold.
          check(plannedAckNs > 0, "reserve-last-empty retry ACK window");
          const auto remaining = deadline > settled ? deadline - settled : 0;
          if (remaining >= 2 * plannedAckNs) {
            const auto wait = remaining / 2;
            check(next >= settled + wait, "feedback-v2 reserved retry wait");
          }
        }
        retryEdges.push_back({{"sequence",id},{"from_attempt",number},
          {"to_attempt",number + 1},{"reason",expected},{"gap_ns",next - settled}});
      }
      else if (expected == "empty" || expected == "declined") {
        check((number == 3 && terminal.at("terminal") == "attempts_exhausted")
              || (timeout && terminal.at("success_attempt") == 0),
              "feedback-v2 missing permitted retry");
      }
    }
    size_t effects = 0, late = 0;
    for (const auto& entry : view.executions) {
      const auto key = view.requestKeys.find(entry.first);
      if (key == view.requestKeys.end() || key->second.first != id) continue;
      for (const auto& execution : entry.second) {
        if (execution.at("eligible") != true) continue;
        ++effects;
        if (unsignedField(execution,"end_ns") >= deadline) ++late;
      }
    }
    taskResults.push_back({{"sequence",id},{"attempts",attemptCount},
      {"declined",declinedCount},{"empty",emptyCount},
      {"eligible_executions",effects},{"late_executions",late},
      {"client_success",terminal.at("terminal") == "success"},
      {"duplicate_executions",effects > 1 ? effects - 1 : 0},
      {"success",terminal.at("terminal") == "success" && effects == 1 && !late},
      {"terminal",terminal.at("terminal")},
      {"terminal_ns",unsignedField(terminal,"terminal_ns")},
      {"declined_providers",[&] {
        Json names = Json::array();
        for (const auto& name : declined) names.push_back(name);
        return names;
      }()}});
  }
  check(!closeOnBest || earlyCoverageClosures > 0,
        "best closure never triggered");
  return {{"feedback_v2",true},{"arm",arm},{"filter_resources",filterResources},
          {"exclude_declined",true},
          {"retry_policy",retryPolicy},
          {"post_selection_wait",true},
          {"confirmed_declines",confirmedDeclines},
          {"empty_settlements",emptySettlements},
          {"success_settlements",successSettlements},
          {"uncertain_settlements",uncertainSettlements},
          {"expired_settlements",expiredSettlements},
          {"ineligible_candidates",ineligibleCandidates},
          {"filtered_candidates",filteredCandidates},
          {"excluded_candidates",excludedCandidates},
          {"early_coverage_closures",earlyCoverageClosures},
          {"retry_edges",retryEdges},{"task_results",taskResults}};
}

Json
checkRecords(const Json& plan, const Json& manifest, const Json& run,
             const std::vector<Json>& users, const std::vector<Json>& providers,
             const std::vector<Json>& traces = {})
{
  const auto tasks = decodeTaskPlan(plan,unsignedField(manifest,"window_ms"),
                                   unsignedField(manifest,"period_ms"));
  const auto schema = manifest.value("schema", std::string{});
  const bool feedbackWindow = schema == "ndnsf-feedback-window-v1";
  const auto profile = feedbackWindow ? manifest.at("availability_trace").at("profile")
                                     : Json(nullptr);
  const bool crossing = feedbackWindow && profile == "window-crossing";
  const bool shortage = feedbackWindow && (profile == "shortage" || crossing);
  const bool feedbackV2 = schema == "ndnsf-feedback-ablation-v2" || feedbackWindow;
  // The opt-in equal-budget control declares and records its own two-attempt cap.
  const bool equalAttempts = manifest.value("equal_attempts", false);
  const uint64_t attemptLimit = equalAttempts ? 2 : 3;
  const auto declaredAttempts = manifest.contains("max_attempts")
    ? unsignedField(manifest, "max_attempts") : uint64_t{3};
  check(declaredAttempts == attemptLimit,
        "declared attempt limit does not match explicit opt-in");
  if (equalAttempts) {
    check(schema == "ndnsf-spec206-comparison-v1"
          && manifest.at("condition") == "offline"
          && manifest.at("availability_trace").at("profile") == "fast",
          "equal-attempts control schema/condition/profile");
    check(unsignedField(manifest, "window_ms") == 60000
          && unsignedField(manifest, "period_ms") == 4700
          && manifest.at("handler_ms") == 5
          && manifest.at("attempt_ms") == 600
          && manifest.at("baseline_attempt_ms") == 600,
          "equal-attempts control budget");
    check(run.at("arm") == "SOLICIT", "equal-attempts control arm");
  }
  const bool comparison = schema == "ndnsf-spec206-comparison-v1"
    || schema == "ndnsf-spec207-coarse-v1"
    || schema == "ndnsf-feedback-ablation-v1"
    || schema == "ndnsf-feedback-ablation-v2"
    || feedbackWindow;
  const bool participationStudy = schema == "ndnsf-feedback-ablation-v1"
    || schema == "ndnsf-feedback-ablation-v2"
    || feedbackWindow;
  const bool coarse = schema == "ndnsf-spec207-coarse-v1"
    && run.at("arm") == "ADS_COARSE";
  if (schema == "ndnsf-spec207-coarse-v1")
    check(manifest.at("advertisement_ttl_ms") == 120000
          && manifest.at("status_ttl_ms") == 2500,
          "coarse comparison lifetime contract");
  const bool taskBusy = comparison && manifest.at("condition") == "task-busy";
  const bool postSelectionWait = manifest.value("post_selection_wait",false)
    && (run.at("arm") == "SOLICIT" || run.at("arm") == "FEEDBACK"
        || run.at("arm") == "ACK_ALL" || run.at("arm") == "ACK_ALL_USER_FILTER");
  const bool irregular = schema == "ndnsf-dynamic205-e3-v1"
    || (comparison && manifest.at("condition") != "offline");
  if (schema == "ndnsf-dynamic205-e2-v1" || irregular || comparison)
    checkRecoveryRecords(manifest, run, tasks, users, providers);
  if (feedbackV2) {
    check(manifest.at("condition") == "task-busy", "feedback-v2 condition");
    check(manifest.at("recovery_condition") == "prepared",
          "feedback-v2 recovery condition");
  }
  const auto origin = unsignedField(run,"origin_ns");
  check(origin <= std::numeric_limits<uint64_t>::max() - 63000000000ULL,"origin overflow");
  check(manifest.at("dwell_ms") == 0 || manifest.at("dwell_ms") == 500
        || manifest.at("dwell_ms") == 5000,"unsupported availability trace");
  const auto end = origin + unsignedField(manifest,"window_ms") * 1000000;
  const auto dwell = unsignedField(manifest,"dwell_ms") * 1000000;
  const bool forced = manifest.at("force_unavailable").get<bool>();
  const std::vector<std::string> names{"/example/hello/provider/A","/example/hello/provider/B"};
  if (crossing) {
    const auto seed = unsignedField(manifest, "seed");
    check(seed >= 30399 && seed <= 30411 && taskBusy && tasks.size() == 13
          && manifest.at("window_ms") == 60000 && manifest.at("period_ms") == 4700
          && manifest.at("retry_policy") == "exclude-confirmed-decline-v1"
          && traces.size() == 2, "crossing schedule or retry policy");
    // First arrival uses both full capacities. Then only one Provider meets
    // the four-unit demand. Rebuild the trace independently of the launcher.
    const size_t rotation = seed == 30399 ? 0 : seed - 30400;
    for (size_t actor = 0; actor < 2; ++actor) {
      bool previous = true;
      auto expected = Json::array({{{"offset_ms", 0}, {"available", true}}});
      for (const auto& task : tasks) {
        check(!task.description.memory, "crossing task class");
        if (task.description.id == 1)
          continue;
        const bool full = (task.description.id + rotation) % 2 == actor;
        if (full != previous) {
          expected.push_back({{"offset_ms", task.arrivalMs - 1000}, {"available", full}});
          previous = full;
        }
      }
      check(traces.at(actor).at("changes") == expected, "crossing capacity trace");
    }
  }
  if (irregular) {
    check(traces.size() == 2 && dwell == 0 && !forced
          && manifest.at("recovery_condition") == "prepared", "E3 trace/mode binding");
    for (size_t index = 0; index < traces.size(); ++index) {
      const auto& trace = traces[index];
      check(trace.is_object() && trace.size() == 5 && trace.at("version").is_number_integer()
            && trace.at("version") == 1 && trace.at("producer") == names[index]
            && unsignedField(trace, "window_ms") == unsignedField(manifest, "window_ms")
            && trace.at("tail") == "hold" && trace.at("changes").is_array()
            && !trace.at("changes").empty() && trace.at("changes").size() <= 256,
            "archive trace shape/identity");
      uint64_t previous = 0;
      bool previousState = false;
      size_t count = 0;
      for (const auto& change : trace.at("changes")) {
        check(change.is_object() && change.size() == 2 && change.at("available").is_boolean(),
              "archive trace row shape");
        const auto offset = unsignedField(change, "offset_ms");
        const bool state = change.at("available").get<bool>();
        check(offset < unsignedField(manifest, "window_ms")
              && (count == 0 ? offset == 0 : offset > previous && state != previousState),
              "archive trace order/state");
        previous = offset;
        previousState = state;
        ++count;
      }
    }
  }
  else {
    check(traces.empty(), "trace supplied to legacy archive");
  }
  using Key = std::pair<uint64_t,uint64_t>;
  std::map<uint64_t,Json> arrivals, terminals;
  std::map<Key,Json> attempts, selections, settlements;
  std::map<std::string,std::vector<Json>> executions;
  std::vector<Json> responses, acknowledgments;
  std::set<int> warmed;
  size_t windows = 0, closes = 0, shutdowns = 0;
  auto taskFor = [&](uint64_t id) -> const PlannedTask& {
    check(id > 0 && id <= tasks.size(),"task outside frozen plan");
    return tasks.at(id - 1);
  };
  auto providerIndex = [&](const std::string& name) {
    const auto found = std::find(names.begin(),names.end(),name);
    check(found != names.end(),"unknown Producer");
    return static_cast<int>(found - names.begin());
  };
  auto available = [&](int index, uint64_t time) {
    if (irregular && time >= origin) {
      bool state = false;
      // Independent linear replay; do not use the actor's binary-search state lookup.
      for (const auto& change : traces.at(index).at("changes")) {
        if (unsignedField(change, "offset_ms") * 1000000 > time - origin) break;
        state = change.at("available").get<bool>();
      }
      return state;
    }
    return time < origin || (!forced && (!dwell || (time-origin)/dwell%2 == uint64_t(index)));
  };
  // Independent finite truth table, not the actor's taskScore implementation.
  auto expectedScore = [&](const TaskDescription& task, const std::string& name,
                           const Json& state, uint64_t time) {
    const int index = providerIndex(name);
    const auto published = state.contains("published_ns")
      ? unsignedField(state,"published_ns") : uint64_t{0};
    if (coarse && published && unsignedField(state,"expires_ns") > published
        && unsignedField(state,"expires_ns") - published
        == COARSE_AD_TTL_NS) {
      check(state.at("available") == true
            && state.at("compute_units") == (index == 0 ? 8 : 4)
            && state.at("memory_units") == (index == 0 ? 4 : 8),
            "coarse advertisement is not static service capability");
      return task.memory == (index == 1) ? 2000 : 1000;
    }
    const bool full = available(index,time);
    const bool constricted = taskBusy && !full;
    const int compute = shortage && constricted ? 3 :
                        index == 0 ? (constricted ? 3 : 8) : 4;
    const int memory = shortage && constricted ? 3 :
                       index == 1 ? (constricted ? 3 : 8) : 4;
    check(state.at("compute_units") == compute && state.at("memory_units") == memory,
          "resource identity mismatch");
    check(state.at("available") == (taskBusy || full),"availability trace mismatch");
    if (!taskBusy && !full) return 0;
    if (shortage && constricted) return 0;
    if (!shortage && constricted && task.memory == (index == 1)) return 0;
    return task.memory == (index == 1) ? 2000 : 1000;
  };
  for (const auto& row : users) {
    const auto event = row.at("event").get<std::string>();
    if (event == "window") {
      ++windows;
      check(row.at("t0_ns") == origin && row.at("t1_ns") == end
            && row.at("period_ms") == manifest.at("period_ms"),"window mismatch");
      if (equalAttempts)
        check(row.contains("max_attempts") && unsignedField(row,"max_attempts") == 2,
              "equal-attempts control record");
    }
    else if (event == "cohort_closed") {
      ++closes;
      check(row.at("tasks") == tasks.size() && unsignedField(row,"mono_ns") >= end,
            "cohort closed before complete arrival plan");
    }
    else if (event == "shutdown") {
      ++shutdowns;
      check(row.at("started") == true && row.at("invalid") == 0
            && row.at("tasks") == tasks.size() && row.at("terminals") == tasks.size()
            && row.at("planned_tasks") == tasks.size(),"incomplete native lifecycle");
    }
    else if (event == "arrival" || event == "terminal") {
      const auto id = unsignedField(row,"sequence");
      taskFor(id);
      auto& target = event == "arrival" ? arrivals : terminals;
      check(target.emplace(id,row).second,"duplicate arrival/terminal");
    }
    else if (event == "attempt_submitted" || event == "ack_selection"
             || event == "advertisement_selection") {
      const Key key{unsignedField(row,"sequence"),unsignedField(row,"attempt")};
      taskFor(key.first);
      check(key.second >= 1 && key.second <= attemptLimit,"attempt outside retry budget");
      auto& target = event == "attempt_submitted" ? attempts : selections;
      check(target.emplace(key,row).second,"duplicate attempt/selection");
    }
    else if (event == "attempt_response") responses.push_back(row);
    else if (event == "attempt_settled") {
      check(feedbackV2, "settlement record in legacy archive");
      const Key key{unsignedField(row,"sequence"),unsignedField(row,"attempt")};
      taskFor(key.first);
      check(key.second >= 1 && key.second <= attemptLimit,"attempt outside retry budget");
      check(settlements.emplace(key,row).second,"duplicate attempt settlement");
    }
  }
  check(windows == 1 && closes == 1 && shutdowns == 1
        && arrivals.size() == tasks.size() && terminals.size() == tasks.size(),
        "missing lifecycle/task records");
  std::map<std::string,Key> requestKeys;
  for (const auto& entry : attempts) {
    const auto& key = entry.first;
    const auto& row = entry.second;
    const auto arrival = origin + taskFor(key.first).arrivalMs * 1000000;
    const auto begin = unsignedField(row,"begin_ns"), deadline = unsignedField(row,"deadline_ns");
    check(begin >= arrival && begin < deadline && deadline <= arrival + 2000000000ULL
          && deadline - begin <= 600000000
          && begin >= unsignedField(arrivals.at(key.first),"dispatch_ns")
          && begin <= unsignedField(terminals.at(key.first),"terminal_ns"),"attempt time budget");
    const auto id = row.at("request_id").get<std::string>();
    if (id != "/") check(requestKeys.emplace(id,key).second,"duplicate request identity");
  }
  std::set<Key> responseKeys;
  if (postSelectionWait && !feedbackV2) {
    for (const auto& entry : selections) {
      if (entry.second.at("event") != "ack_selection"
          || entry.second.at("selected").get<std::string>().empty()) continue;
      check(std::none_of(attempts.begin(),attempts.end(),[&](const auto& attempt) {
        if (attempt.first.first != entry.first.first
            || attempt.first.second <= entry.first.second) return false;
        return std::none_of(responses.begin(),responses.end(),[&](const Json& response) {
          return unsignedField(response,"sequence") == entry.first.first
            && unsignedField(response,"attempt") == entry.first.second
            && response.at("identity_verified") == true
            && response.at("echo_verified") == true
            && response.at("status") == false
            && response.at("error") == "task ineligible at admission"
            && unsignedField(response,"mono_ns") <= unsignedField(attempt.second,"begin_ns");
        });
      }),"new invocation after execution-capable selection");
    }
  }
  for (const auto& response : responses) {
    const Key key{unsignedField(response,"sequence"),unsignedField(response,"attempt")};
    check(attempts.count(key) && responseKeys.insert(key).second,"unbound/duplicate response callback");
    check(response.at("request_id") == attempts.at(key).at("request_id"),"response request mismatch");
    check(response.at("status") == false
          || (response.at("identity_verified") == true && response.at("echo_verified") == true),
          "successful response failed native admission");
  }
  for (const auto& row : providers) {
    check(row.at("event") != "crossing_owner_thread", "ACK delay on owner thread");
    if (row.at("event") == "ack_handler") acknowledgments.push_back(row);
    if (row.at("event") != "execution") continue;
    const auto name = row.at("provider").get<std::string>();
    const int index = providerIndex(name);
    const auto task = decodeTaskInput(row.at("command").get<std::string>());
    check(row.at("payload_valid") == true && row.at("task") == taskJson(task),"execution task payload");
    const auto begin = unsignedField(row,"begin_ns"), finish = unsignedField(row,"end_ns");
    check(begin <= finish,"execution clock order");
    const auto score = expectedScore(task,name,row,begin);
    check(row.at("eligible") == (score > 0),"execution eligibility flag contradicts trace");
    if (task.warmup) {
      check(begin < origin && finish < origin && score > 0 && !task.memory
            && task.id == uint64_t(index + 1),"warmup bypass/mismatch");
      check(warmed.insert(index).second,"duplicate warmup execution");
      continue;
    }
    const auto& planned = taskFor(task.id);
    check(taskJson(task) == taskJson(planned.description),"wrong execution task class");
    const auto id = row.at("request_id").get<std::string>();
    check(requestKeys.count(id) && requestKeys.at(id).first == task.id,"unbound execution request");
    const auto key = requestKeys.at(id);
    check(begin >= unsignedField(attempts.at(key),"begin_ns"),"execution before submission");
    check(selections.count(key),"execution without recorded selection");
    const auto& selection = selections.at(key);
    const auto chosen = selection.at("event") == "ack_selection"
      ? selection.at("selected").get<std::string>()
      : selection.at("snapshot").at("producer").get<std::string>();
    if (feedbackV2)
      check(unsignedField(selection,"mono_ns") <= begin, "feedback-v2 execution before selection");
    else check(chosen == name,"wrong Provider executed");
    executions[id].push_back(row);
  }
  check(warmed.size() == 2,"missing real warmup execution");
  if (coarse) {
    std::set<std::string> advertised;
    std::set<std::string> receivedBeforeOrigin;
    for (const auto& row : providers) {
      if (row.at("event") != "advertisement") continue;
      const auto name = row.at("snapshot").at("producer").get<std::string>();
      check(advertised.insert(name).second && unsignedField(row,"mono_ns") < origin,
            "duplicate or late coarse advertisement");
      const TaskDescription probe{1,false,false};
      expectedScore(probe,name,row.at("snapshot"),unsignedField(row,"mono_ns"));
      check(unsignedField(row.at("snapshot"),"expires_ns")
              - unsignedField(row.at("snapshot"),"published_ns") == COARSE_AD_TTL_NS,
            "coarse advertisement lifetime");
    }
    check(advertised.size() == 2,"missing coarse Provider advertisement");
    for (const auto& accepted : users) {
      if (accepted.at("event") != "snapshot_accepted") continue;
      const auto& snapshot = accepted.at("snapshot");
      const auto source = accepted.at("source").get<std::string>();
      check(source == "SVS-advertisement" || source == "fresh-status",
            "unknown coarse snapshot source");
      const auto lifetime = unsignedField(snapshot,"expires_ns")
        - unsignedField(snapshot,"published_ns");
      check(lifetime == (source == "SVS-advertisement" ? COARSE_AD_TTL_NS : TTL_NS),
            "coarse snapshot source/lifetime mismatch");
      check(std::any_of(providers.begin(),providers.end(),[&](const Json& provider) {
        return provider.at("event") == (source == "SVS-advertisement"
                                     ? "advertisement" : "fresh_status")
          && provider.at("snapshot") == snapshot;
      }),"snapshot has no Producer publication");
      if (source == "SVS-advertisement" && unsignedField(accepted,"mono_ns") < origin)
        receivedBeforeOrigin.insert(snapshot.at("producer").get<std::string>());
    }
    check(receivedBeforeOrigin == advertised,
          "User did not admit both initial Provider advertisements before origin");
  }
  for (const auto& entry : selections) {
    const auto& key = entry.first;
    const auto& row = entry.second;
    check(attempts.count(key),"selection without submission");
    if (feedbackV2) continue;
    const auto& task = taskFor(key.first).description;
    const bool solicitation = row.at("event") == "ack_selection";
    check(solicitation == (run.at("arm") == "SOLICIT" || participationStudy),
          "wrong selection mechanism");
    const auto decisionTime = solicitation ? unsignedField(row,"mono_ns")
      : unsignedField(attempts.at(key),"begin_ns");
    int best = 0;
    std::string chosen;
    int untriedBest = 0;
    std::string untriedChosen;
    std::set<std::string> unansweredTargets;
    if (coarse) {
      for (const auto& previous : selections) {
        if (previous.first.first != key.first || previous.first.second >= key.second
            || previous.second.at("event") != "advertisement_selection") continue;
        const bool answered = std::any_of(responses.begin(),responses.end(),[&](const Json& reply) {
          return unsignedField(reply,"sequence") == previous.first.first
            && unsignedField(reply,"attempt") == previous.first.second
            && unsignedField(reply,"mono_ns") <= decisionTime
            && reply.at("late") == false;
        });
        if (!answered)
          unansweredTargets.insert(previous.second.at("snapshot").at("producer"));
      }
    }
    std::set<std::string> seen;
    std::map<std::string,Json> admitted;
    if (!solicitation) {
      std::map<std::string,Json> staticAds, shortStatus;
      for (const auto& accepted : users) {
        if (accepted.at("event") == "snapshot_accepted"
            && unsignedField(accepted,"mono_ns") <= decisionTime) {
          const auto& snapshot = accepted.at("snapshot");
          const auto name = snapshot.at("producer").get<std::string>();
          if (coarse && accepted.at("source") == "fresh-status")
            shortStatus.insert_or_assign(name,snapshot);
          else staticAds.insert_or_assign(name,snapshot);
        }
      }
      admitted = std::move(staticAds);
      if (coarse) {
        for (const auto& entry : shortStatus) {
          if (unsignedField(entry.second,"expires_ns") > decisionTime)
            admitted.insert_or_assign(entry.first,entry.second);
        }
      }
      check(row.at("candidates").size() == admitted.size(),"incomplete cache candidate set");
    }
    for (const auto& candidate : row.at("candidates")) {
      const auto name = candidate.at(solicitation ? "provider" : "producer").get<std::string>();
      check(seen.insert(name).second,"duplicate selection candidate");
      Json state = solicitation ? Json::parse(candidate.at("message").get<std::string>()) : candidate;
      const auto observed = unsignedField(state,solicitation ? "observed_ns" : "published_ns");
      check(observed <= decisionTime,"future candidate observation");
      const int score = expectedScore(task,name,state,observed);
      bool valid = solicitation ? decisionTime - observed < TTL_NS
        : unsignedField(state,"expires_ns") > decisionTime;
      if (solicitation) {
        check(state.at("task") == taskJson(task),"ACK task mismatch");
        check(candidate.at("authenticated") == true && candidate.at("signer") == name,
              "ACK without native trust evidence");
        check(candidate.at("status") == true &&
              ((participationStudy && run.at("arm") == "ACK_ALL") || score > 0),
              "ACK eligibility mismatch");
        check(std::any_of(acknowledgments.begin(),acknowledgments.end(),[&](const Json& ack) {
          return ack.at("provider") == name && ack.at("state") == state;
        }),"ACK not observed in real Provider callback");
      }
      else {
        check(admitted.count(name) && admitted.at(name) == state,
              "candidate is not latest admitted snapshot");
        check(unsignedField(state,"expires_ns") >= observed,"advertisement time reversal");
        const auto lifetime = unsignedField(state,"expires_ns") - observed;
        check(state.at("session") == run.at("session") && state.at("service") == "/HELLO"
              && (coarse ? lifetime == COARSE_AD_TTL_NS || lifetime == TTL_NS
                         : lifetime == TTL_NS),
              "advertisement scope/expiry");
        check(std::any_of(users.begin(),users.end(),[&](const Json& accepted) {
          return accepted.at("event") == "snapshot_accepted"
            && accepted.at("snapshot") == state
            && unsignedField(accepted,"mono_ns") <= decisionTime;
        }),"advertisement without admitted cache record");
      }
      if (valid
          && (participationStudy ? candidate.at("status") == true : score > 0)
          && (participationStudy ? chosen.empty() || name < chosen
                                 : score > best || (score == best && name < chosen))) {
        best = score; chosen = name;
      }
      if (valid && score > 0 && !unansweredTargets.count(name)
          && (score > untriedBest || (score == untriedBest && name < untriedChosen))) {
        untriedBest = score; untriedChosen = name;
      }
    }
    if (coarse && untriedBest > 0) chosen = untriedChosen;
    const auto actual = solicitation ? row.at("selected").get<std::string>()
      : row.at("snapshot").at("producer").get<std::string>();
    check(chosen == actual,"selection differs from the declared ACK policy");
    if (!solicitation) {
      check(std::any_of(row.at("candidates").begin(),row.at("candidates").end(),
        [&](const Json& candidate) { return candidate == row.at("snapshot"); }),
        "selected advertisement differs from observed candidate");
    }
  }
  Json feedbackV2Summary;
  if (feedbackV2) {
    feedbackV2Summary = checkFeedbackV2(FeedbackV2View{manifest, run, tasks, terminals,
      attempts, selections, settlements, executions, requestKeys, responses,
      acknowledgments, users, origin, expectedScore});
  }
  size_t successes = 0, clientSuccesses = 0, duplicateExecutions = 0, lateExecutions = 0;
  std::vector<uint64_t> incorrectTasks;
  uint64_t occupiedUntil = 0;
  for (const auto& planned : tasks) {
    const auto id = planned.description.id;
    const auto arrival = origin + planned.arrivalMs * 1000000;
    const auto& received = arrivals.at(id);
    const auto& terminal = terminals.at(id);
    check(received.at("planned_ns") == arrival && unsignedField(received,"dispatch_ns") >= arrival
          && received.at("task") == taskJson(planned.description),"arrival plan mismatch");
    check(terminal.at("begin_ns") == arrival && terminal.at("deadline_ns") == arrival + 2000000000ULL
          && terminal.at("command") == taskInput(planned.description),"terminal task/deadline mismatch");
    const auto count = static_cast<size_t>(std::count_if(attempts.begin(),attempts.end(),[&](const auto& pair) {
      return pair.first.first == id;
    }));
    check(terminal.at("attempts") == count,"terminal attempt count");
    check(count <= attemptLimit,"task exceeds declared attempt limit");
    for (size_t attempt = 1; attempt <= count; ++attempt)
      check(attempts.count({id,attempt}),"missing attempt sequence");
    const auto outcome = terminal.at("terminal").get<std::string>();
    check(outcome == "success" || outcome == "timeout" || outcome == "rejected"
          || outcome == "attempts_exhausted" || outcome == "uncertain_execution",
          "unknown task outcome");
    check(unsignedField(terminal,"terminal_ns") >= arrival,"terminal before arrival");
    const auto dispatch = unsignedField(received,"dispatch_ns");
    if (dispatch >= arrival + 2000000000ULL) {
      check(outcome == "timeout" && count == 0,"expired arrival admitted");
    }
    else if (dispatch < occupiedUntil) {
      check(outcome == "rejected" && count == 0,"overlapping task admitted");
    }
    else {
      check(outcome != "rejected","idle capacity rejection");
      occupiedUntil = std::min<uint64_t>(unsignedField(terminal,"terminal_ns"),
                                        arrival + 2000000000ULL);
    }
    if (outcome == "timeout") {
      check(unsignedField(terminal,"terminal_ns") >= arrival + 2000000000ULL,
            "timeout before logical deadline");
    }
    if (outcome == "attempts_exhausted")
      check(count == attemptLimit,"retry exhaustion before budget");
    if (outcome == "rejected") check(count == 0,"capacity rejection submitted work");
    size_t effects = 0, late = 0;
    for (const auto& pair : executions) {
      if (requestKeys.at(pair.first).first != id) continue;
      for (const auto& execution : pair.second) {
        if (execution.at("eligible") != true) continue;
        ++effects;
        if (unsignedField(execution,"end_ns") >= arrival + 2000000000ULL) ++late;
      }
    }
    duplicateExecutions += effects > 1 ? effects - 1 : 0;
    lateExecutions += late;
    if (effects > 1 || late > 0) incorrectTasks.push_back(id);
    if (outcome != "success") continue;
    ++clientSuccesses;
    const Key key{id,unsignedField(terminal,"success_attempt")};
    const auto request = terminal.at("success_request_id").get<std::string>();
    check(attempts.count(key) && requestKeys.count(request) && requestKeys.at(request) == key
          && executions.count(request),"success without bound actual execution");
    const auto& matching = executions.at(request);
    const auto completed = unsignedField(terminal,"success_response_ns");
    check(std::any_of(matching.begin(),matching.end(),[&](const Json& execution) {
      return execution.at("eligible") == true
          && execution.at("provider") == terminal.at("success_provider")
          && unsignedField(execution,"end_ns") <= completed;
    })
          && completed < (postSelectionWait ? arrival + 2000000000ULL
                                           : unsignedField(attempts.at(key),"deadline_ns"))
          && completed <= unsignedField(terminal,"terminal_ns")
          && unsignedField(terminal,"terminal_ns") < arrival + 2000000000ULL,"late/invalid success");
    check(std::any_of(responses.begin(),responses.end(),[&](const Json& response) {
      return response.at("sequence") == id && response.at("attempt") == key.second
        && response.at("request_id") == request
        && response.at("provider") == terminal.at("success_provider")
        && response.at("status") == true && response.at("identity_verified") == true
        && response.at("echo_verified") == true && response.at("late") == false
        && unsignedField(response,"mono_ns") <= completed;
    }),"success without native response verification");
    if (effects == 1 && late == 0) ++successes;
  }
  size_t executionCount = 0;
  for (const auto& pair : executions) executionCount += pair.second.size();
  Json result{{"event","dynamic_record_oracle_complete"},{"qualified",true},
          {"run_id",run.at("id")},{"tasks",tasks.size()},{"successes",successes},
          {"client_successes",clientSuccesses},{"duplicate_executions",duplicateExecutions},
          {"late_executions",lateExecutions},{"incorrect_tasks",incorrectTasks},
          {"executions",executionCount},
          {"scope","native record consistency; not independent signature verification"}};
  if (feedbackV2) result.update(feedbackV2Summary);
  return result;
}

size_t
checkRecordFixtures()
{
  // Literal trace: one compute task, one selected execution, two prior warmups.
  const uint64_t origin = 10000000000ULL;
  const std::string a = "/example/hello/provider/A", b = "/example/hello/provider/B";
  const TaskDescription task{1,false,false};
  const Json plan = Json::parse(R"({"version":1,"window_ms":1000,"period_ms":4700,
    "tasks":[{"task":1,"arrival_ms":0,"class":"compute"}]})");
  const Json manifest = Json::parse(R"({"window_ms":1000,"period_ms":4700,
    "dwell_ms":0,"force_unavailable":false})");
  const Json run{{"id","fixture"},{"arm","SOLICIT"},{"session","fixture"},{"origin_ns",origin}};
  const Json state{{"available",true},{"compute_units",8},{"memory_units",4},
                   {"observed_ns",origin+10},{"task",taskJson(task)}};
  std::vector<Json> users{
    {{"event","window"},{"t0_ns",origin},{"t1_ns",origin+1000000000}, {"period_ms",4700}},
    {{"event","arrival"},{"sequence",1},{"planned_ns",origin},{"dispatch_ns",origin},
     {"task",taskJson(task)}},
    {{"event","attempt_submitted"},{"sequence",1},{"attempt",1},{"request_id","/request/1"},
     {"begin_ns",origin},{"deadline_ns",origin+600000000}},
    {{"event","ack_selection"},{"sequence",1},{"attempt",1},{"selected",a},
     {"mono_ns",origin+20},{"candidates",Json::array({Json{{"provider",a},
       {"authenticated",true},{"signer",a},{"status",true},{"message",state.dump()}}})}},
    {{"event","attempt_response"},{"sequence",1},{"attempt",1},{"request_id","/request/1"},
     {"provider",a},{"status",true},{"identity_verified",true},{"echo_verified",true},
     {"late",false},{"mono_ns",origin+40}},
    {{"event","terminal"},{"sequence",1},{"command",taskInput(task)},{"begin_ns",origin},
     {"deadline_ns",origin+2000000000},{"terminal_ns",origin+50},{"terminal","success"},
     {"attempts",1},{"success_attempt",1},{"success_request_id","/request/1"},
     {"success_provider",a},{"success_response_ns",origin+40}},
    {{"event","cohort_closed"},{"tasks",1},{"mono_ns",origin+1000000000}},
    {{"event","shutdown"},{"started",true},{"invalid",0},{"tasks",1},
     {"terminals",1},{"planned_tasks",1}}
  };
  auto execution = [&](const TaskDescription& description, const std::string& producer,
                       uint64_t begin, const std::string& request) {
    return Json{{"event","execution"},{"provider",producer},{"command",taskInput(description)},
      {"task",taskJson(description)},{"payload_valid",true},{"available",true},{"eligible",true},
      {"compute_units",producer == a ? 8 : 4},{"memory_units",producer == a ? 4 : 8},
      {"begin_ns",begin},{"end_ns",begin+1},{"request_id",request}};
  };
  std::vector<Json> providers{
    execution({1,false,true},a,origin-100,"/warm/1"),
    execution({2,false,true},b,origin-100,"/warm/2"),
    {{"event","ack_handler"},{"provider",a},{"state",state}},
    execution(task,a,origin+30,"/request/1")
  };
  // Match JSONL parsing: positive integer literals become unsigned values.
  for (auto& row : users) row = Json::parse(row.dump());
  for (auto& row : providers) row = Json::parse(row.dump());
  check(checkRecords(plan,manifest,run,users,providers).at("qualified") == true,
        "valid archive fixture rejected");
  auto repeated = providers;
  repeated.push_back(execution(task,a,origin+35,"/request/1"));
  auto repeatedResult = checkRecords(plan,manifest,run,users,repeated);
  check(repeatedResult.at("successes") == 0 && repeatedResult.at("client_successes") == 1
        && repeatedResult.at("duplicate_executions") == 1
        && repeatedResult.at("incorrect_tasks") == Json::array({1}),
        "duplicate execution counted as correct completion");
  auto lateExecution = providers;
  lateExecution.push_back(execution(task,a,origin+2000000000ULL,"/request/1"));
  auto lateResult = checkRecords(plan,manifest,run,users,lateExecution);
  check(lateResult.at("successes") == 0 && lateResult.at("late_executions") == 1,
        "late execution counted as correct completion");
  size_t rejected = 0;
  auto waitManifest = manifest;
  waitManifest["post_selection_wait"] = true;
  auto delayedUsers = users;
  delayedUsers.at(4)["mono_ns"] = origin + 700000000ULL;
  delayedUsers.at(5)["success_response_ns"] = origin + 700000000ULL;
  delayedUsers.at(5)["terminal_ns"] = origin + 710000000ULL;
  auto delayedProviders = providers;
  delayedProviders.at(3)["begin_ns"] = origin + 650000000ULL;
  delayedProviders.at(3)["end_ns"] = origin + 650000001ULL;
  check(checkRecords(plan,waitManifest,run,delayedUsers,delayedProviders).at("successes") == 1,
        "post-selection response within task deadline rejected");
  auto unsafeRetry = delayedUsers;
  unsafeRetry.at(5)["terminal_ns"] = origin + 900000000ULL;
  unsafeRetry.at(5)["attempts"] = uint64_t{2};
  unsafeRetry.insert(unsafeRetry.begin() + 5,
    Json{{"event","attempt_submitted"},{"sequence",uint64_t{1}},
         {"attempt",uint64_t{2}},
         {"request_id","/request/2"},{"begin_ns",origin+800000000ULL},
         {"deadline_ns",origin+1400000000ULL}});
  bool retryRejected = false;
  std::string rejectionReason;
  try { checkRecords(plan,waitManifest,run,unsafeRetry,delayedProviders); }
  catch (const std::exception& error) {
    rejectionReason = error.what();
    retryRejected = rejectionReason.find("new invocation after execution-capable selection")
      != std::string::npos;
  }
  check(retryRejected,"unsafe retry reached wrong boundary: " + rejectionReason);
  ++rejected;
  // Recovery checks use two predetermined visits, independently of response outcomes.
  const std::vector<PlannedTask> recoveryTasks{{{1, false, false}, 0}, {{2, true, false}, 4700}};
  Json recoveryManifest{{"recovery_condition", "reregister"},
    {"clock_anchor", {{"mono_ns", uint64_t{0}}, {"wall_ns", uint64_t{1000000000000ULL}}}}};
  auto recoveryProviders = providers;
  std::vector<Json> recoveryUsers;
  for (const auto& name : {a, b}) {
    Json binding{{"targeted.registrationGeneration", "1"},
      {"targeted.providerBootEpoch", name == a ? "123" : "456"}, {"targeted.expiresAtMs", "1100000"}};
    recoveryUsers.push_back({{"event", "warmup_response"}, {"provider", name},
      {"mono_ns", origin - 50}, {"response_binding", binding}});
    recoveryProviders.push_back({{"event", "recovery_prepared"}, {"provider", name},
      {"boot_epoch", name == a ? "123" : "456"},
      {"condition", "reregister"}, {"before_generation", uint64_t{1}},
      {"after_generation", uint64_t{2}}, {"mono_ns", origin - 10}});
  }
  for (auto& row : recoveryProviders) {
    if (row.at("event") != "execution") continue;
    row["registration_generation"] = uint64_t{
      decodeTaskInput(row.at("command").get<std::string>()).warmup ? 1U : 2U};
    row["request_mode"] = uint64_t{nsf::tlv::NormalRequest};
  }
  recoveryUsers.push_back({{"event", "attempt_response"}, {"provider", a},
    {"request_id", "/request/1"}, {"status", true},
    {"response_binding", {{"targeted.registrationGeneration", nullptr},
                          {"targeted.providerBootEpoch", nullptr}, {"targeted.expiresAtMs", nullptr}}}});
  checkRecoveryRecords(recoveryManifest, run, recoveryTasks, recoveryUsers, recoveryProviders);
  auto bootstrapRun = run;
  bootstrapRun["arm"] = "ADS100";
  auto bootstrapProviders = recoveryProviders;
  bootstrapProviders.at(3)["request_mode"] = uint64_t{nsf::tlv::TargetedBootstrapRequest};
  auto bootstrapUsers = recoveryUsers;
  bootstrapUsers.back()["response_binding"] = {{"targeted.registrationGeneration", "2"},
    {"targeted.providerBootEpoch", "123"}, {"targeted.expiresAtMs", "1100000"}};
  checkRecoveryRecords(recoveryManifest, bootstrapRun, recoveryTasks, bootstrapUsers, bootstrapProviders);
  auto preparedManifest = recoveryManifest;
  preparedManifest["recovery_condition"] = "prepared";
  auto preparedProviders = recoveryProviders;
  for (auto& row : preparedProviders) {
    if (row.at("event") == "recovery_prepared") {
      row["condition"] = "prepared";
      row["after_generation"] = uint64_t{1};
    }
    if (row.at("event") == "execution") row["registration_generation"] = uint64_t{1};
  }
  checkRecoveryRecords(preparedManifest, run, recoveryTasks, recoveryUsers, preparedProviders);
  auto traceManifest = manifest;
  traceManifest.update(preparedManifest);
  traceManifest["schema"] = "ndnsf-dynamic205-e3-v1";
  traceManifest["window_ms"] = uint64_t{5000};
  auto tracePlan = plan;
  tracePlan["window_ms"] = uint64_t{5000};
  tracePlan["tasks"].push_back({{"task", uint64_t{2}}, {"arrival_ms", uint64_t{4700}},
                               {"class", "memory"}});
  auto traceUsers = users;
  traceUsers.at(0)["t1_ns"] = origin + 5000000000ULL;
  traceUsers.at(4)["response_binding"] = recoveryUsers.back().at("response_binding");
  traceUsers.at(6)["tasks"] = uint64_t{2};
  traceUsers.at(6)["mono_ns"] = origin + 5000000000ULL;
  for (const auto* field : {"tasks", "terminals", "planned_tasks"})
    traceUsers.at(7)[field] = uint64_t{2};
  traceUsers.insert(traceUsers.end(), recoveryUsers.begin(), recoveryUsers.begin() + 2);
  const TaskDescription secondTask{2, true, false};
  traceUsers.push_back({{"event", "arrival"}, {"sequence", uint64_t{2}},
    {"planned_ns", origin + 4700000000ULL}, {"dispatch_ns", origin + 4700000000ULL},
    {"task", taskJson(secondTask)}});
  traceUsers.push_back({{"event", "terminal"}, {"sequence", uint64_t{2}},
    {"begin_ns", origin + 4700000000ULL}, {"deadline_ns", origin + 6700000000ULL},
    {"terminal_ns", origin + 6700000000ULL}, {"terminal", "timeout"},
    {"attempts", uint64_t{0}}, {"command", taskInput(secondTask)}});
  std::vector<Json> traces;
  for (const auto& name : {a, b}) {
    traces.push_back(Json{{"version", 1}, {"producer", name}, {"window_ms", uint64_t{5000}},
      {"tail", "hold"}, {"changes", Json::array({
        Json{{"offset_ms", uint64_t{0}}, {"available", true}},
        Json{{"offset_ms", uint64_t{731}}, {"available", false}}})}});
  }
  check(checkRecords(tracePlan, traceManifest, run, traceUsers, preparedProviders, traces)
        .at("qualified") == true, "valid irregular archive rejected");
  auto denyTrace = [&](std::vector<Json> broken) {
    bool failed = false;
    try { checkRecords(tracePlan, traceManifest, run, traceUsers, preparedProviders, broken); }
    catch (const std::exception&) { failed = true; }
    check(failed, "corrupt irregular archive accepted");
    ++rejected;
  };
  auto badTraces = traces; badTraces.pop_back(); denyTrace(badTraces);
  badTraces = traces; badTraces[0]["producer"] = b; denyTrace(badTraces);
  badTraces = traces; badTraces[0]["changes"][1]["offset_ms"] = -1; denyTrace(badTraces);
  badTraces = traces; badTraces[0]["tail"] = "repeat"; denyTrace(badTraces);
  badTraces = traces; badTraces[0]["changes"][0]["available"] = false;
  badTraces[0]["changes"][1]["available"] = true; denyTrace(badTraces);
  auto crossedTrace = traces;
  crossedTrace[0]["changes"][1]["offset_ms"] = uint64_t{1};
  auto crossedProviders = preparedProviders;
  crossedProviders.at(3)["begin_ns"] = origin + 1000000;
  crossedProviders.at(3)["end_ns"] = origin + 1000001;
  crossedProviders.at(3)["available"] = false;
  crossedProviders.at(3)["eligible"] = false;
  auto crossedUsers = traceUsers;
  crossedUsers.at(4)["status"] = false;
  crossedUsers.at(4)["late"] = true;
  crossedUsers.at(4)["mono_ns"] = origin + 2000000001ULL;
  crossedUsers.at(5)["terminal"] = "timeout";
  crossedUsers.at(5)["terminal_ns"] = origin + 2000000000ULL;
  check(checkRecords(tracePlan, traceManifest, run, crossedUsers, crossedProviders, crossedTrace)
        .at("qualified") == true, "selection-before-transition failure rejected");
  crossedProviders.at(3)["eligible"] = true;
  bool badEligibility = false;
  try { checkRecords(tracePlan, traceManifest, run, crossedUsers, crossedProviders, crossedTrace); }
  catch (const std::exception&) { badEligibility = true; }
  check(badEligibility, "execution eligibility contradicting trace accepted");
  ++rejected;
  for (const Json badGeneration : {Json("1"), Json(nullptr)}) {
    auto broken = bootstrapUsers;
    broken.back()["response_binding"]["targeted.registrationGeneration"] = badGeneration;
    bool failed = false;
    try { checkRecoveryRecords(recoveryManifest, bootstrapRun, recoveryTasks, broken, bootstrapProviders); }
    catch (const std::exception&) { failed = true; }
    check(failed, "invalid bootstrap response generation accepted");
    ++rejected;
  }
  auto denyRecovery = [&](const std::vector<Json>& userRows, const std::vector<Json>& providerRows) {
    bool failed = false;
    try { checkRecoveryRecords(recoveryManifest, run, recoveryTasks, userRows, providerRows); }
    catch (const std::exception&) { failed = true; }
    check(failed, "corrupt recovery fixture accepted");
    ++rejected;
  };
  auto brokenRecovery = recoveryProviders;
  brokenRecovery.pop_back(); denyRecovery(recoveryUsers, brokenRecovery);
  brokenRecovery = recoveryProviders;
  brokenRecovery.push_back(brokenRecovery.back()); denyRecovery(recoveryUsers, brokenRecovery);
  brokenRecovery = recoveryProviders;
  brokenRecovery.back()["after_generation"] = uint64_t{1}; denyRecovery(recoveryUsers, brokenRecovery);
  brokenRecovery = recoveryProviders;
  brokenRecovery.back()["mono_ns"] = origin + 1; denyRecovery(recoveryUsers, brokenRecovery);
  brokenRecovery = recoveryProviders;
  brokenRecovery.at(3)["registration_generation"] = uint64_t{1};
  denyRecovery(recoveryUsers, brokenRecovery);
  auto brokenWarmup = recoveryUsers;
  brokenWarmup.front()["response_binding"]["targeted.providerBootEpoch"] = "456";
  denyRecovery(brokenWarmup, recoveryProviders);
  brokenWarmup = recoveryUsers;
  brokenWarmup.front()["response_binding"]["targeted.expiresAtMs"] = "1";
  denyRecovery(brokenWarmup, recoveryProviders);
  brokenWarmup = recoveryUsers;
  brokenWarmup.push_back(brokenWarmup.front()); denyRecovery(brokenWarmup, recoveryProviders);
  auto deny = [&](std::vector<Json> changedUsers, std::vector<Json> changedProviders) {
    bool failed = false;
    try { checkRecords(plan,manifest,run,changedUsers,changedProviders); }
    catch (const std::exception&) { failed = true; }
    check(failed,"corrupt archive fixture accepted");
    ++rejected;
  };
  auto changed = users; changed.erase(changed.begin()+1); deny(changed,providers);
  changed = users; changed.push_back(users.at(5)); deny(changed,providers);
  changed = users; changed.at(3)["selected"] = b; deny(changed,providers);
  auto wrong = providers; wrong.back()["request_id"] = "/wrong"; deny(users,wrong);
  wrong = providers; wrong.pop_back(); deny(users,wrong);
  changed = users; changed.at(4)["echo_verified"] = false; deny(changed,providers);
  changed = users; changed.at(5)["terminal"] = "timeout"; deny(changed,providers);
  changed = users; changed.erase(changed.begin()+2,changed.begin()+5);
  changed.at(2)["terminal"] = "rejected"; changed.at(2)["attempts"] = 0;
  wrong = providers; wrong.pop_back(); deny(changed,wrong);
  auto adsRun = run; adsRun["arm"] = "ADS100";
  auto ads = users;
  auto snapshot = [&](const std::string& producer) {
    return Json{{"producer",producer},{"service","/HELLO"},{"session","fixture"},
      {"sequence",uint64_t{1}},{"published_ns",origin-100},{"expires_ns",origin-100+TTL_NS},
      {"available",true},{"compute_units",producer == a ? 8 : 4},
      {"memory_units",producer == a ? 4 : 8}};
  };
  const auto first = snapshot(a), second = snapshot(b);
  ads.at(3) = {{"event","advertisement_selection"},{"sequence",uint64_t{1}},
    {"attempt",uint64_t{1}},{"snapshot",first},{"candidates",Json::array({first,second})}};
  ads.insert(ads.begin(),Json{{"event","snapshot_accepted"},{"snapshot",first},{"mono_ns",origin-50}});
  ads.insert(ads.begin(),Json{{"event","snapshot_accepted"},{"snapshot",second},{"mono_ns",origin-50}});
  check(checkRecords(plan,manifest,adsRun,ads,providers).at("qualified") == true,
        "valid advertisement archive rejected");
  auto denyAds = [&](std::vector<Json> records) {
    bool failed = false;
    try { checkRecords(plan,manifest,adsRun,records,providers); }
    catch (const std::exception&) { failed = true; }
    check(failed,"corrupt advertisement archive accepted");
    ++rejected;
  };
  changed = ads; changed.at(5)["candidates"] = Json::array({second}); denyAds(changed);
  changed = ads;
  auto newer = first; newer["sequence"] = uint64_t{2};
  changed.insert(changed.begin()+2,Json{{"event","snapshot_accepted"},
    {"snapshot",newer},{"mono_ns",origin-25}});
  denyAds(changed);
  auto checkOccupancy = [&](uint64_t windowMs, uint64_t periodMs) {
    const uint64_t count = (windowMs + periodMs - 1) / periodMs;
    Json planned = Json::array();
    std::vector<Json> records{
      {{"event","window"},{"t0_ns",origin},{"t1_ns",origin+windowMs*1000000},
       {"period_ms",periodMs}}
    };
    uint64_t busyUntil = 0;
    for (uint64_t index = 0; index < count; ++index) {
      const TaskDescription item{index+1,index%2 == 1,false};
      const auto arrival = origin + index*periodMs*1000000;
      const bool busy = arrival < busyUntil;
      planned.push_back({{"task",item.id},{"arrival_ms",index*periodMs},
                         {"class",item.memory ? "memory" : "compute"}});
      records.push_back({{"event","arrival"},{"sequence",item.id},{"planned_ns",arrival},
        {"dispatch_ns",arrival},{"task",taskJson(item)}});
      records.push_back({{"event","terminal"},{"sequence",item.id},{"begin_ns",arrival},
        {"deadline_ns",arrival+2000000000ULL},{"command",taskInput(item)},{"attempts",uint64_t{0}},
        {"terminal",busy ? "rejected" : "timeout"},
        {"terminal_ns",busy ? arrival : arrival+2000000000ULL}});
      if (!busy) busyUntil = arrival+2000000000ULL;
    }
    records.push_back({{"event","cohort_closed"},{"tasks",count},
                       {"mono_ns",origin+windowMs*1000000}});
    records.push_back({{"event","shutdown"},{"started",true},{"invalid",0},
                       {"tasks",count},{"terminals",count},{"planned_tasks",count}});
    Json planMany{{"version",1},{"window_ms",windowMs},{"period_ms",periodMs},{"tasks",planned}};
    auto manifestMany = manifest;
    manifestMany["window_ms"] = windowMs; manifestMany["period_ms"] = periodMs;
    std::vector<Json> warmups{providers.at(0),providers.at(1)};
    check(checkRecords(planMany,manifestMany,adsRun,records,warmups).at("qualified") == true,
          "valid occupied/released capacity trace rejected");
    // Change the second arrival to the opposite admission decision.
    records.at(4)["terminal"] = periodMs == 100 ? "timeout" : "rejected";
    records.at(4)["terminal_ns"] = origin+periodMs*1000000+2000000000ULL;
    bool failed = false;
    try { checkRecords(planMany,manifestMany,adsRun,records,warmups); }
    catch (const std::exception&) { failed = true; }
    check(failed,"incorrect occupancy decision accepted");
    ++rejected;
  };
  checkOccupancy(1000,100);
  checkOccupancy(5000,4700);

  // Spec300 v2 feedback-ablation fixtures: complete native record sets with a
  // literal availability trace. Offsets in V2AttemptSpec are relative to origin.
  const uint64_t v2Origin = 20000000000ULL;
  struct V2AttemptSpec {
    uint64_t begin;
    std::vector<std::string> acks;
    std::string selected;
    std::string decline;
    std::string success;
    uint64_t responseNs;
    uint64_t settledNs;
    std::string reason;
    bool late = false;
  };
  struct V2TaskSpec {
    TaskDescription description;
    uint64_t arrivalMs;
    std::vector<V2AttemptSpec> attempts;
  };
  struct V2Archive {
    Json plan, manifest, run;
    std::vector<Json> users, providers, traces;
  };
  auto v2Build = [&](const std::string& arm,uint64_t window,
                     const std::vector<V2TaskSpec>& planned) {
    const bool ackAll = arm != "FEEDBACK";
    const bool filter = arm != "ACK_ALL";
    Json planTasks = Json::array();
    for (const auto& entry : planned)
      planTasks.push_back({{"task",entry.description.id},{"arrival_ms",entry.arrivalMs},
        {"class",entry.description.memory ? "memory" : "compute"}});
    V2Archive archive;
    archive.plan = {{"version",uint64_t{1}},{"window_ms",window},
      {"period_ms",uint64_t{4700}},{"tasks",planTasks}};
    archive.manifest = {
      {"schema","ndnsf-feedback-ablation-v2"},{"window_ms",window},
      {"period_ms",uint64_t{4700}},{"dwell_ms",uint64_t{0}},
      {"force_unavailable",false},{"condition","task-busy"},
      {"recovery_condition","prepared"},
      {"retry_policy","exclude-confirmed-decline-v1"},
      {"post_selection_wait",true},
      {"clock_anchor",{{"mono_ns",uint64_t{0}},
                       {"wall_ns",uint64_t{1000000000000ULL}}}},
      {"availability_trace",{{"profile","fast"},{"files",Json::array()}}}};
    archive.run = {{"id","v2-fixture"},{"arm",arm},{"session","v2-session"},
      {"origin_ns",v2Origin},{"user_exit",0},{"ack_all",ackAll},
      {"filter_resources",filter},{"exclude_declined",true}};
    auto stateFor = [&](const std::string& name,const TaskDescription& task,
                        uint64_t observed) {
      return Json{{"available",true},
        {"compute_units",name == a ? 3 : 4},
        {"memory_units",name == a ? 4 : 8},
        {"observed_ns",observed},{"task",taskJson(task)}};
    };
    auto executionFor = [&](const std::string& name,const TaskDescription& task,
                            const std::string& request,uint64_t begin,uint64_t end,
                            bool eligible,bool warmup) {
      return Json{{"event","execution"},{"provider",name},{"request_id",request},
        {"registration_generation",uint64_t{1}},
        {"request_mode",uint64_t{warmup ? nsf::tlv::TargetedBootstrapRequest : nsf::tlv::NormalRequest}},
        {"invocation_v3",true},{"command",taskInput(task)},{"task",taskJson(task)},
        {"eligible",eligible},{"payload_valid",true},{"available",true},
        {"compute_units",name == a ? (warmup ? 8 : 3) : 4},
        {"memory_units",name == a ? 4 : 8},
        {"begin_ns",begin},{"end_ns",end}};
    };
    std::vector<Json> users, providers;
    users.push_back({{"event","strategy"},{"mode","SOLICIT"},
      {"participation_study",true},{"filter_resources",filter},
      {"exclude_declined",true},
      {"retry_policy","exclude-confirmed-decline-v1"},
      {"attempt_ms",uint64_t{600}},{"ack_ms",uint64_t{250}},
      {"max_attempts",uint64_t{3}},{"mono_ns",v2Origin - 500}});
    providers.push_back(executionFor(a,{1,false,true},"/warm/1",
      v2Origin - 300000000,v2Origin - 299000000,true,true));
    providers.push_back(executionFor(b,{2,false,true},"/warm/2",
      v2Origin - 300000000,v2Origin - 299000000,true,true));
    for (size_t index = 0; index < 2; ++index) {
      const auto name = index == 0 ? a : b;
      Json binding{{"targeted.providerBootEpoch",index == 0 ? "123" : "456"},
        {"targeted.registrationGeneration","1"},
        {"targeted.expiresAtMs","1040000"},
        {"targeted.batchCount",uint64_t{1}}};
      users.push_back({{"event","warmup_response"},{"provider",name},
        {"mono_ns",v2Origin - 200000000},{"response_binding",binding}});
      providers.push_back({{"event","recovery_prepared"},{"provider",name},
        {"boot_epoch",index == 0 ? "123" : "456"},{"condition","prepared"},
        {"before_generation",uint64_t{1}},{"after_generation",uint64_t{1}},
        {"mono_ns",v2Origin - 100000000}});
    }
    users.push_back({{"event","window"},{"t0_ns",v2Origin},
      {"t1_ns",v2Origin + window * 1000000},{"period_ms",uint64_t{4700}}});
    for (const auto& entry : planned) {
      std::set<std::string> declined;
      const auto id = entry.description.id;
      const auto arrival = v2Origin + entry.arrivalMs * 1000000;
      const auto deadline = arrival + 2000000000ULL;
      users.push_back({{"event","arrival"},{"sequence",id},{"planned_ns",arrival},
        {"dispatch_ns",arrival},{"task",taskJson(entry.description)}});
      uint64_t number = 0;
      std::string outcome, successProvider, successRequest;
      uint64_t terminalNs = deadline, successResponseNs = 0;
      int successAttempt = 0;
      for (const auto& attempt : entry.attempts) {
        ++number;
        const auto begin = v2Origin + attempt.begin;
        const auto decision = begin + 20000000ULL;
        const auto observed = begin + 10000000ULL;
        const auto localDeadline = std::min<uint64_t>(deadline,begin + 600000000ULL);
        const auto request = "/request/" + std::to_string(id) + "/"
          + std::to_string(number);
        users.push_back({{"event","attempt_submitted"},{"sequence",id},
          {"attempt",number},{"request_id",request},{"target",""},
          {"begin_ns",begin},{"deadline_ns",localDeadline}});
        Json candidates = Json::array();
        size_t resourceEligible = 0, excludedCount = 0, remaining = 0;
        for (const auto& name : attempt.acks) {
          const auto state = stateFor(name,entry.description,observed);
          candidates.push_back({{"provider",name},{"authenticated",true},
            {"signer",name},{"status",true},{"message",state.dump()},
            {"request_id",request},{"service","/HELLO"}});
          const bool eligible = name == b || entry.description.memory;
          if (eligible) ++resourceEligible;
          if (declined.count(name)) ++excludedCount;
          else if (!filter || eligible) ++remaining;
          providers.push_back({{"event","ack_handler"},{"provider",name},
            {"state",state},{"decision_status",ackAll || eligible},
            {"ack_all",ackAll},{"invocation_v3",true},
            {"mono_ns",observed}});
        }
        for (const auto& name : {a,b}) {
          if (std::find(attempt.acks.begin(),attempt.acks.end(),name)
              != attempt.acks.end()) continue;
          providers.push_back({{"event","ack_handler"},{"provider",name},
            {"state",stateFor(name,entry.description,observed)},
            {"decision_status",ackAll || name == b || entry.description.memory},{"ack_all",ackAll},
            {"invocation_v3",true},{"mono_ns",observed}});
        }
        Json excludedNames = Json::array();
        for (const auto& name : declined) excludedNames.push_back(name);
        users.push_back({{"event","ack_selection"},{"sequence",id},
          {"attempt",number},{"candidates",candidates},
          {"selected",attempt.selected},{"filter_resources",filter},
          {"exclude_declined",true},{"excluded",excludedNames},
          {"candidate_count",candidates.size()},
          {"resource_eligible",resourceEligible},
          {"excluded_count",excludedCount},{"remaining",remaining},{"mono_ns",decision}});
        if (!attempt.decline.empty() || !attempt.success.empty()) {
          const auto responseNs = v2Origin + attempt.responseNs;
          const auto executionBegin = responseNs - 20000000ULL;
          const bool success = !attempt.success.empty();
          const auto name = success ? attempt.success : attempt.decline;
          providers.push_back(executionFor(name,entry.description,request,
            executionBegin,executionBegin + 1,success,false));
          Json binding{{"targeted.providerBootEpoch",nullptr},
            {"targeted.registrationGeneration",nullptr},
            {"targeted.expiresAtMs",nullptr},{"targeted.batchCount",uint64_t{0}}};
          users.push_back({{"event","attempt_response"},{"sequence",id},
            {"attempt",number},{"provider",name},
            {"status",success},{"request_id",request},
            {"identity_verified",true},{"echo_verified",true},
            {"late",attempt.late},
            {"error",success ? "" : "task ineligible at admission"},
            {"data_name",nsf::makeResponseNameV2(ndn::Name(name),ndn::Name("/example/hello/user"),
              ndn::Name("/HELLO"),ndn::Name(request)).toUri()},
            {"wire_digest","sha256:" + sha256Hex(request + ":wire")},
            {"echo_sha256",sha256Hex(taskInput(entry.description))},
            {"mono_ns",responseNs},{"response_binding",binding}});
        }
        users.push_back({{"event","attempt_settled"},{"sequence",id},
          {"attempt",number},{"request_id",request},
          {"settled_ns",v2Origin + attempt.settledNs},{"reason",attempt.reason}});
        if (attempt.reason == "declined") declined.insert(attempt.selected);
        if (attempt.reason == "success") {
          outcome = "success";
          successAttempt = static_cast<int>(number);
          successProvider = attempt.selected;
          successRequest = request;
          successResponseNs = v2Origin + attempt.responseNs;
          terminalNs = v2Origin + attempt.settledNs + 10000000ULL;
        }
        else if (attempt.reason == "expired") {
          outcome = "timeout";
          terminalNs = deadline;
        }
        else if (attempt.reason == "uncertain") {
          outcome = "uncertain_execution";
          terminalNs = v2Origin + attempt.settledNs + 10000000ULL;
        }
        else {
          outcome = number >= 3 ? "attempts_exhausted" : "timeout";
          terminalNs = number >= 3
            ? v2Origin + attempt.settledNs + 10000000ULL : deadline;
        }
      }
      users.push_back({{"event","terminal"},{"sequence",id},
        {"command",taskInput(entry.description)},{"begin_ns",arrival},
        {"deadline_ns",deadline},{"terminal_ns",terminalNs},{"terminal",outcome},
        {"attempts",number},{"success_attempt",successAttempt},
        {"success_provider",successProvider},{"success_request_id",successRequest},
        {"success_response_ns",successResponseNs}});
    }
    users.push_back({{"event","cohort_closed"},{"tasks",planned.size()},
      {"mono_ns",v2Origin + window * 1000000}});
    users.push_back({{"event","shutdown"},{"started",true},{"invalid",0},
      {"tasks",planned.size()},{"terminals",planned.size()},
      {"planned_tasks",planned.size()}});
    archive.traces.push_back({{"version",uint64_t{1}},{"producer",a},
      {"window_ms",window},{"tail","hold"},
      {"changes",Json::array({Json{{"offset_ms",uint64_t{0}},{"available",false}}})}});
    archive.traces.push_back({{"version",uint64_t{1}},{"producer",b},
      {"window_ms",window},{"tail","hold"},
      {"changes",Json::array({Json{{"offset_ms",uint64_t{0}},{"available",true}}})}});
    for (auto& row : users) row = Json::parse(row.dump());
    for (auto& row : providers) row = Json::parse(row.dump());
    archive.users = std::move(users);
    archive.providers = std::move(providers);
    return archive;
  };
  auto v2FindUser = [&](std::vector<Json>& rows,const std::string& event,
                        uint64_t sequence,uint64_t attempt) -> Json& {
    for (auto& row : rows) {
      if (row.at("event") != event) continue;
      if (sequence && (!row.contains("sequence")
                       || unsignedField(row,"sequence") != sequence)) continue;
      if (attempt && (!row.contains("attempt")
                      || unsignedField(row,"attempt") != attempt)) continue;
      return row;
    }
    throw std::runtime_error("v2 fixture row missing: " + event);
  };
  auto v2EraseExecution = [&](std::vector<Json>& rows,const std::string& request) {
    rows.erase(std::remove_if(rows.begin(),rows.end(),[&](const Json& row) {
      return row.at("event") == "execution"
        && row.contains("request_id") && row.at("request_id") == request;
    }),rows.end());
  };
  auto v2Require = [&](const V2Archive& archive,size_t declines,size_t successes,
                       size_t empties) {
    const auto result = checkRecords(archive.plan,archive.manifest,archive.run,
      archive.users,archive.providers,archive.traces);
    check(result.at("qualified") == true && result.at("feedback_v2") == true
          && result.at("confirmed_declines") == declines
          && result.at("success_settlements") == successes
          && result.at("empty_settlements") == empties,
          "valid feedback-v2 fixture rejected");
    return result;
  };
  auto denyV2 = [&](const V2Archive& archive,const std::string& expected) {
    bool failed = false;
    std::string reason;
    try {
      checkRecords(archive.plan,archive.manifest,archive.run,
        archive.users,archive.providers,archive.traces);
    }
    catch (const std::exception& error) { failed = true; reason = error.what(); }
    check(failed,"v2 corrupt archive accepted: " + expected);
    check(reason.find(expected) != std::string::npos,
          "v2 wrong rejection boundary: " + reason + " (wanted " + expected + ")");
    ++rejected;
  };
  const TaskDescription v2Compute{1,false,false}, v2Memory{2,true,false};
  const auto xArchive = v2Build("ACK_ALL",3000,{{v2Compute,0,{
    {100000000,{a,b},a,a,"",140000000,150000000,"declined"},
    {200000000,{a,b},b,"",b,240000000,250000000,"success"}}}});
  v2Require(xArchive,1,1,0);
  const auto exhaustedArchive = v2Build("ACK_ALL",3000,{{v2Compute,0,{
    {100000000,{a,b},a,a,"",140000000,150000000,"declined"},
    {200000000,{a},"","","",0,800000000,"empty"},
    {850000000,{a},"","","",0,1450000000,"empty"}}}});
  v2Require(exhaustedArchive,1,0,2);
  auto transitionArchive = v2Build("ACK_ALL",3000,{{v2Compute,0,{
    {100000000,{a,b},a,a,"",600000000,650000000,"declined"},
    {700000000,{a,b},b,"",b,740000000,750000000,"success"}}}});
  transitionArchive.traces[0]["changes"] = Json::array({
    Json{{"offset_ms",uint64_t{0}},{"available",true}},
    Json{{"offset_ms",uint64_t{400}},{"available",false}}});
  {
    auto& selection = v2FindUser(transitionArchive.users,"ack_selection",1,1);
    selection["resource_eligible"] = uint64_t{2};
    auto& message = selection["candidates"].at(0)["message"];
    auto state = Json::parse(message.get<std::string>());
    state["compute_units"] = 8;
    message = state.dump();
    for (auto& row : transitionArchive.providers) {
      if (row.at("event") == "ack_handler" && row.at("provider") == a
          && unsignedField(row.at("state"),"observed_ns") == v2Origin + 110000000) {
        auto acknowledged = row.at("state");
        acknowledged["compute_units"] = 8;
        row["state"] = acknowledged;
      }
    }
    for (auto& row : transitionArchive.providers) row = Json::parse(row.dump());
  }
  v2Require(transitionArchive,1,1,0);
  const auto uArchive = v2Build("ACK_ALL_USER_FILTER",3000,{{v2Compute,0,{
    {100000000,{a,b},b,"",b,140000000,150000000,"success"}}}});
  v2Require(uArchive,0,1,0);
  const auto uMemory = v2Build("ACK_ALL_USER_FILTER",3000,{{{1,true,false},0,{
    {100000000,{a,b},a,"",a,140000000,150000000,"success"}}}});
  v2Require(uMemory,0,1,0);
  const auto fArchive = v2Build("FEEDBACK",3000,{{v2Compute,0,{
    {100000000,{b},b,"",b,140000000,150000000,"success"}}}});
  v2Require(fArchive,0,1,0);
  const auto emptyArchive = v2Build("ACK_ALL_USER_FILTER",3000,{{v2Compute,0,{
    {100000000,{a},"","","",0,700000000,"empty"},
    {750000000,{a,b},b,"",b,790000000,800000000,"success"}}}});
  v2Require(emptyArchive,0,1,1);
  const auto resetArchive = v2Build("ACK_ALL",5000,{
    {v2Compute,0,{
      {100000000,{a,b},a,a,"",140000000,150000000,"declined"},
      {200000000,{a,b},b,"",b,240000000,250000000,"success"}}},
    {v2Memory,4700,{
      {4800000000,{a,b},a,"",a,4840000000,4850000000,"success"}}}});
  v2Require(resetArchive,1,2,0);
  const auto lateArchive = v2Build("ACK_ALL",3000,{{v2Compute,0,{
    {100000000,{a,b},a,a,"",2000001000,2000000000,"expired",true}}}});
  v2Require(lateArchive,0,0,0);
  const auto waitArchive = v2Build("ACK_ALL_USER_FILTER",3000,{{v2Compute,0,{
    {100000000,{a,b},b,"",b,750000000,760000000,"success"}}}});
  v2Require(waitArchive,0,1,0);

  auto unresolved = [&](const V2Archive& archive) {
    auto result = archive;
    result.users.erase(std::remove_if(result.users.begin(),result.users.end(),
      [](const Json& row) {
        return row.at("event") == "attempt_response" || row.at("event") == "attempt_settled";
      }),result.users.end());
    v2EraseExecution(result.providers,"/request/1/1");
    auto& terminal = v2FindUser(result.users,"terminal",1,0);
    terminal["terminal"] = "timeout";
    terminal["terminal_ns"] = v2Origin + 2000000000ULL;
    terminal["success_attempt"] = uint64_t{0};
    terminal["success_response_ns"] = uint64_t{0};
    terminal["success_request_id"] = "";
    terminal["success_provider"] = "";
    return result;
  };
  auto missing = unresolved(uArchive);
  v2Require(missing,0,0,0);
  missing.users.erase(std::remove_if(missing.users.begin(),missing.users.end(),
    [](const Json& row) { return row.at("event") == "ack_selection"; }),missing.users.end());
  v2Require(missing,0,0,0);
  auto boundary = v2Build("ACK_ALL_USER_FILTER",3000,{{v2Compute,0,{
    {100000000,{a,b},b,"",b,2000000000,2000000000,"expired",true}}}});
  v2Require(boundary,0,0,0);
  auto duplicate = uArchive;
  duplicate.providers.push_back(duplicate.providers.back());
  check(v2Require(duplicate,0,1,0).at("successes") == 0,
        "feedback-v2 duplicate effect counted as success");
  auto segmented = uArchive;
  auto& packet = v2FindUser(segmented.users,"attempt_response",1,1).at("data_name");
  packet = ndn::Name(packet.get<std::string>()).appendVersion(1).appendSegment(0).toUri();
  v2Require(segmented,0,1,0);
  auto broken = unresolved(uArchive);
  v2FindUser(broken.users,"ack_selection",1,1)["selected"] = a;
  denyV2(broken,"feedback-v2 ACK_ALL_USER_FILTER admitted ineligible ACK");
  broken = fArchive;
  {
    auto& selection = v2FindUser(broken.users,"ack_selection",1,1);
    const auto request = selection.at("candidates").at(0).at("request_id");
    const auto state = Json{{"available",true},{"compute_units",3},
      {"memory_units",4},{"observed_ns",v2Origin + 110000000},
      {"task",taskJson(v2Compute)}};
    selection["candidates"].push_back({{"provider",a},{"authenticated",true},
      {"signer",a},{"status",true},{"message",state.dump()},
      {"request_id",request},{"service","/HELLO"}});
  }
  denyV2(broken,"feedback-v2 FEEDBACK admitted ineligible ACK");
  broken = xArchive;
  v2FindUser(broken.users,"ack_selection",1,2)["excluded"] = Json::array();
  denyV2(broken,"feedback-v2 excluded snapshot");
  broken = exhaustedArchive;
  v2FindUser(broken.users,"ack_selection",1,3)["selected"] = a;
  denyV2(broken,"feedback-v2 selection differs from arm policy");
  broken = xArchive;
  v2EraseExecution(broken.providers,"/request/1/1");
  denyV2(broken,"feedback-v2 decline without execution evidence");
  broken = xArchive;
  v2FindUser(broken.users,"attempt_submitted",1,2)["begin_ns"] = v2Origin + 145000000;
  v2FindUser(broken.users,"attempt_submitted",1,2)["deadline_ns"] = v2Origin + 745000000;
  denyV2(broken,"feedback-v2 retry timing");
  broken = xArchive;
  broken.users.push_back({{"event","attempt_settled"},{"sequence",uint64_t{1}},
    {"attempt",uint64_t{2}},{"request_id","/request/1/2"},
    {"settled_ns",v2Origin + 250000000},{"reason","success"}});
  denyV2(broken,"duplicate attempt settlement");
  broken = emptyArchive;
  {
    auto& second = v2FindUser(broken.users,"attempt_response",1,2);
    auto first = second;
    first["attempt"] = uint64_t{1};
    first["request_id"] = "/request/1/1";
    first["mono_ns"] = v2Origin + 300000000;
    first["status"] = false;
    first["error"] = "task rejected";
    broken.users.insert(broken.users.begin() + 5,first);
    for (auto& row : broken.users) row = Json::parse(row.dump());
  }
  denyV2(broken,"feedback-v2 empty settlement with response");
  broken = emptyArchive;
  broken.users.erase(std::remove_if(broken.users.begin(),broken.users.end(),
    [](const Json& row) {
      return row.contains("attempt") && unsignedField(row,"attempt") == 2;
    }),broken.users.end());
  v2EraseExecution(broken.providers,"/request/1/2");
  v2FindUser(broken.users,"terminal",1,0)["attempts"] = uint64_t{1};
  v2FindUser(broken.users,"terminal",1,0)["terminal"] = "timeout";
  v2FindUser(broken.users,"terminal",1,0)["terminal_ns"] = v2Origin + 2000000000ULL;
  denyV2(broken,"feedback-v2 missing permitted retry");
  broken = xArchive;
  {
    auto& execution = [&]() -> Json& {
      for (auto& row : broken.providers)
        if (row.at("event") == "execution" && row.contains("request_id")
            && row.at("request_id") == "/request/1/1") return row;
      throw std::runtime_error("v2 decline execution missing");
    }();
    execution["begin_ns"] = v2Origin + 110000000;
    execution["end_ns"] = v2Origin + 110000001;
  }
  denyV2(broken,"feedback-v2 execution before selection");
  broken = xArchive;
  {
    auto& execution = [&]() -> Json& {
      for (auto& row : broken.providers)
        if (row.at("event") == "execution" && row.contains("request_id")
            && row.at("request_id") == "/request/1/1") return row;
      throw std::runtime_error("v2 decline execution missing");
    }();
    execution["eligible"] = true;
  }
  denyV2(broken,"execution eligibility flag contradicts trace");
  broken = xArchive;
  {
    auto& execution = [&]() -> Json& {
      for (auto& row : broken.providers)
        if (row.at("event") == "execution" && row.contains("request_id")
            && row.at("request_id") == "/request/1/2") return row;
      throw std::runtime_error("v2 success execution missing");
    }();
    execution["end_ns"] = v2Origin + 245000000;
  }
  denyV2(broken,"feedback-v2 success response precedes business execution");
  broken = uArchive;
  for (auto& row : broken.providers)
    if (row.at("event") == "execution" && row.contains("request_id"))
      row.erase("invocation_v3");
  denyV2(broken,"feedback-v2 execution invocation view");
  broken = uArchive;
  v2FindUser(broken.users,"attempt_response",1,1)["echo_sha256"] =
    std::string(64,'0');
  denyV2(broken,"feedback-v2 response echo digest");
  broken = uArchive;
  v2FindUser(broken.users,"attempt_response",1,1)["data_name"] =
    nsf::makeResponseNameV2(ndn::Name(b),ndn::Name("/example/hello/user"),
      ndn::Name("/OTHER"),ndn::Name("/request/1/1")).toUri();
  denyV2(broken,"feedback-v2 response data/wire binding");
  broken = xArchive;
  v2FindUser(broken.users,"ack_selection",1,2)["candidates"].at(0)["request_id"] =
    "/request/1/1";
  denyV2(broken,"feedback-v2 ACK request binding");
  broken = uArchive;
  broken.manifest["post_selection_wait"] = false;
  denyV2(broken,"feedback-v2 post-selection wait");
  broken = uArchive;
  broken.manifest["retry_policy"] = "legacy";
  denyV2(broken,"feedback-v2 retry policy");
  broken = uArchive;
  broken.run["ack_all"] = false;
  denyV2(broken,"feedback-v2 arm configuration");
  broken = xArchive;
  v2FindUser(broken.users,"ack_selection",1,2)["candidates"][0]["message"] =
    v2FindUser(broken.users,"ack_selection",1,1)["candidates"][0]["message"];
  denyV2(broken,"feedback-v2 candidate time");
  broken = xArchive;
  v2FindUser(broken.users,"attempt_settled",1,1)["settled_ns"] = v2Origin + 135000000;
  denyV2(broken,"feedback-v2 response timing");
  broken = xArchive;
  v2FindUser(broken.users,"attempt_response",1,1)["provider"] = b;
  denyV2(broken,"feedback-v2 response identity");
  broken = unresolved(uMemory);
  v2FindUser(broken.users,"ack_selection",1,1)["selected"] = b;
  denyV2(broken,"feedback-v2 selection differs from arm policy");
  broken = emptyArchive;
  v2FindUser(broken.users,"attempt_settled",1,1)["settled_ns"] = v2Origin + 760000000;
  denyV2(broken,"feedback-v2 retry timing");
  broken = emptyArchive;
  broken.users.erase(std::remove_if(broken.users.begin(),broken.users.end(),[](const Json& row) {
    return row.at("event") == "ack_selection" && row.at("attempt") == 1;
  }),broken.users.end());
  denyV2(broken,"feedback-v2 missing selection");
  broken = xArchive;
  v2FindUser(broken.users,"attempt_response",1,2)["data_name"] =
    nsf::makeResponseNameV2(ndn::Name(b),ndn::Name("/example/hello/user"),
      ndn::Name("/HELLO"),ndn::Name("/request/1/1")).toUri();
  denyV2(broken,"feedback-v2 response data/wire binding");
  broken = resetArchive;
  v2FindUser(broken.users,"attempt_response",2,1)["request_id"] = "/request/1/1";
  denyV2(broken,"response request mismatch");
  broken = uArchive;
  v2FindUser(broken.users,"ack_selection",1,1)["remaining"] = uint64_t{2};
  denyV2(broken,"feedback-v2 candidate counts");
  broken = xArchive;
  v2FindUser(broken.users,"attempt_response",1,1)["error"] = "ordinary failure";
  denyV2(broken,"feedback-v2 settlement reason");

  // Spec300 window study: one per-run cell/window plus bounded lifecycle rows.
  auto windowBuild = [&](const std::string& cell,uint64_t window,
                         const std::vector<V2TaskSpec>& planned) {
    const std::string arm = cell[0] == 'F' ? "FEEDBACK" : "ACK_ALL_USER_FILTER";
    auto archive = v2Build(arm,window,planned);
    archive.manifest["schema"] = "ndnsf-feedback-window-v1";
    archive.manifest["availability_trace"] = {{"profile","window-paired"},
      {"files",Json::array()}};
    archive.run["cell"] = cell;
    archive.run["ack_ms"] = cell.compare(1,3,"250") == 0 ? uint64_t{250} : uint64_t{175};
    const uint64_t configured = archive.run.at("ack_ms").get<uint64_t>();
    for (auto& row : archive.users) {
      if (row.at("event") == "strategy") row["ack_ms"] = configured;
      if (row.at("event") != "attempt_submitted") continue;
      const auto begin = unsignedField(row,"begin_ns");
      const auto deadline = unsignedField(row,"deadline_ns");
      const auto budget = deadline > begin ? (deadline - begin) / 1000000 : 0;
      const auto ack = std::min<int>(unsignedField(row,"sequence") == 1 ? 250
        : static_cast<int>(configured),std::max<int>(1,static_cast<int>(budget)));
      row["effective_ack_ms"] = ack;
    }
    std::vector<Json> lifecycle;
    for (const auto& row : archive.users) {
      if (row.at("event") != "attempt_submitted") continue;
      const auto begin = unsignedField(row,"begin_ns");
      const auto sequence = unsignedField(row,"sequence");
      const auto number = unsignedField(row,"attempt");
      const auto request = row.at("request_id").get<std::string>();
      lifecycle.push_back({{"event","ack_lifecycle"},{"state","REQUEST_PUBLISHED"},
        {"request_id",request},{"mono_ns",begin + 5000000ULL}});
      const auto selection = std::find_if(archive.users.begin(),archive.users.end(),
        [&](const Json& candidate) {
          return candidate.at("event") == "ack_selection"
            && unsignedField(candidate,"sequence") == sequence
            && unsignedField(candidate,"attempt") == number;
        });
      if (selection == archive.users.end()) continue;
      for (size_t index = 0; index < selection->at("candidates").size(); ++index)
        lifecycle.push_back({{"event","ack_lifecycle"},{"state","ACK_MATCHED"},
          {"request_id",request},{"mono_ns",begin + 10000000ULL}});
    }
    const auto shutdown = std::find_if(archive.users.begin(),archive.users.end(),
      [](const Json& row) { return row.at("event") == "shutdown"; });
    check(shutdown != archive.users.end(),"window shutdown row missing");
    archive.users.insert(shutdown,lifecycle.begin(),lifecycle.end());
    for (auto& row : archive.users) row = Json::parse(row.dump());
    return archive;
  };
  const auto windowArchive = windowBuild("U250",5000,{
    {v2Compute,0,{{100000000,{a,b},b,"",b,140000000,150000000,"success"}}},
    {v2Memory,4700,{{4800000000,{a,b},a,"",a,4840000000,4850000000,"success"}}}});
  v2Require(windowArchive,0,2,0);
  const auto fWindow = windowBuild("F175",5000,{
    {v2Compute,0,{{100000000,{b},b,"",b,140000000,150000000,"success"}}},
    {v2Memory,4700,{{4800000000,{a,b},a,"",a,4840000000,4850000000,"success"}}}});
  v2Require(fWindow,0,2,0);
  auto wrongClosure = fWindow;
  for (auto& row : wrongClosure.users) {
    if (row.at("event") == "strategy")
      row["close_on_best"] = true;
  }
  denyV2(wrongClosure, "best closure strategy");
  wrongClosure.run["cell"] = "F250best";
  wrongClosure.run["ack_ms"] = uint64_t{250};
  denyV2(wrongClosure, "best closure profile");

  // Spec301 coverage fixture: a complete 13-task window-crossing run with the
  // same traces and ACK-preparation schedule as the MiniNDN comparison.  The
  // coverage negatives depend on a fixture that passes the crossing checks.
  auto crossingBuild = [&]() {
    constexpr uint64_t window = 60000;
    constexpr uint64_t period = 4700;
    constexpr uint64_t seed = 30400;
    constexpr size_t taskCount = 13;
    constexpr uint64_t delays[] = {0, 0, 165, 165, 230, 230};
    V2Archive archive;
    Json planTasks = Json::array();
    for (size_t index = 0; index < taskCount; ++index)
      planTasks.push_back({{"task",uint64_t{index + 1}},
        {"arrival_ms",uint64_t{index * period}},{"class","compute"}});
    archive.plan = {{"version",uint64_t{1}},{"window_ms",window},
      {"period_ms",period},{"tasks",planTasks}};
    archive.manifest = {
      {"schema","ndnsf-feedback-window-v1"},{"seed",seed},
      {"window_ms",window},{"period_ms",period},{"dwell_ms",uint64_t{0}},
      {"force_unavailable",false},{"condition","task-busy"},
      {"recovery_condition","prepared"},
      {"retry_policy","exclude-confirmed-decline-v1"},
      {"post_selection_wait",true},
      {"clock_anchor",{{"mono_ns",uint64_t{0}},
                       {"wall_ns",uint64_t{1000000000000ULL}}}},
      {"availability_trace",{{"profile","window-crossing"},
                             {"files",Json::array()}}}};
    archive.run = {{"id","crossing-fixture"},{"arm","FEEDBACK"},
      {"session","crossing-session"},{"origin_ns",v2Origin},{"user_exit",0},
      {"ack_all",false},{"filter_resources",true},{"exclude_declined",true},
      {"cell","F250best"},{"ack_ms",uint64_t{250}}};
    for (size_t actor = 0; actor < 2; ++actor) {
      bool previous = true;
      Json changes = Json::array({Json{{"offset_ms",uint64_t{0}},{"available",true}}});
      for (size_t index = 1; index < taskCount; ++index) {
        const bool full = actor == ((index - 1 + (seed - 30400)) % 2);
        if (full != previous) {
          changes.push_back({{"offset_ms",uint64_t{index * period - 1000}},
                             {"available",full}});
          previous = full;
        }
      }
      archive.traces.push_back({{"version",uint64_t{1}},
        {"producer",actor == 0 ? a : b},{"window_ms",window},{"tail","hold"},
        {"changes",changes}});
    }
    auto stateFor = [&](const std::string& name,const TaskDescription& task,
                        uint64_t observed) {
      const bool isB = name == b;
      bool full = true;
      if (task.id > 1)
        full = ((task.id - 2 + (seed - 30400)) % 2) == (isB ? 1U : 0U);
      Json state{{"available",true},{"observed_ns",observed},
                 {"task",taskJson(task)}};
      if (full) {
        state["compute_units"] = isB ? 4 : 8;
        state["memory_units"] = isB ? 8 : 4;
      }
      else {
        state["compute_units"] = 3;
        state["memory_units"] = 3;
      }
      return state;
    };
    auto executionFor = [&](const std::string& name,const TaskDescription& task,
                            const std::string& request,uint64_t begin,uint64_t end,
                            bool warmup) {
      return Json{{"event","execution"},{"provider",name},{"request_id",request},
        {"registration_generation",uint64_t{1}},
        {"request_mode",uint64_t{warmup ? nsf::tlv::TargetedBootstrapRequest
                                        : nsf::tlv::NormalRequest}},
        {"invocation_v3",true},{"command",taskInput(task)},{"task",taskJson(task)},
        {"eligible",true},{"payload_valid",true},{"available",true},
        {"compute_units",name == a ? 8 : 4},
        {"memory_units",name == a ? 4 : 8},
        {"begin_ns",begin},{"end_ns",end}};
    };
    std::vector<Json> users, providers;
    users.push_back({{"event","strategy"},{"mode","SOLICIT"},
      {"participation_study",true},{"filter_resources",true},
      {"exclude_declined",true},
      {"retry_policy","exclude-confirmed-decline-v1"},
      {"attempt_ms",uint64_t{600}},{"ack_ms",uint64_t{250}},
      {"max_attempts",uint64_t{3}},{"close_on_best",true},
      {"mono_ns",v2Origin - 500}});
    providers.push_back(executionFor(a,{1,false,true},"/warm/1",
      v2Origin - 300000000,v2Origin - 299000000,true));
    providers.push_back(executionFor(b,{2,false,true},"/warm/2",
      v2Origin - 300000000,v2Origin - 299000000,true));
    for (size_t index = 0; index < 2; ++index) {
      const auto name = index == 0 ? a : b;
      Json binding{{"targeted.providerBootEpoch",index == 0 ? "123" : "456"},
        {"targeted.registrationGeneration","1"},
        {"targeted.expiresAtMs","1040000"},
        {"targeted.batchCount",uint64_t{1}}};
      users.push_back({{"event","warmup_response"},{"provider",name},
        {"mono_ns",v2Origin - 200000000},{"response_binding",binding}});
      providers.push_back({{"event","recovery_prepared"},{"provider",name},
        {"boot_epoch",index == 0 ? "123" : "456"},{"condition","prepared"},
        {"before_generation",uint64_t{1}},{"after_generation",uint64_t{1}},
        {"mono_ns",v2Origin - 100000000}});
    }
    users.push_back({{"event","window"},{"t0_ns",v2Origin},
      {"t1_ns",v2Origin + window * 1000000},{"period_ms",period}});
    for (size_t index = 0; index < taskCount; ++index) {
      const uint64_t id = index + 1;
      const TaskDescription description{id,false,false};
      const uint64_t arrival = v2Origin + index * period * 1000000ULL;
      const uint64_t delay = id == 1
        ? 0 : delays[((seed - 30400) + id - 2) % 6];
      const bool bFull = id > 1 && id % 2 == 1;
      const bool aFull = id == 1 || !bFull;
      // Tasks 7 and 13 are B-only visits whose 230 ms ACK preparation delay
      // pushes the offer past the 250 ms ACK window; all three attempts settle
      // empty exactly like the recorded MiniNDN run.
      const bool exhausted = id == 7 || id == 13;
      const size_t attempts = exhausted ? 3 : 1;
      const std::string selected = aFull ? a : b;
      users.push_back({{"event","arrival"},{"sequence",id},
        {"planned_ns",arrival},{"dispatch_ns",arrival},
        {"task",taskJson(description)}});
      uint64_t begin = arrival + 400000ULL;
      std::string lastRequest;
      uint64_t lastSettled = 0, lastResponse = 0;
      for (size_t number = 1; number <= attempts; ++number) {
        const uint64_t localDeadline = begin + 600000000ULL;
        const uint64_t observed = begin + (exhausted ? 22000000ULL : 24000000ULL);
        const std::string request = "/request/" + std::to_string(id) + "/"
          + std::to_string(number);
        lastRequest = request;
        users.push_back({{"event","attempt_submitted"},{"sequence",id},
          {"attempt",uint64_t{number}},{"request_id",request},{"target",""},
          {"begin_ns",begin},{"deadline_ns",localDeadline},
          {"effective_ack_ms",uint64_t{250}}});
        Json candidates = Json::array();
        uint64_t decision = begin + 250000000ULL;
        if (!exhausted && id == 1)
          decision = begin + 114000000ULL;
        else if (!exhausted && aFull)
          decision = begin + 47000000ULL;
        std::vector<uint64_t> matchedAt;
        for (const auto& name : {a,b}) {
          const bool positive = id == 1 || (name == a) == aFull;
          const auto state = stateFor(name,description,observed);
          const bool isB = name == b;
          if (positive && !exhausted)
            candidates.push_back({{"provider",name},{"authenticated",true},
              {"signer",name},{"status",true},{"message",state.dump()},
              {"request_id",request},{"service","/HELLO"}});
          Json ack{{"event","ack_handler"},{"provider",name},{"state",state},
            {"decision_status",positive},{"ack_all",false},
            {"invocation_v3",true},{"mono_ns",observed}};
          if (isB) {
            ack["delay_ms"] = delay;
            ack["ready_ns"] = observed + delay * 1000000ULL;
          }
          providers.push_back(ack);
          if (positive && !exhausted)
            matchedAt.push_back(isB ? observed + (delay ? delay * 1000000ULL
                                                       : 0ULL) + 4000000ULL
                                    : begin + 10000000ULL);
        }
        const bool closed = !exhausted && id > 1 && aFull;
        users.push_back({{"event","ack_selection"},{"sequence",id},
          {"attempt",uint64_t{number}},{"candidates",candidates},
          {"selected",exhausted ? "" : selected},{"filter_resources",true},
          {"exclude_declined",true},{"excluded",Json::array()},
          {"candidate_count",candidates.size()},
          {"resource_eligible",candidates.size()},
          {"excluded_count",uint64_t{0}},{"remaining",candidates.size()},
          {"coverage_calls",id > 1 && !candidates.empty() ? uint64_t{1}
                                                          : uint64_t{0}},
          {"coverage_closed",closed},
          {"mono_ns",decision}});
        users.push_back({{"event","ack_lifecycle"},{"state","REQUEST_PUBLISHED"},
          {"request_id",request},{"mono_ns",begin + 5000000ULL}});
        for (size_t candidate = 0; candidate < candidates.size(); ++candidate)
          users.push_back({{"event","ack_lifecycle"},{"state","ACK_MATCHED"},
            {"request_id",request},
            {"mono_ns",matchedAt.at(candidate) < decision
              ? matchedAt.at(candidate) : decision - 1000000ULL}});
        if (exhausted) {
          const uint64_t settledNs = begin + 600000000ULL;
          users.push_back({{"event","attempt_settled"},{"sequence",id},
            {"attempt",uint64_t{number}},{"request_id",request},
            {"settled_ns",settledNs},{"reason","empty"}});
          lastSettled = settledNs;
          begin = settledNs + 100000ULL;
          continue;
        }
        const uint64_t executionBegin = decision + 2000000ULL;
        const uint64_t executionEnd = executionBegin + 5000000ULL;
        const uint64_t responseNs = executionEnd + 2000000ULL;
        const uint64_t settledNs = responseNs + 2000000ULL;
        providers.push_back(executionFor(selected,description,request,
          executionBegin,executionEnd,false));
        Json binding{{"targeted.providerBootEpoch",nullptr},
          {"targeted.registrationGeneration",nullptr},
          {"targeted.expiresAtMs",nullptr},{"targeted.batchCount",uint64_t{0}}};
        users.push_back({{"event","attempt_response"},{"sequence",id},
          {"attempt",uint64_t{number}},{"provider",selected},{"status",true},
          {"request_id",request},{"identity_verified",true},
          {"echo_verified",true},{"late",false},{"error",""},
          {"data_name",nsf::makeResponseNameV2(ndn::Name(selected),
            ndn::Name("/example/hello/user"),ndn::Name("/HELLO"),
            ndn::Name(request)).toUri()},
          {"wire_digest","sha256:" + sha256Hex(request + ":wire")},
          {"echo_sha256",sha256Hex(taskInput(description))},
          {"mono_ns",responseNs},{"response_binding",binding}});
        users.push_back({{"event","attempt_settled"},{"sequence",id},
          {"attempt",uint64_t{number}},{"request_id",request},
          {"settled_ns",settledNs},{"reason","success"}});
        lastSettled = settledNs;
        lastResponse = responseNs;
      }
      users.push_back({{"event","terminal"},{"sequence",id},
        {"command",taskInput(description)},{"begin_ns",arrival},
        {"deadline_ns",arrival + 2000000000ULL},
        {"terminal_ns",lastSettled + 10000000ULL},
        {"terminal",exhausted ? "attempts_exhausted" : "success"},
        {"attempts",uint64_t{attempts}},
        {"success_attempt",exhausted ? uint64_t{0} : uint64_t{1}},
        {"success_provider",exhausted ? "" : selected},
        {"success_request_id",exhausted ? "" : lastRequest},
        {"success_response_ns",exhausted ? uint64_t{0} : lastResponse}});
    }
    users.push_back({{"event","cohort_closed"},{"tasks",taskCount},
      {"mono_ns",v2Origin + window * 1000000 + 10000000ULL}});
    users.push_back({{"event","shutdown"},{"started",true},{"invalid",0},
      {"tasks",taskCount},{"terminals",taskCount},{"planned_tasks",taskCount}});
    for (auto& row : users) row = Json::parse(row.dump());
    for (auto& row : providers) row = Json::parse(row.dump());
    archive.users = std::move(users);
    archive.providers = std::move(providers);
    return archive;
  };
  auto bestWindow = crossingBuild();
  check(v2Require(bestWindow, 0, 11, 6).at("early_coverage_closures") == 6,
        "best closure trigger count");
  auto missingClosure = bestWindow;
  for (auto& row : missingClosure.users)
    if (row.at("event") == "ack_selection") row["coverage_closed"] = false;
  denyV2(missingClosure, "best closure never triggered");
  auto missingHook = bestWindow;
  v2FindUser(missingHook.users, "ack_selection", 2, 1)["coverage_calls"] = uint64_t{0};
  denyV2(missingHook, "best closure hook missing for received offers");
  auto missingObservation = bestWindow;
  v2FindUser(missingObservation.users, "ack_selection", 2, 1)
    .erase("coverage_closed");
  denyV2(missingObservation, "best closure observation");
  // A recorded early closure whose selection actually happened at the full
  // window must be rejected: moving task 2's decision (and only the records
  // that depend on it) past 250 ms leaves every other check intact.
  auto lateClosure = bestWindow;
  {
    const uint64_t shift = 210000000ULL;
    auto& selection = v2FindUser(lateClosure.users, "ack_selection", 2, 1);
    selection["mono_ns"] = selection["mono_ns"].get<uint64_t>() + shift;
    auto& response = v2FindUser(lateClosure.users, "attempt_response", 2, 1);
    response["mono_ns"] = response["mono_ns"].get<uint64_t>() + shift;
    auto& settled = v2FindUser(lateClosure.users, "attempt_settled", 2, 1);
    settled["settled_ns"] = settled["settled_ns"].get<uint64_t>() + shift;
    auto& terminal = v2FindUser(lateClosure.users, "terminal", 2, 0);
    terminal["terminal_ns"] = terminal["terminal_ns"].get<uint64_t>() + shift;
    terminal["success_response_ns"] =
      terminal["success_response_ns"].get<uint64_t>() + shift;
    for (auto& row : lateClosure.providers)
      if (row.at("event") == "execution" && row.at("request_id") == "/request/2/1") {
        row["begin_ns"] = row["begin_ns"].get<uint64_t>() + shift;
        row["end_ns"] = row["end_ns"].get<uint64_t>() + shift;
      }
    for (auto& row : lateClosure.users)
      if (row.at("event") == "ack_lifecycle" && row.at("state") == "ACK_MATCHED"
          && row.at("request_id") == "/request/2/1")
        row["mono_ns"] = row["mono_ns"].get<uint64_t>() + shift;
  }
  denyV2(lateClosure, "best closure did not shorten collection");
  auto delayed = unresolved(windowBuild("U175",3000,{{v2Compute,0,{
    {100000000,{a,b},b,"",b,140000000,150000000,"success"}}}}));
  v2FindUser(delayed.users,"ack_selection",1,1)["mono_ns"] = v2Origin + 2000000000ULL;
  v2Require(delayed,0,0,0);
  delayed.users.erase(std::remove_if(delayed.users.begin(),delayed.users.end(),
    [](const Json& row) { return row.at("event") == "ack_selection"; }),delayed.users.end());
  v2Require(delayed,0,0,0);
  const auto clipped = windowBuild("U175",3000,{{v2Compute,0,{
    {100000000,{a},"","","",0,700000000,"empty"},
    {1850000000,{a,b},b,"",b,1890000000,1900000000,"success"}}}});
  v2Require(clipped,0,1,1);
  auto brokenWindow = clipped;
  auto& retry = v2FindUser(brokenWindow.users,"attempt_submitted",1,2);
  check(retry.at("effective_ack_ms") == 150, "window budget clipping");
  retry["effective_ack_ms"] = uint64_t{175};
  denyV2(brokenWindow,"feedback-window effective ACK");
  brokenWindow = windowArchive;
  brokenWindow.users.erase(std::remove_if(brokenWindow.users.begin(),brokenWindow.users.end(),
    [](const Json& row) {
      return row.at("event") == "ack_lifecycle" && row.at("state") == "ACK_MATCHED"
        && row.at("request_id") == "/request/1/1";
    }),brokenWindow.users.end());
  denyV2(brokenWindow,"feedback-window lifecycle match count");
  brokenWindow = windowArchive;
  for (auto& row : brokenWindow.users)
    if (row.at("event") == "ack_lifecycle") row["request_id"] = "/unknown";
  denyV2(brokenWindow,"feedback-window lifecycle request identity");
  brokenWindow = windowArchive;
  {
    auto& publish = [&]() -> Json& {
      for (auto& row : brokenWindow.users)
        if (row.at("event") == "ack_lifecycle"
            && row.at("state") == "REQUEST_PUBLISHED"
            && row.at("request_id") == "/request/1/1") return row;
      throw std::runtime_error("window publish row missing");
    }();
    publish["mono_ns"] = v2Origin + 121000000ULL;
  }
  denyV2(brokenWindow,"feedback-window lifecycle timing");
  brokenWindow = windowArchive;
  for (auto& row : brokenWindow.users)
    if (row.at("event") == "attempt_submitted" && row.at("sequence") == 1
        && row.at("attempt") == 1) row["effective_ack_ms"] = 175;
  denyV2(brokenWindow,"feedback-window effective ACK");
  brokenWindow = windowArchive;
  brokenWindow.run["cell"] = "U175";
  denyV2(brokenWindow,"feedback-window cell window");
  brokenWindow = windowArchive;
  brokenWindow.manifest["ack_ms"] = 250;
  denyV2(brokenWindow,"feedback-window manifest ack_ms");
  brokenWindow = windowArchive;
  brokenWindow.manifest["availability_trace"]["profile"] = "slow";
  denyV2(brokenWindow,"feedback-window availability profile");
  brokenWindow = windowArchive;
  {
    const auto duplicate = std::find_if(brokenWindow.users.begin(),brokenWindow.users.end(),
      [](const Json& row) {
        return row.at("event") == "ack_lifecycle"
          && row.at("state") == "REQUEST_PUBLISHED"
          && row.at("request_id") == "/request/1/1";
      });
    check(duplicate != brokenWindow.users.end(),"window publish row missing");
    brokenWindow.users.insert(duplicate + 1,*duplicate);
  }
  denyV2(brokenWindow,"feedback-window duplicate publish");
  // Reserved last attempt: two consecutive known empty settlements postpone
  // attempt three by half of the remaining task hold, never sooner.
  auto withReserve = [&](V2Archive archive) {
    archive.manifest["retry_policy"] = "reserve-last-empty-v1";
    for (auto& row : archive.users)
      if (row.at("event") == "strategy")
        row["retry_policy"] = "reserve-last-empty-v1";
    return archive;
  };
  const auto reserveArchive = withReserve(windowBuild("U250",3000,{{v2Compute,0,{
    {100000000,{a},"","","",0,700000000,"empty"},
    {700000000,{a},"","","",0,1300000000,"empty"},
    {1650000000,{a,b},b,"",b,1690000000,1700000000,"success"}}}}));
  v2Require(reserveArchive,0,1,2);
  auto prematureEmpty = reserveArchive;
  v2FindUser(prematureEmpty.users, "attempt_settled", 1, 2)["settled_ns"] =
    v2Origin + 1299999999ULL;
  denyV2(prematureEmpty, "feedback-v2 premature empty settlement");
  auto earlyReserve = reserveArchive;
  {
    auto& retry = v2FindUser(earlyReserve.users,"attempt_submitted",1,3);
    retry["begin_ns"] = v2Origin + 1500000000ULL;
    retry["deadline_ns"] = v2Origin + 2000000000ULL;
  }
  denyV2(earlyReserve,"feedback-v2 reserved retry wait");
  auto immediateReserve = reserveArchive;
  {
    auto& retry = v2FindUser(immediateReserve.users,"attempt_submitted",1,3);
    retry["begin_ns"] = v2Origin + 1300000000ULL;
    retry["deadline_ns"] = v2Origin + 1900000000ULL;
  }
  denyV2(immediateReserve,"feedback-v2 reserved retry wait");
  auto mislabelledReserve = reserveArchive;
  for (auto& row : mislabelledReserve.users)
    if (row.at("event") == "strategy")
      row["retry_policy"] = "exclude-confirmed-decline-v1";
  denyV2(mislabelledReserve,"feedback-v2 startup strategy");
  auto wrongSchemaReserve = xArchive;
  wrongSchemaReserve.manifest["retry_policy"] = "reserve-last-empty-v1";
  for (auto& row : wrongSchemaReserve.users)
    if (row.at("event") == "strategy")
      row["retry_policy"] = "reserve-last-empty-v1";
  denyV2(wrongSchemaReserve,"feedback-v2 retry policy");
  // A selected provider with no settlement yet cannot be replaced early.
  auto unknownRetry = windowBuild("U250",3000,{{v2Compute,0,{
    {100000000,{a,b},b,"","",0,700000000,""},
    {750000000,{a,b},b,"",b,790000000,800000000,"success"}}}});
  unknownRetry.users.erase(std::remove_if(unknownRetry.users.begin(),
    unknownRetry.users.end(),[](const Json& row) {
      return row.at("event") == "attempt_settled"
        && unsignedField(row,"sequence") == 1
        && unsignedField(row,"attempt") == 1;
    }),unknownRetry.users.end());
  denyV2(unknownRetry,"feedback-v2 missing settlement");
  denyV2(withReserve(unknownRetry), "feedback-v2 missing settlement");
  return rejected;
}

Json
checkNscRecords(const Json& plan, const Json& manifest, const Json& run,
                const std::filesystem::path& directory,
                const std::vector<Json>& traces)
{
  const auto tasks = decodeTaskPlan(plan, unsignedField(manifest,"window_ms"),
                                   unsignedField(manifest,"period_ms"));
  const auto origin = unsignedField(run,"origin_ns");
  const auto end = origin + unsignedField(manifest,"window_ms") * 1000000;
  const auto id = run.at("id").get<std::string>();
  const bool taskBusy = manifest.at("condition") == "task-busy";
  auto constrained = [&](int index, uint64_t time) {
    if (!taskBusy || time < origin) return false;
    check(traces.size() == 2, "task-busy NSC trace missing");
    bool full = false;
    for (const auto& change : traces.at(index).at("changes")) {
      if (unsignedField(change, "offset_ms") * 1000000 > time - origin) break;
      full = change.at("available").get<bool>();
    }
    return !full;
  };
  const auto users = readRecords(directory / (id + "-user.jsonl"));
  std::map<uint64_t,Json> terminals;
  size_t ready = 0, shutdown = 0, busy = 0;
  for (const auto& row : users) {
    const auto event = row.at("event").get<std::string>();
    if (event == "ready") {
      ++ready;
      check(unsignedField(row,"t0_ns") == origin
            && unsignedField(row,"t1_ns") == end
            && unsignedField(row,"ready_ns") < origin, "NSC window mismatch");
    }
    else if (event == "shutdown") ++shutdown;
    else if (event == "busy_reject") {
      ++busy;
      check(unsignedField(row,"task") > 0
            && unsignedField(row,"task") <= tasks.size()
            && (row.at("provider") == "/muas/drone1"
                || row.at("provider") == "/muas/drone2"), "NSC busy identity");
    }
    else if (event == "terminal") {
      const auto description = decodeTaskInput(row.at("command").get<std::string>());
      check(!description.warmup && description.id > 0 && description.id <= tasks.size()
            && taskJson(description) == taskJson(tasks.at(description.id - 1).description)
            && terminals.emplace(description.id,row).second, "NSC terminal task identity");
    }
  }
  check(ready == 1 && shutdown == 1 && terminals.size() == tasks.size(),
        "NSC incomplete task cohort");
  std::map<uint64_t,std::vector<Json>> executions;
  size_t providerReady = 0, providerShutdown = 0, providerBusy = 0;
  for (const auto& node : {"drone1","drone2"}) {
    const auto expected = std::string("/muas/") + node;
    for (const auto& row : readRecords(directory / (id + "-" + node + ".jsonl"))) {
      const auto event = row.at("event").get<std::string>();
      if (event == "ready") {
        ++providerReady;
        check(row.at("provider") == expected, "NSC ready Producer mismatch");
      }
      else if (event == "shutdown") {
        ++providerShutdown;
        check(row.at("provider") == expected, "NSC shutdown Producer mismatch");
      }
      else if (event == "busy_reject") {
        ++providerBusy;
        check(row.at("provider") == expected
              && unsignedField(row,"mono_ns") >= origin,
              "NSC busy Producer mismatch");
      }
      else if (event == "task_busy_reject") {
        ++providerBusy;
        const auto task = decodeTaskInput(row.at("command").get<std::string>());
        const int index = expected == "/muas/drone1" ? 0 : 1;
        check(taskBusy && !task.warmup && row.at("provider") == expected
              && constrained(index, unsignedField(row,"mono_ns"))
              && task.memory == (index == 1),
              "NSC task-specific busy truth mismatch");
      }
      else if (event == "execution") {
        const auto description = decodeTaskInput(row.at("command").get<std::string>());
        const int index = expected == "/muas/drone1" ? 0 : 1;
        check(!description.warmup && description.id > 0 && description.id <= tasks.size()
              && taskJson(description) == taskJson(tasks.at(description.id - 1).description)
              && row.at("provider") == expected && row.at("payload_valid") == true
              && !(constrained(index, unsignedField(row,"begin_ns"))
                   && description.memory == (index == 1))
              && unsignedField(row,"begin_ns") >= origin
                + tasks.at(description.id - 1).arrivalMs * 1000000
              && unsignedField(row,"end_ns") >= unsignedField(row,"begin_ns"),
              "NSC unbound execution");
        executions[description.id].push_back(row);
      }
    }
  }
  check(providerReady == 2 && providerShutdown == 2
        && providerBusy >= busy, "NSC Provider lifecycle/busy records");
  size_t successes = 0, clientSuccesses = 0, duplicateExecutions = 0, lateExecutions = 0;
  std::vector<uint64_t> incorrectTasks;
  for (const auto& task : tasks) {
    const auto id = task.description.id;
    const auto& row = terminals.at(id);
    const auto planned = origin + task.arrivalMs * 1000000;
    const auto deadline = planned + 2000000000ULL;
    const auto completed = unsignedField(row,"terminal_ns");
    check(row.at("measured") == true && row.at("planned_ns") == planned
          && row.at("deadline_ns") == deadline && row.at("command") == taskInput(task.description)
          && unsignedField(row,"begin_ns") >= planned
          && completed >= unsignedField(row,"begin_ns")
          && (row.at("target") == "/muas/drone1" || row.at("target") == "/muas/drone2"),
          "NSC planned task/deadline mismatch");
    const auto status = row.at("terminal").get<std::string>();
    check(status == "success" || status == "timeout" || status == "response_error",
          "NSC invalid terminal state");
    const auto found = executions.find(id);
    const auto count = found == executions.end() ? 0 : found->second.size();
    duplicateExecutions += count > 1 ? count - 1 : 0;
    if (found != executions.end()) {
      for (const auto& execution : found->second)
        if (unsignedField(execution,"end_ns") >= deadline) ++lateExecutions;
    }
    if (count > 1 || (found != executions.end() && std::any_of(
        found->second.begin(),found->second.end(),[&](const Json& execution) {
          return unsignedField(execution,"end_ns") >= deadline;
        }))) incorrectTasks.push_back(id);
    if (status == "success") {
      ++clientSuccesses;
      check(row.at("payload_verified") == true && completed < deadline
            && found != executions.end()
            && std::any_of(found->second.begin(),found->second.end(),[&](const Json& execution) {
              return execution.at("provider") == row.at("target")
                  && unsignedField(execution,"end_ns") <= completed;
            }), "NSC success without bound execution");
      if (count == 1 && unsignedField(found->second.front(),"end_ns") < deadline)
        ++successes;
    }
    else {
      check(row.at("payload_verified") == false
            && (status != "timeout" || completed >= deadline),
            "NSC invalid failed terminal");
    }
  }
  size_t executionCount = 0;
  for (const auto& pair : executions) executionCount += pair.second.size();
  return {{"event","spec206_nsc_oracle_complete"},{"qualified",true},
          {"run_id",run.at("id")},{"tasks",tasks.size()},{"successes",successes},
          {"client_successes",clientSuccesses},{"duplicate_executions",duplicateExecutions},
          {"late_executions",lateExecutions},{"incorrect_tasks",incorrectTasks},
          {"executions",executionCount},{"busy_rejects",busy}};
}

Json
checkArchive(const std::string& manifestPath, const std::string& runId)
{
  const std::filesystem::path path(manifestPath);
  const auto directory = path.parent_path();
  std::ifstream manifestFile(path), planFile(directory / "task-plan.json");
  check(static_cast<bool>(manifestFile) && static_cast<bool>(planFile),"missing archive inputs");
  check(std::filesystem::file_size(path) <= 16 * 1024 * 1024
        && std::filesystem::file_size(directory / "task-plan.json") <= 131072,"archive metadata bounds");
  const std::string planText((std::istreambuf_iterator<char>(planFile)),{});
  const auto manifest = Json::parse(manifestFile), plan = Json::parse(planText);
  const auto archiveSchema = manifest.at("schema").get<std::string>();
  const bool feedbackWindow = archiveSchema == "ndnsf-feedback-window-v1";
  const bool feedbackV2 = archiveSchema == "ndnsf-feedback-ablation-v2" || feedbackWindow;
  check(archiveSchema == "ndnsf-dynamic205-v2"
        || archiveSchema == "ndnsf-dynamic205-e2-v1"
        || archiveSchema == "ndnsf-dynamic205-e3-v1"
        || archiveSchema == "ndnsf-spec206-comparison-v1"
        || archiveSchema == "ndnsf-spec207-coarse-v1"
        || archiveSchema == "ndnsf-feedback-ablation-v1"
        || feedbackV2, "wrong archive schema");
  if (feedbackV2) {
    const auto retryPolicy = manifest.value("retry_policy", std::string{});
    check(retryPolicy == "exclude-confirmed-decline-v1"
          || (feedbackWindow && retryPolicy == "reserve-last-empty-v1"),
          "feedback-v2 archive retry policy");
    check(manifest.contains("post_selection_wait")
          && manifest.at("post_selection_wait") == true,
          "feedback-v2 archive post-selection wait");
    check(manifest.at("condition") == "task-busy", "feedback-v2 archive condition");
  }
  if (feedbackWindow) {
    check(unsignedField(manifest,"window_ms") == 60000
          && unsignedField(manifest,"period_ms") == 4700, "feedback-window schedule");
    check(manifest.at("recovery_condition") == "prepared",
          "feedback-window archive recovery condition");
  }
  const bool equalAttempts = manifest.value("equal_attempts", false);
  if (equalAttempts) {
    check(archiveSchema == "ndnsf-spec206-comparison-v1"
          && manifest.at("condition") == "offline"
          && unsignedField(manifest,"max_attempts") == 2
          && manifest.at("availability_trace").at("profile") == "fast"
          && unsignedField(manifest,"window_ms") == 60000
          && unsignedField(manifest,"period_ms") == 4700
          && manifest.at("handler_ms") == 5
          && manifest.at("attempt_ms") == 600
          && manifest.at("baseline_attempt_ms") == 600,
          "equal-attempts archive control");
    check(manifest.at("arm_order").is_array() && manifest.at("arm_order").size() == 3
          && manifest.at("runs").size() == 3,
          "equal-attempts archive requires the full three-arm block");
  }
  else check(!manifest.contains("max_attempts")
             || unsignedField(manifest,"max_attempts") == 3,
             "unexpected attempt limit without explicit opt-in");
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(planText.data()),planText.size(),digest);
  std::ostringstream hash;
  for (auto value : digest) hash << std::hex << std::setw(2) << std::setfill('0') << unsigned(value);
  check(manifest.at("task_plan").at("file") == "task-plan.json"
        && manifest.at("task_plan").at("sha256") == hash.str(),"task plan hash mismatch");
  std::vector<Json> runs;
  for (const auto& run : manifest.at("runs")) if (run.at("id") == runId) runs.push_back(run);
  check(runs.size() == 1 && !runId.empty()
        && runId.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_")
        == std::string::npos,"missing/ambiguous run identity");
  auto providers = readRecords(directory / (runId + "-drone1.jsonl"));
  const auto second = readRecords(directory / (runId + "-drone2.jsonl"));
  providers.insert(providers.end(),second.begin(),second.end());
  std::vector<Json> traces;
  const bool comparison = archiveSchema == "ndnsf-spec206-comparison-v1"
    || archiveSchema == "ndnsf-spec207-coarse-v1"
    || archiveSchema == "ndnsf-feedback-ablation-v1" || feedbackV2;
  if (comparison) {
    check(manifest.at("condition") == "offline" || manifest.at("condition") == "busy"
          || manifest.at("condition") == "stable"
          || manifest.at("condition") == "task-busy", "invalid comparison condition");
    check(runs.front().at("arm") == "SOLICIT" || runs.front().at("arm") == "NSC"
          || runs.front().at("arm") == "FEEDBACK" || runs.front().at("arm") == "ACK_ALL"
          || (feedbackV2 && runs.front().at("arm") == "ACK_ALL_USER_FILTER")
          || (archiveSchema == "ndnsf-spec207-coarse-v1"
              && runs.front().at("arm") == "ADS_COARSE"),
          "native comparison arm mismatch");
    if (feedbackV2) {
      check(runs.front().at("user_exit") == 0, "feedback-v2 User exit");
      check(runs.front().at("arm") == "FEEDBACK"
            || runs.front().at("arm") == "ACK_ALL_USER_FILTER"
            || (!feedbackWindow && runs.front().at("arm") == "ACK_ALL"),
            "feedback-v2 archive arm");
    }
    const auto& capture = manifest.at("capture").at(runId + "-relay-any");
    check(capture.at("interface") == "any" && capture.at("exit") == 0
          && capture.at("drops") == 0
          && unsignedField(capture,"started_ns") < unsignedField(runs.front(),"origin_ns")
          && unsignedField(capture,"stopped_ns") >= unsignedField(runs.front(),"origin_ns")
            + unsignedField(manifest,"window_ms") * 1000000
          && capture.at("pcap") == runId + "-relay-any.pcap"
          && std::filesystem::file_size(directory / (runId + "-relay-any.pcap")) > 24,
          "comparison capture boundary");
  }
  if (manifest.at("schema") == "ndnsf-dynamic205-e3-v1" || comparison) {
    const auto& reference = manifest.at("availability_trace");
    check(reference.is_object() && reference.size() == 2
          && (reference.at("profile") == "stable" || reference.at("profile") == "slow"
              || reference.at("profile") == "fast"
              || (feedbackWindow && (reference.at("profile") == "window-paired"
                                     || reference.at("profile") == "window-crossing"
                                     || reference.at("profile") == "shortage")))
          && reference.at("files").is_array() && reference.at("files").size() == 2,
          "archive trace references");
    for (size_t index = 0; index < 2; ++index) {
      const auto& entry = reference.at("files").at(index);
      const auto filename = "availability-" + std::to_string(index) + ".json";
      check(entry.is_object() && entry.size() == 3 && entry.at("file") == filename,
            "archive trace filename");
      const auto tracePath = directory / filename;
      check(std::filesystem::file_size(tracePath) <= 65536, "archive trace size");
      std::ifstream input(tracePath);
      check(static_cast<bool>(input), "archive trace missing");
      const std::string bytes((std::istreambuf_iterator<char>(input)), {});
      SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest);
      std::ostringstream traceHash;
      for (auto value : digest)
        traceHash << std::hex << std::setw(2) << std::setfill('0') << unsigned(value);
      check(entry.at("sha256") == traceHash.str(), "archive trace hash mismatch");
      std::map<int, std::set<std::string>> objectKeys;
      const auto trace = Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json& value) {
        check(depth <= 8, "archive trace nesting");
        if (event == Json::parse_event_t::object_start) objectKeys[depth + 1].clear();
        if (event == Json::parse_event_t::key)
          check(objectKeys[depth].insert(value.get<std::string>()).second,
                "archive duplicate trace key");
        if (event == Json::parse_event_t::object_end) objectKeys.erase(depth + 1);
        return true;
      });
      check(entry.at("producer") == trace.at("producer"), "archive trace reference Producer");
      traces.push_back(trace);
    }
  }
  if (comparison && manifest.at("condition") == "offline") {
    const auto linkRows = readRecords(directory / (runId + "-link-state.jsonl"));
    size_t expected = 0;
    for (size_t index = 0; index < traces.size(); ++index) {
      const auto name = index == 0 ? "drone1" : "drone2";
      for (const auto& change : traces[index].at("changes")) {
        const auto offset = unsignedField(change,"offset_ms");
        const auto found = std::find_if(linkRows.begin(),linkRows.end(),[&](const Json& row) {
          return row.at("node") == name && unsignedField(row,"offset_ms") == offset;
        });
        check(found != linkRows.end()
              && found->at("mechanism") == "bidirectional-netem-loss"
              && found->at("expected_up") == change.at("available")
              && found->at("observed_up") == change.at("available"),
              "offline link state mismatch");
        const auto planned = unsignedField(runs.front(),"origin_ns") + offset * 1000000;
        const auto applied = unsignedField(*found,"applied_ns");
        check(applied >= planned && applied - planned <= 250000000,
              "offline link transition late");
        ++expected;
      }
    }
    check(linkRows.size() == expected,"extra/missing offline link event");
    traces.clear(); // The Provider's local capacity remains available during link outage.
  }
  if (comparison && runs.front().at("arm") == "NSC")
    return checkNscRecords(plan, manifest, runs.front(), directory, traces);
  return checkRecords(plan, manifest, runs.front(),
                      readRecords(directory / (runId + "-user.jsonl")), providers, traces);
}
} // namespace

int main(int argc, char** argv) try {
  using namespace dynamic204;
  if (argc > 1) {
    const Options options(argc,argv);
    check(options.values.size() == 2,"archive mode requires manifest and run-id");
    std::cout << checkArchive(options.get("--manifest"),options.get("--run-id")).dump() << std::endl;
    return 0;
  }
  auto require=[](bool condition,const char* why){if(!condition)throw std::runtime_error(why);};
  ndn::KeyChain keys("pib-memory:dynamic-oracle","tpm-memory:dynamic-oracle");
  const auto cert=keys.createIdentity(ndn::Name("/oracle/provider/A"),ndn::RsaKeyParams(2048))
    .getDefaultKey().getDefaultCertificate();
  const auto wrong=keys.createIdentity(ndn::Name("/oracle/provider/B"),ndn::RsaKeyParams(2048))
    .getDefaultKey().getDefaultCertificate();
  const uint64_t now=10000000000;
  Snapshot s{cert.getIdentity(),"session",1,now-1000000,now-1000000+TTL_NS,true,8,4};
  auto make=[&](const Snapshot& value,const ndn::Name& name,const ndn::security::Certificate& signer) {
    ndn::Data data(name);data.setContent(std::string_view(snapshotJson(value).dump()));
    keys.sign(data,ndn::security::signingByCertificate(signer));return data;
  };
  auto name=ndn::Name(statusPrefix(cert.getIdentity())).append("session").appendVersion(1);
  const auto good=make(s,name,cert);
  require(verifySnapshot(good,cert,"session",now).available,"valid snapshot rejected");
  int denials=0;
  auto denied=[&](const ndn::Data& data,const char* why) {
    bool rejected=false;try{verifySnapshot(data,cert,"session",now);}catch(const std::exception&){rejected=true;}
    require(rejected,why);++denials;
  };
  denied(make(s,name,wrong),"wrong signer accepted");
  denied(make(s,ndn::Name("/other/NDNSF/service-status/session").appendVersion(1),cert),"wrong namespace accepted");
  auto altered=s;altered.session="old-session";denied(make(altered,name,cert),"old session accepted");
  altered=s;altered.published=now-TTL_NS;altered.expires=now;denied(make(altered,name,cert),"expired snapshot accepted");
  altered=s;altered.published=now+1;altered.expires=altered.published+TTL_NS;
  denied(make(altered,name,cert),"future snapshot accepted");
  denied(make(s,ndn::Name(statusPrefix(cert.getIdentity())).append("session").appendVersion(2),cert),"version mismatch accepted");
  auto tampered=good;tampered.setContent(std::string_view("{}"));denied(tampered,"tampered Data accepted");
  auto coarse=s;
  coarse.expires=coarse.published+COARSE_AD_TTL_NS;
  const auto coarseData=make(coarse,name,cert);
  require(verifySnapshot(coarseData,cert,"session",now,COARSE_AD_TTL_NS).expires
            == coarse.expires,"valid coarse advertisement rejected");
  auto coarseDenied=[&](const ndn::Data& data,const char* why) {
    bool rejected=false;
    try { verifySnapshot(data,cert,"session",now,COARSE_AD_TTL_NS); }
    catch(const std::exception&) { rejected=true; }
    require(rejected,why);++denials;
  };
  coarseDenied(good,"short status accepted as coarse advertisement");
  coarseDenied(make(coarse,name,wrong),"wrong coarse signer accepted");
  coarseDenied(make(coarse,ndn::Name(statusPrefix(cert.getIdentity())).append("session")
                    .appendNumber(1).appendVersion(1),cert),
               "status name accepted as coarse advertisement");
  altered=s;altered.computeUnits=-1;
  denied(make(altered,name,cert),"negative resources accepted");
  altered=s;altered.memoryUnits=1025;
  denied(make(altered,name,cert),"unbounded resources accepted");
  for (const auto& field : {"compute_units", "memory_units"}) {
    for (const auto& value : {Json(8.5), Json(uint64_t{4294967304}), Json(-1)}) {
      auto invalid = snapshotJson(s);
      invalid[field] = value;
      auto packet = good;
      packet.setContent(std::string_view(invalid.dump()));
      keys.sign(packet,ndn::security::signingByCertificate(cert));
      denied(packet,"invalid numeric resource accepted");
      bool rejected = false;
      try { resourceUnits(invalid,field); }
      catch (const std::exception&) { rejected = true; }
      require(rejected,"ACK resource reader accepted invalid number");
    }
    require(resourceUnits(Json{{field,0}},field)==0
            && resourceUnits(Json{{field,1024}},field)==1024,"resource boundary rejected");
  }
  for (const auto& value : {Json(-1), Json(1.5), Json(1e100)}) {
    auto invalid = snapshotJson(s);
    invalid["published_ns"] = value;
    auto packet = good;
    packet.setContent(std::string_view(invalid.dump()));
    keys.sign(packet,ndn::security::signingByCertificate(cert));
    denied(packet,"invalid timestamp accepted");
    bool rejected = false;
    try { unsignedField(Json{{"observed_ns",value}},"observed_ns"); }
    catch (const std::exception&) { rejected = true; }
    require(rejected,"ACK timestamp reader accepted invalid number");
  }
  const TaskDescription compute{1, false, false}, memory{2, true, false};
  require(taskScore(compute,true,8,4)==2000 && taskScore(compute,true,4,8)==1000,
          "compute task preference/overlap");
  require(taskScore(memory,true,8,4)==1000 && taskScore(memory,true,4,8)==2000,
          "memory task preference/overlap");
  require(taskScore(compute,false,8,4)==0 && taskScore(memory,true,8,3)==0
          && taskScore(compute,true,3,8)==0,"ineligible task accepted");
  for (const auto& task : {compute, memory, TaskDescription{1, false, true},
                           TaskDescription{1000000000, true, false}}) {
    const auto descriptor = taskJson(task).dump();
    const auto parsed = decodeTask(descriptor);
    const auto input = taskInput(task);
    const auto restored = decodeTaskInput(input);
    require(parsed.id == task.id && parsed.memory == task.memory && parsed.warmup == task.warmup,
            "descriptor roundtrip");
    require(restored.id == task.id && restored.memory == task.memory
            && restored.warmup == task.warmup && input.size() == 64,"private input roundtrip");
    require(descriptor.find("private-input") == std::string::npos,"descriptor contains private input");
  }
  std::string expected = "T205|M|C|0000000001|private-input";
  expected.resize(64, '_');
  require(taskInput(compute) == expected,"independent private wire vector");
  auto invalidTask = [&](const std::string& text, bool input) {
    bool rejected = false;
    try {
      if (input) decodeTaskInput(text); else decodeTask(text);
    }
    catch (const std::exception&) { rejected = true; }
    require(rejected,"malformed task accepted");
    ++denials;
  };
  invalidTask("",false);
  invalidTask(std::string(257,'x'),false);
  invalidTask("{}",false);
  invalidTask(taskJson(compute).dump()+" ",false);
  for (const auto& field : {"task", "class", "phase", "version"}) {
    auto invalid = taskJson(compute);
    invalid[field] = -1;
    invalidTask(invalid.dump(),false);
  }
  auto zero = taskJson(compute);zero["task"]=0;invalidTask(zero.dump(),false);
  invalidTask(std::string(64,'w'),true);
  invalidTask(expected.substr(1),true);
  auto damaged=expected;damaged[9]='x';invalidTask(damaged,true);
  damaged=expected;damaged.back()='x';invalidTask(damaged,true);
  auto makePlan = [](uint64_t window, uint64_t period) {
    Json tasks = Json::array();
    for (uint64_t arrival = 0, id = 1; arrival < window; arrival += period, ++id) {
      tasks.push_back({{"task",id},{"arrival_ms",arrival},
                       {"class",id % 2 ? "compute" : "memory"}});
    }
    return Json{{"version",1},{"window_ms",window},{"period_ms",period},{"tasks",tasks}};
  };
  require(decodeTaskPlan(makePlan(60000,100),60000,100).size()==600,"maximum plan count");
  require(decodeTaskPlan(makePlan(60000,1000),60000,1000).size()==60,"1 Hz plan count");
  const auto sparse = decodeTaskPlan(makePlan(60000,4700),60000,4700);
  require(sparse.size()==13 && sparse.back().arrivalMs==56400,"sparse arrival grid");
  auto invalidPlan = [&](Json plan) {
    bool rejected = false;
    try { decodeTaskPlan(plan,3000,100); }
    catch (const std::exception&) { rejected = true; }
    require(rejected,"malformed arrival plan accepted");
    ++denials;
  };
  auto plan = makePlan(3000,100);plan["tasks"][1]["task"]=uint64_t{1};invalidPlan(plan);
  plan = makePlan(3000,100);plan["tasks"][1]["arrival_ms"]=uint64_t{0};invalidPlan(plan);
  plan = makePlan(3000,100);plan["tasks"][0]["class"]="unknown";invalidPlan(plan);
  plan = makePlan(3000,100);plan["period_ms"]=0;invalidPlan(plan);
  plan = makePlan(3000,100);plan["tasks"][0]["arrival_ms"]=0.5;invalidPlan(plan);
  plan = makePlan(3000,100);plan["tasks"].erase(plan["tasks"].begin());invalidPlan(plan);
  LocalState a(0,500),b(1,500);a.setOrigin(now);b.setOrigin(now);
  require(a.available(now)&&!b.available(now),"initial trace phase");
  require(!a.available(now+500000000)&&b.available(now+500000000),"transition admission state");
  require(a.available(now+1000000000)&&!b.available(now+1000000000),"trace cycle");
  const auto trace = Json::parse(R"({"version":1,"producer":"/example/hello/provider/A",
    "window_ms":3000,"tail":"hold","changes":[
    {"offset_ms":0,"available":false},{"offset_ms":731,"available":true},
    {"offset_ms":1789,"available":false}]})");
  const ndn::Name traceProducer("/example/hello/provider/A");
  const auto changes = decodeAvailabilityTrace(trace, traceProducer, 3000);
  LocalState irregular(0, 0, false, changes);
  require(irregular.available(now), "trace warmup before origin publication");
  irregular.setOrigin(now);
  require(irregular.available(now - 1) && !irregular.available(now), "trace origin boundary");
  require(!irregular.available(now + 731000000 - 1)
          && irregular.available(now + 731000000), "trace exact first transition");
  require(irregular.available(now + 1789000000 - 1)
          && !irregular.available(now + 1789000000)
          && !irregular.available(now + 65000000000ULL), "trace transition and tail hold");
  auto invalidTrace = [&](Json value) {
    bool rejected = false;
    try { decodeAvailabilityTrace(value, traceProducer, 3000); }
    catch (const std::exception&) { rejected = true; }
    require(rejected, "malformed availability trace accepted");
    ++denials;
  };
  auto badTrace = trace; badTrace["producer"] = "/example/hello/provider/B"; invalidTrace(badTrace);
  badTrace = trace; badTrace["tail"] = "repeat"; invalidTrace(badTrace);
  badTrace = trace; badTrace["window_ms"] = 3001; invalidTrace(badTrace);
  badTrace = trace; badTrace["extra"] = true; invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"] = Json::array(); invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"][0]["offset_ms"] = 1; invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"][1]["offset_ms"] = -1; invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"][1]["offset_ms"] = 0.5; invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"][1]["offset_ms"] = 0; invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"][1]["offset_ms"] = 3000; invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"][1]["offset_ms"] = UINT64_MAX; invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"][1]["available"] = false; invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"][1]["available"] = 1; invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"][1]["extra"] = 0; invalidTrace(badTrace);
  badTrace = trace; badTrace.erase("tail"); invalidTrace(badTrace);
  badTrace = trace; badTrace["version"] = 1.0; invalidTrace(badTrace);
  badTrace = trace; badTrace["version"] = true; invalidTrace(badTrace);
  badTrace = trace; badTrace["producer"] = "/unknown"; invalidTrace(badTrace);
  badTrace = trace; badTrace["changes"] = Json::array();
  for (uint64_t index = 0; index < 256; ++index) {
    badTrace["changes"].push_back({{"offset_ms", index}, {"available", index % 2 == 0}});
  }
  require(decodeAvailabilityTrace(badTrace, traceProducer, 3000).size() == 256,
          "maximum availability trace rejected");
  badTrace["changes"].push_back({{"offset_ms", uint64_t{256}}, {"available", true}});
  invalidTrace(badTrace);
  auto traceBytes = trace.dump();
  traceBytes.resize(65536, ' ');
  require(parseAvailabilityTrace(traceBytes) == trace, "64KiB trace rejected");
  for (const auto& bytes : {traceBytes + " ",
       std::string(R"({"producer":"A","producer":"B"})"),
       std::string(R"({"changes":[{"available":true,"available":false}]})")}) {
    bool rejected = false;
    try { parseAvailabilityTrace(bytes); }
    catch (const std::exception&) { rejected = true; }
    require(rejected, "oversized or duplicate-key trace accepted");
    ++denials;
  }
  for (const auto& mode : {std::make_pair(500, false), std::make_pair(0, true)}) {
    bool rejected = false;
    try { LocalState mixed(0, mode.first, mode.second, changes); }
    catch (const std::exception&) { rejected = true; }
    require(rejected, "mixed trace mode accepted");
    ++denials;
  }
  const auto& wire=good.wireEncode();
  ndn::Data decoded(ndn::Block(ndn::span<const uint8_t>{wire.data(),wire.size()}));
  require(decoded.wireEncode()==wire,"signed inner wire roundtrip");
  const auto archiveDenials = checkRecordFixtures();
  std::cout<<Json{{"event","dynamic_oracle_complete"},{"negative_cases",denials},
    {"signed_wire_roundtrip",true},{"state_transition",true},{"task_codec",true},
    {"task_preference_overlap",true},{"arrival_plan",true},{"irregular_trace",true},
    {"archive_negative_cases",archiveDenials},{"oracle",true}}.dump()<<std::endl;return 0;
}catch(const std::exception& e){std::cerr<<"DYNAMIC_ORACLE_FAILURE "<<e.what()<<std::endl;return 2;}
