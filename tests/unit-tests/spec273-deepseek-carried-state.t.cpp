// Spec273 T30a: cross-cut carried-state declaration of the DeepSeek facts.
//
// Facts v2 declare which producer layer carries live state to which consumer
// layers, with dtype/shape/validity/counters.  The declaration is the exact
// consumer closure of the layer producer fields, and a cut that separates a
// producer from its consumers is only legal when every crossing dependency is
// declared.  Closed-cut facts (v1) keep their historical bytes/digest.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/carried-state-gate.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-split.hpp"

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <map>
#include <set>
#include <utility>
#include <string>

using namespace ndnsf::di::deepseek;
using ndnsf::di::NativeCarriedStateGate;

namespace {

std::string
slots(const std::string& prefix, bool window, bool count, bool compressed,
       bool indexK = false)
{
  std::string value = "[";
  bool first = true;
  const auto add = [&](const std::string& slot) {
    if (!first) value += ",";
    first = false;
    value += slot;
  };
  if (window)
    add(R"({"name":")" + prefix + R"(.window_kv","dtype":"float32","shape":[4,64],
         "validRegion":{"kind":"window","capacity":4,"ratio":0}})");
  if (count)
    add(R"({"name":")" + prefix + R"(.cursor","dtype":"int64","shape":[1],
         "validRegion":{"kind":"count","capacity":32,"ratio":0}})");
  if (compressed)
    add(R"({"name":")" + prefix + R"(.compress_kv","dtype":"bfloat16","shape":[4,64],
         "validRegion":{"kind":"compressed-group","capacity":0,"ratio":1}})");
  if (indexK)
    add(R"({"name":")" + prefix + R"(.index_k","dtype":"bfloat16","shape":[4,32],
         "validRegion":{"kind":"compressed-group","capacity":0,"ratio":1}})");
  value += "]";
  return value;
}

std::string
layer(std::uint64_t index, const std::string& attention, const std::string& compression,
      const std::string& slotsJson, const std::string& producers)
{
  return "{\"index\":" + std::to_string(index) +
    ",\"attention\":\"" + attention + "\",\"compression\":\"" + compression +
    "\",\"engram\":false,\"nodes\":[\"n" + std::to_string(index) + "\"]," +
    producers + ",\"indexSource\":" +
    (attention == "REINDEX" || attention == "FULL" ? "true" : "false") +
    ",\"candidateSource\":false,\"candidateConsumer\":false,\"stateSlots\":" +
    slotsJson + "}";
}

std::string
factsJson(const std::string& carriedState, bool parallel, const std::string& cuts)
{
  const std::string withCarried = carriedState.empty()
    ? "" : R"(,"carriedState":)" + carriedState;
  const std::string withParallel = parallel
    ? R"(,"parallel":{"shardableAxes":[
        {"name":"query_heads","kind":"query_heads","extent":64,"blockMultiple":1,
         "replicable":false,"stateOwner":false},
        {"name":"lora","kind":"hidden","extent":128,"blockMultiple":1,
         "replicable":true,"stateOwner":false}],
       "expertParallel":{"count":384,"topK":6,"shardMultiple":1},
       "blockMultiple":32,"legalDegrees":[1,2,4,8],"engramMode":"host-gather"})"
    : "";
  const std::string schema = parallel
    ? "ndnsf-di-deepseek-v41-facts-v2" : "ndnsf-di-deepseek-v41-facts-v1";
  return std::string(R"({"schema":")") + schema + R"(","adapterId":"deepseek-v41",
    "modelName":"spec273-carried","revision":"rev-1","layerCount":4,"hiddenSize":64,
    "engram":{"layers":[],"layout":"none"},
    "generation":{"tokenInputName":"input_ids","vocabularySize":64,
                  "eosTokenIds":[63],"positionInputPolicy":"","maxContextTokens":32},
    "nonModelInputMaxBytes":1024,"nonModelInputMaxTensors":8,
    "layers":[
      )" + layer(0, "SWA", "none", slots("layer0", true, true, false), R"("kvProducer":null,"indexKProducer":null,"candidateMaskProducer":null)") + R"(,
      )" + layer(1, "FULL", "ratio1", slots("layer1", true, true, true, true),
                  R"("kvProducer":1,"indexKProducer":1,"candidateMaskProducer":null)") + R"(,
      )" + layer(2, "REUSE", "ratio1", slots("layer2", true, false, false),
                  R"("kvProducer":1,"indexKProducer":1,"candidateMaskProducer":null)") + R"(,
      )" + layer(3, "REUSE", "ratio1", slots("layer3", true, false, false),
                  R"("kvProducer":1,"indexKProducer":1,"candidateMaskProducer":null)") + R"(],
    "legalWholeLayerCuts":)" + cuts + withParallel + withCarried + "}";
}

const std::string counters = R"(["layer1.cursor"])";

std::string
carried(const std::string& producerLayer, const std::string& kind,
        const std::string& consumers, const std::string& dtype,
        const std::string& shape, const std::string& region)
{
  return std::string(R"({"producerLayer":)") + producerLayer +
    R"(,"tensorKind":")" + kind + R"(","consumers":)" + consumers +
    R"(,"dtype":")" + dtype + R"(","shape":)" + shape +
    R"(,"validRegion":)" + region + R"(,"counters":)" + counters + "}";
}

std::string
compressClosure()
{
  return "[" + carried("1", "compress_kv", "[2,3]", "bfloat16", "[4,64]",
                       R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "," +
         carried("1", "index_k", "[2,3]", "bfloat16", "[4,32]",
                 R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "]";
}

void
expectFailure(const std::string& json, const std::string& message)
{
  try {
    (void)DeepSeekV41Facts::fromJson(json);
    BOOST_FAIL("expected rejection");
  }
  catch (const std::exception& error) {
    const std::string actual = error.what();
    BOOST_CHECK_MESSAGE(actual.find(message) != std::string::npos,
                        "expected '" << message << "' in: " << actual);
  }
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273DeepSeekCarriedState)

BOOST_AUTO_TEST_CASE(ClosedCutFactsKeepTheirHistoricalDigest)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson("", false, "[1]"));
  BOOST_CHECK(facts.carriedState.empty());
  BOOST_CHECK(facts.canonicalJson().find("carriedState") == std::string::npos);
  // Pinned literal: proves the historical closed-cut facts identity did not
  // drift when the carried-state section was added.
  BOOST_CHECK_EQUAL(facts.digest(), "sha256:90b8f8320742423d60d52fc507c080a596099c8c9364b183b00b53b29f95ea33");
}

BOOST_AUTO_TEST_CASE(DeclaredClosureParsesAndChangesIdentity)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(compressClosure(), true, "[1]"));
  BOOST_REQUIRE_EQUAL(facts.carriedState.size(), 2u);
  const auto baseline = DeepSeekV41Facts::fromJson(factsJson("", false, "[1]"));
  BOOST_CHECK_NE(facts.digest(), baseline.digest());
  BOOST_CHECK_EQUAL(facts.digest(), DeepSeekV41Facts::fromJson(facts.canonicalJson()).digest());
  BOOST_CHECK_EQUAL(facts.carriedState.at(0).dtype, "bfloat16");
  BOOST_CHECK_EQUAL(facts.carriedState.at(0).counters.size(), 1u);
}

BOOST_AUTO_TEST_CASE(CarriedStateRequiresFactsV2)
{
  // v1 with a carried state section is rejected rather than silently accepted.
  expectFailure(factsJson(compressClosure(), false, "[1]"), "facts v2");
}

BOOST_AUTO_TEST_CASE(DeclaredCrossCutIsAdmittedAndUndeclaredCutIsRejected)
{
  // cut 2 separates the FULL owner (layer 1) from its REUSE consumers; with the
  // exact closure declared it is admitted alongside the closed cut 1.
  const auto declared = DeepSeekV41Facts::fromJson(
    factsJson(compressClosure(), true, "[1,2]"));
  BOOST_CHECK_EQUAL(declared.legalWholeLayerCuts.size(), 2u);
  const auto derived = declared.derivedLegalWholeLayerCuts();
  BOOST_CHECK(std::find(derived.begin(), derived.end(), 2u) != derived.end());

  // Without the declaration the same cut remains illegal.
  expectFailure(factsJson("", true, "[1,2]"), "splits the compression group");
}

BOOST_AUTO_TEST_CASE(ClosureMustBeExact)
{
  const auto oneComponent = [&](const std::string& compressConsumers) {
    return "[" + carried("1", "compress_kv", compressConsumers, "bfloat16", "[4,64]",
                         R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "," +
           carried("1", "index_k", "[2,3]", "bfloat16", "[4,32]",
                   R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "]";
  };
  // Omits layer 3 although it reads the producer.
  expectFailure(factsJson(oneComponent("[2]"), true, "[1]"), "closure omits layer 3");
  // Duplicate consumer.
  expectFailure(factsJson(oneComponent("[2,3,3]"), true, "[1]"), "strictly increasing");
  // Declared twice for the same producer and kind.
  const std::string twice = "[" +
    carried("1", "compress_kv", "[2,3]", "bfloat16", "[4,64]",
            R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "," +
    carried("1", "compress_kv", "[2,3]", "bfloat16", "[4,64]",
            R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "]";
  expectFailure(factsJson(twice, true, "[1]"), "declared twice");
}

BOOST_AUTO_TEST_CASE(ProducerAndTensorFactsMustMatch)
{
  // Unknown tensor kind.
  expectFailure(factsJson("[" + carried("1", "kv", "[2]", "bfloat16", "[4,64]",
                                        R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "]",
                          true, "[1]"),
                "known carried tensor kind");
  // compress_kv producer must be a FULL attention owner.
  expectFailure(factsJson("[" + carried("0", "compress_kv", "[1]", "bfloat16", "[4,64]",
                                        R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "]",
                          true, "[1]"),
                "not a full-attention owner");
  // Unknown dtype.
  expectFailure(factsJson("[" + carried("1", "compress_kv", "[2]", "float8", "[4,64]",
                                        R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "]",
                          true, "[1]"),
                "unsupported dtype");
  // Validity rule that differs from the producer slot.
  expectFailure(factsJson("[" + carried("1", "compress_kv", "[2]", "bfloat16", "[4,64]",
                                        R"({"kind":"compressed-group","capacity":4,"ratio":1})") + "]",
                          true, "[1]"),
                "must use the compressed-group validity rule");
  // Dtype/shape that differ from the producer slot.
  expectFailure(factsJson("[" + carried("1", "compress_kv", "[2]", "float32", "[4,64]",
                                        R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "]",
                          true, "[1]"),
                "dtype differs");
  expectFailure(factsJson("[" + carried("1", "compress_kv", "[2]", "bfloat16", "[4,32]",
                                        R"({"kind":"compressed-group","capacity":0,"ratio":1})") + "]",
                          true, "[1]"),
                "shape differs");
  // Counter that is not a count state of the producer.
  {
    std::string badCounter = carried("1", "compress_kv", "[2]", "bfloat16", "[4,64]",
                                     R"({"kind":"compressed-group","capacity":0,"ratio":1})");
    const auto position = badCounter.find("layer1.cursor");
    BOOST_REQUIRE(position != std::string::npos);
    badCounter.replace(position, std::string("layer1.cursor").size(), "layer2.window_kv");
    expectFailure(factsJson("[" + badCounter + "]", true, "[1]"), "is not a count state");
  }
}


BOOST_AUTO_TEST_CASE(SharedCutAdmissionAcceptsDeclaredCrossCuts)
{
  const auto facts = DeepSeekV41Facts::fromJson(
    factsJson(compressClosure(), true, "[1,2,3]"));
  // Closed cut and the declared cross-cuts are admitted.
  BOOST_CHECK_NO_THROW(nativeValidateDeepSeekCut(facts, 1));
  BOOST_CHECK_NO_THROW(nativeValidateDeepSeekCut(facts, 2));
  BOOST_CHECK_NO_THROW(nativeValidateDeepSeekCut(facts, 3));

  // Out-of-range cuts are rejected before any table lookup.
  BOOST_CHECK_THROW(nativeValidateDeepSeekCut(facts, 0), std::invalid_argument);
  BOOST_CHECK_THROW(nativeValidateDeepSeekCut(facts, 4), std::invalid_argument);

  // Without the carried declaration the same cross-cut is rejected.
  const auto closed = DeepSeekV41Facts::fromJson(factsJson("", true, "[1]"));
  BOOST_CHECK_NO_THROW(nativeValidateDeepSeekCut(closed, 1));
  BOOST_CHECK_EXCEPTION(nativeValidateDeepSeekCut(closed, 2), std::invalid_argument,
                        [](const std::exception& error) {
                          return std::string(error.what()).find(
                                   "splits the compression group") != std::string::npos;
                        });
}


BOOST_AUTO_TEST_CASE(CarriedSlotsCrossTheDeclaredCut)
{
  const auto facts = DeepSeekV41Facts::fromJson(
    factsJson(compressClosure(), true, "[1,2,3]"));
  const std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> ranges = {
    {"stage0", {0, 2}}, {"stage1", {2, 4}}};
  using Contracts = std::map<std::string, DeepSeekV41CarriedOutputContract>;
  const std::map<std::string, Contracts> outputs = {
    {"stage0", {{"role0.layer1.compress_kv.next", {"bfloat16", {4, 64}}},
                {"role0.layer1.index_k.next", {"bfloat16", {4, 32}}},
                {"role0.layer1.cursor.next", {"int64", {1}}}}},
    {"stage1", {}}};
  const std::map<std::string, std::vector<std::string>> physical = {
    {"compress_kv.1", {"role0.layer1.compress_kv.next"}},
    {"compress_kv.1.counters", {"role0.layer1.cursor.next"}},
    {"index_k.1", {"role0.layer1.index_k.next"}},
    {"index_k.1.counters", {"role0.layer1.cursor.next"}}};

  const auto slots = nativeDeepSeekCarriedPlanSlots(facts, 2, ranges, outputs, physical);
  BOOST_REQUIRE_EQUAL(slots.size(), 3u);
  std::set<std::string> names;
  for (const auto& slot : slots) {
    names.insert(slot.name);
    BOOST_CHECK_EQUAL(slot.producerRole, "stage0");
    BOOST_REQUIRE_EQUAL(slot.consumerRoles.size(), 1u);
    BOOST_CHECK_EQUAL(slot.consumerRoles.front(), "stage1");
    // Tensor slots keep the carried dtype/shape; the shared cursor is int64[1].
    if (slot.name.find("cursor") == std::string::npos) {
      BOOST_CHECK_EQUAL(slot.dtype, "bfloat16");
      BOOST_REQUIRE_EQUAL(slot.shape.size(), 2u);
    }
    else {
      BOOST_CHECK_EQUAL(slot.dtype, "int64");
      BOOST_REQUIRE_EQUAL(slot.shape.size(), 1u);
    }
  }
  BOOST_CHECK(names.count("role0.layer1.compress_kv.next") == 1);
  BOOST_CHECK(names.count("role0.layer1.index_k.next") == 1);
  BOOST_CHECK(names.count("role0.layer1.cursor.next") == 1);

  // A cut that keeps the consumers in the owner's role needs no remote slot.
  const auto sameRole = nativeDeepSeekCarriedPlanSlots(facts, 1, {{"stage0", {0, 4}}},
    {{"stage0", {{"role0.layer1.compress_kv.next", {"bfloat16", {4, 64}}},
                 {"role0.layer1.index_k.next", {"bfloat16", {4, 32}}},
                 {"role0.layer1.cursor.next", {"int64", {1}}}}}},
    physical);
  BOOST_CHECK(sameRole.empty());

  // Missing exported carried output fails closed instead of inventing a tensor.
  BOOST_CHECK_EXCEPTION(
    nativeDeepSeekCarriedPlanSlots(facts, 2, ranges, outputs, {}),
    std::invalid_argument,
    [](const std::exception& error) {
      return std::string(error.what()).find("assembly wiring pending") != std::string::npos;
    });
  // A carried tensor with declared counters requires the exported counter output.
  auto withoutCounters = physical;
  withoutCounters.erase("compress_kv.1.counters");
  BOOST_CHECK_EXCEPTION(
    nativeDeepSeekCarriedPlanSlots(facts, 2, ranges, outputs, withoutCounters),
    std::invalid_argument,
    [](const std::exception& error) {
      return std::string(error.what()).find("counter output") != std::string::npos;
    });

  // A mapped physical tensor the owner does not expose also fails closed.
  auto wrongPhysical = physical;
  wrongPhysical["compress_kv.1"] = {"role0.layer1.compress_kv.next", "role0.missing.next"};
  BOOST_CHECK_EXCEPTION(
    nativeDeepSeekCarriedPlanSlots(facts, 2, ranges, outputs, wrongPhysical),
    std::invalid_argument,
    [](const std::exception& error) {
      return std::string(error.what()).find("does not expose the carried output") !=
             std::string::npos;
    });
}


BOOST_AUTO_TEST_CASE(CarriedEpochGateAdmitsOneProductionAndOneConsumption)
{
  NativeCarriedStateGate gate;
  gate.publish(1, "compress_kv.1", "sha256:" + std::string(64, 'a'));
  BOOST_CHECK(gate.produced(1, "compress_kv.1"));
  // Re-publishing the same identity/digest is idempotent.
  BOOST_CHECK_NO_THROW(gate.publish(1, "compress_kv.1", "sha256:" + std::string(64, 'a')));
  // Another digest for the same epoch/key is a conflict.
  BOOST_CHECK_THROW(gate.publish(1, "compress_kv.1", "sha256:" + std::string(64, 'b')),
                    std::runtime_error);
  // Consumption before publication is impossible for a new key.
  BOOST_CHECK_THROW(gate.consume(1, "index_k.1", "sha256:" + std::string(64, 'a')),
                    std::runtime_error);
  BOOST_CHECK(gate.consume(1, "compress_kv.1", "sha256:" + std::string(64, 'a')));
  BOOST_CHECK(gate.consumed(1, "compress_kv.1"));
  // Duplicate consumption in one epoch is rejected.
  BOOST_CHECK_THROW(gate.consume(1, "compress_kv.1", "sha256:" + std::string(64, 'a')),
                    std::runtime_error);
  // A later epoch is admitted; an older one is late.
  gate.publish(2, "compress_kv.1", "sha256:" + std::string(64, 'c'));
  BOOST_CHECK_THROW(gate.publish(1, "compress_kv.1", "sha256:" + std::string(64, 'a')),
                    std::runtime_error);
  BOOST_CHECK_THROW(gate.consume(1, "compress_kv.1", "sha256:" + std::string(64, 'a')),
                    std::runtime_error);
}

BOOST_AUTO_TEST_CASE(CarriedEpochGateRollbackKillsPartialConsumption)
{
  NativeCarriedStateGate gate;
  // Partial consumption of an uncommitted epoch can still be rolled back.
  gate.publish(1, "compress_kv.1", "sha256:" + std::string(64, 'a'));
  gate.publish(1, "index_k.1", "sha256:" + std::string(64, 'b'));
  BOOST_CHECK(gate.consume(1, "compress_kv.1", "sha256:" + std::string(64, 'a')));
  BOOST_CHECK_THROW(gate.consume(1, "compress_kv.1", "sha256:" + std::string(64, 'a')),
                    std::runtime_error);
  gate.rollback(1);  // not committed: discard the candidate
  BOOST_CHECK(!gate.produced(1, "compress_kv.1"));
  BOOST_CHECK(!gate.consumed(1, "compress_kv.1"));
  // The same epoch may be retried after an uncommitted rollback.
  BOOST_CHECK_NO_THROW(gate.publish(1, "compress_kv.1", "sha256:" + std::string(64, 'c')));

  // A commit makes the epoch durable: rollback, re-publication and further
  // consumption are rejected.
  gate.commit(1);
  BOOST_CHECK_THROW(gate.rollback(1), std::runtime_error);
  BOOST_CHECK_THROW(gate.publish(1, "index_k.1", "sha256:" + std::string(64, 'b')),
                    std::runtime_error);
  BOOST_CHECK_THROW(gate.consume(1, "compress_kv.1", "sha256:" + std::string(64, 'c')),
                    std::runtime_error);

  // Commit requires a publication and is not repeatable.
  BOOST_CHECK_THROW(gate.commit(9), std::runtime_error);
  BOOST_CHECK_THROW(gate.commit(1), std::runtime_error);

  // Later epochs are admitted; an epoch older than the committed watermark is late.
  gate.publish(2, "compress_kv.2", "sha256:" + std::string(64, 'd'));
  BOOST_CHECK_THROW(gate.publish(1, "compress_kv.1", "sha256:" + std::string(64, 'e')),
                    std::runtime_error);
}


BOOST_AUTO_TEST_CASE(CarriedEpochGateRequiresDeclaredConsumptionBeforeCommit)
{
  NativeCarriedStateGate gate;
  gate.expect(1, {"compress_kv.1", "index_k.1"});
  // Commit is refused until every declared input was produced and consumed.
  gate.publish(1, "compress_kv.1", "sha256:" + std::string(64, 'a'));
  BOOST_CHECK_THROW(gate.commit(1), std::runtime_error);
  gate.publish(1, "index_k.1", "sha256:" + std::string(64, 'b'));
  gate.consume(1, "compress_kv.1", "sha256:" + std::string(64, 'a'));
  BOOST_CHECK_THROW(gate.commit(1), std::runtime_error);
  gate.consume(1, "index_k.1", "sha256:" + std::string(64, 'b'));
  BOOST_CHECK_NO_THROW(gate.commit(1));

  // Empty or repeated expectations are rejected.
  BOOST_CHECK_THROW(gate.expect(2, {""}), std::runtime_error);
  BOOST_CHECK_THROW(gate.expect(2, {"a", "a"}), std::runtime_error);
  // An expectation on a committed epoch is rejected.
  BOOST_CHECK_THROW(gate.expect(1, {"compress_kv.1"}), std::runtime_error);
}


BOOST_AUTO_TEST_CASE(CarriedEpochGateBoundsCommittedRetention)
{
  NativeCarriedStateGate gate;
  gate.expect(1, {"compress_kv.1"});
  gate.publish(1, "compress_kv.1", "sha256:" + std::string(64, 'a'));
  gate.consume(1, "compress_kv.1", "sha256:" + std::string(64, 'a'));
  gate.commit(1);
  BOOST_CHECK_EQUAL(gate.retainedEpochs(), 1u);
  gate.releaseThrough(1);
  BOOST_CHECK_EQUAL(gate.retainedEpochs(), 0u);
  BOOST_CHECK(!gate.produced(1, "compress_kv.1"));
  BOOST_CHECK(!gate.consumed(1, "compress_kv.1"));
  // A released epoch can never be re-published or released backwards.
  BOOST_CHECK_THROW(gate.publish(1, "compress_kv.1", "sha256:" + std::string(64, 'a')),
                    std::runtime_error);
  BOOST_CHECK_THROW(gate.releaseThrough(0), std::runtime_error);
  // Releasing a newer uncommitted/unknown epoch is rejected.
  BOOST_CHECK_THROW(gate.releaseThrough(4), std::runtime_error);
  gate.publish(3, "compress_kv.3", "sha256:" + std::string(64, 'c'));
  BOOST_CHECK_THROW(gate.releaseThrough(3), std::runtime_error);
  // After the epoch commits, retention can be bounded.
  gate.consume(3, "compress_kv.3", "sha256:" + std::string(64, 'c'));
  gate.commit(3);
  BOOST_CHECK_NO_THROW(gate.releaseThrough(3));
  BOOST_CHECK(gate.lastEpoch() == 3u);
  BOOST_CHECK_EQUAL(gate.retainedEpochs(), 0u);
}


BOOST_AUTO_TEST_CASE(CarriedPortsMustAgreeWithTheConsumerContracts)
{
  DeepSeekV41CarriedPlanSlot slot;
  slot.name = "carried.compress_kv.1";
  slot.dtype = "bfloat16";
  slot.shape = {4, 64};
  slot.producerRole = "stage0";
  slot.consumerRoles = {"stage1"};
  using Contracts = std::map<std::string, DeepSeekV41CarriedOutputContract>;
  const std::map<std::string, Contracts> matching = {
    {"stage0", {}}, {"stage1", {{"carried.compress_kv.1", {"bfloat16", {4, 64}}}}}};
  BOOST_CHECK_NO_THROW(nativeValidateCarriedConsumerPorts({slot}, matching));
  // An absent consumer port is legal: the remote slot supplies it.
  const std::map<std::string, Contracts> absent = {{"stage0", {}}, {"stage1", {}}};
  BOOST_CHECK_NO_THROW(nativeValidateCarriedConsumerPorts({slot}, absent));
  // A same-name port with another dtype/shape is a conflict.
  const std::map<std::string, Contracts> conflicting = {
    {"stage0", {}}, {"stage1", {{"carried.compress_kv.1", {"float32", {4, 64}}}}}};
  BOOST_CHECK_EXCEPTION(nativeValidateCarriedConsumerPorts({slot}, conflicting),
                        std::invalid_argument,
                        [](const std::exception& error) {
                          return std::string(error.what()).find("conflicts with the sealed consumer port") !=
                                 std::string::npos;
                        });
  // A consumer role without a sealed input contract is rejected.
  BOOST_CHECK_THROW(nativeValidateCarriedConsumerPorts({slot}, {{"stage0", {}}}),
                    std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(CarriedPlanSlotsDriveTwoEpochGateRuns)
{
  // The physical carried slots of one plan become the declared gate inputs.
  const auto facts = DeepSeekV41Facts::fromJson(
    factsJson(compressClosure(), true, "[1,2,3]"));
  const std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> ranges = {
    {"stage0", {0, 2}}, {"stage1", {2, 4}}};
  using Contracts = std::map<std::string, DeepSeekV41CarriedOutputContract>;
  const std::map<std::string, Contracts> outputs = {
    {"stage0", {{"role0.layer1.compress_kv.next", {"bfloat16", {4, 64}}},
                {"role0.layer1.index_k.next", {"bfloat16", {4, 32}}},
                {"role0.layer1.cursor.next", {"int64", {1}}}}},
    {"stage1", {}}};
  const std::map<std::string, std::vector<std::string>> physical = {
    {"compress_kv.1", {"role0.layer1.compress_kv.next"}},
    {"compress_kv.1.counters", {"role0.layer1.cursor.next"}},
    {"index_k.1", {"role0.layer1.index_k.next"}},
    {"index_k.1.counters", {"role0.layer1.cursor.next"}}};
  const auto slots = nativeDeepSeekCarriedPlanSlots(facts, 2, ranges, outputs, physical);
  std::vector<std::string> plannedNames;
  for (const auto& slot : slots)
    plannedNames.push_back(slot.name);
  BOOST_REQUIRE_EQUAL(plannedNames.size(), 3u);

  NativeCarriedStateGate gate;
  const auto digest = [] (char filler) {
    return "sha256:" + std::string(64, filler);
  };
  const auto runEpoch = [&] (std::uint64_t epoch, char filler) {
    gate.expect(epoch, plannedNames);
    for (const auto& name : plannedNames)
      gate.publish(epoch, name, digest(filler));
    for (const auto& name : plannedNames) {
      BOOST_CHECK(gate.consume(epoch, name, digest(filler)));
      BOOST_CHECK(gate.consumed(epoch, name));
    }
    gate.commit(epoch);
  };
  runEpoch(7, 'a');
  // A second epoch carries the same planned identities with new digests.
  runEpoch(8, 'b');
  // Releasing the first epoch keeps the second usable and makes the first late.
  gate.releaseThrough(7);
  BOOST_CHECK(!gate.consumed(7, plannedNames.front()));
  BOOST_CHECK(gate.consumed(8, plannedNames.front()));
  BOOST_CHECK_THROW(gate.publish(7, plannedNames.front(), digest('c')),
                    std::runtime_error);
  // A commit that is missing one declared input is refused.
  NativeCarriedStateGate incomplete;
  incomplete.expect(9, plannedNames);
  for (std::size_t index = 0; index + 1 < plannedNames.size(); ++index) {
    incomplete.publish(9, plannedNames.at(index), digest('d'));
    incomplete.consume(9, plannedNames.at(index), digest('d'));
  }
  BOOST_CHECK_THROW(incomplete.commit(9), std::runtime_error);
}


BOOST_AUTO_TEST_CASE(CarriedEpochGateStartsAtEpochZero)
{
  NativeCarriedStateGate gate;
  const auto digest = "sha256:" + std::string(64, 'a');
  gate.expect(0, {"compress_kv.0"});
  gate.publish(0, "compress_kv.0", digest == "" ? digest : "sha256:" + std::string(64, 'b'));
  // Epoch zero is real: the query API must report the publication before any
  // release, not treat it as already released.
  BOOST_CHECK(gate.produced(0, "compress_kv.0"));
  BOOST_CHECK(!gate.consumed(0, "compress_kv.0"));
  gate.consume(0, "compress_kv.0", "sha256:" + std::string(64, 'b'));
  BOOST_CHECK(gate.consumed(0, "compress_kv.0"));
  BOOST_CHECK_NO_THROW(gate.commit(0));
  BOOST_CHECK_NO_THROW(gate.releaseThrough(0));
  BOOST_CHECK_THROW(gate.publish(0, "compress_kv.0", digest), std::runtime_error);
  BOOST_CHECK(!gate.produced(0, "compress_kv.0"));
  BOOST_CHECK(!gate.consumed(0, "compress_kv.0"));
  // The expected input set is frozen once declared: a second declaration (for
  // example with an empty vector) must not hide it from commit.
  NativeCarriedStateGate frozen;
  frozen.expect(1, {"index_k.1"});
  BOOST_CHECK_THROW(frozen.expect(1, {}), std::runtime_error);
  BOOST_CHECK_THROW(frozen.expect(1, {"index_k.1"}), std::runtime_error);
}

BOOST_AUTO_TEST_SUITE_END()
