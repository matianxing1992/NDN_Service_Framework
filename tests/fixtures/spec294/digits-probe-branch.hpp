#ifndef NDNSF_TESTS_FIXTURES_SPEC294_DIGITS_PROBE_BRANCH_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_DIGITS_PROBE_BRANCH_HPP

// Real handwritten-digit task branch of the installed training probe.
//
// Included inside the probe's anonymous namespace: it reuses the probe's own
// Report, catalog writer, manifest readers and tensor helpers. The fixture
// `digits-task.hpp` is included at the probe's top level (outside this
// namespace) and carries the raw-file parsing, split, FP64 references and the
// two fixed-shape ONNX graphs. This file only lays out the work root, drives
// the production public API and verifies the installed run against those
// independent references.

namespace digits_probe {

struct DigitsPrepareOptions
{
  std::filesystem::path workRoot;
  std::filesystem::path dataDirectory;
  std::string shardId;
  std::string shardVersion;
  std::string requesterIdentity;
  std::vector<std::string> providerIdentities;
  std::string mode;
};

struct DigitsVerifyOptions
{
  std::filesystem::path workRoot;
  std::filesystem::path requesterConfig;
  std::filesystem::path dataDirectory;
  std::string mode;
  std::uint64_t replicas = 2;
  std::uint64_t steps = 30;
  std::uint64_t rounds = 3;
  std::string placement;
};

/** New-process evaluation of a saved training result. The process loads the
 *  result with TrainingResult::load and runs base and reloaded-adapter
 *  prediction over the held-out rows only; it never reads a training table. */
struct DigitsEvaluateOptions
{
  std::filesystem::path workRoot;
  std::filesystem::path requesterConfig;
};

namespace detail {

namespace df = digits_fixture;

inline NativeJson
digitsParameterTableJson(const df::DigitsState& state)
{
  const std::vector<std::pair<std::string, const std::vector<double>*>> ordered{
    {"A1", &state.a1}, {"B1", &state.b1}, {"A2", &state.a2}, {"B2", &state.b2}};
  NativeJson parameters = NativeJson::array();
  for (const auto& [name, values] : ordered) {
    NativeJson row = NativeJson::array();
    for (const auto value : *values)
      row.push_back(value);
    parameters.push_back(NativeJson{{"name", name}, {"values", row}});
  }
  return parameters;
}

inline NativeJson
vectorJson(const std::vector<float>& values)
{
  NativeJson row = NativeJson::array();
  for (const auto value : values)
    row.push_back(static_cast<double>(value));
  return row;
}

inline std::vector<double>
vectorFromJson(const NativeJson& node)
{
  if (!node.is_array())
    throw std::runtime_error("digits reference vector is not an array");
  std::vector<double> values;
  values.reserve(node.size());
  for (const auto& entry : node)
    values.push_back(entry.get<double>());
  return values;
}

inline df::DigitsState
stateFromJson(const NativeJson& parameters)
{
  df::DigitsState state;
  for (const auto& entry : parameters) {
    const auto name = entry.at("name").get<std::string>();
    const auto values = vectorFromJson(entry.at("values"));
    if (name == "A1") state.a1 = values;
    else if (name == "B1") state.b1 = values;
    else if (name == "A2") state.a2 = values;
    else if (name == "B2") state.b2 = values;
    else throw std::runtime_error("digits reference has an unknown parameter " + name);
  }
  if (state.a1.size() != 2 * static_cast<std::size_t>(df::kFeatureWidth) ||
      state.b1.size() != static_cast<std::size_t>(df::kHiddenWidth) * 2 ||
      state.a2.size() != 2 * static_cast<std::size_t>(df::kHiddenWidth) ||
      state.b2.size() != static_cast<std::size_t>(df::kLabelWidth) * 2)
    throw std::runtime_error("digits reference parameter shapes are incomplete");
  return state;
}

inline NativeJson
metricsJson(const df::DigitsMetrics& metrics)
{
  NativeJson correct = NativeJson::array();
  NativeJson wrong = NativeJson::array();
  for (std::size_t label = 0; label < metrics.correct.size(); ++label) {
    correct.push_back(metrics.correct[label]);
    wrong.push_back(metrics.wrong[label]);
  }
  return NativeJson{{"cross_entropy", metrics.crossEntropy},
                    {"accuracy", metrics.accuracy},
                    {"correct", std::move(correct)},
                    {"wrong", std::move(wrong)},
                    {"rows", metrics.rows}};
}

inline df::DigitsMetrics
metricsForState(const df::DigitsBase& base, const df::DigitsState& state,
                const std::vector<df::DigitsSample>& samples)
{
  std::vector<double> w1;
  std::vector<double> w2;
  df::effectiveWeights(base, state, w1, w2);
  const auto logits = df::forwardLogits(w1, w2, df::holdoutFeatures(samples), samples.size());
  return df::computeMetrics(logits, df::holdoutLabels(samples));
}

inline std::vector<double>
logitsForState(const df::DigitsBase& base, const df::DigitsState& state,
               const std::vector<df::DigitsSample>& samples)
{
  std::vector<double> w1;
  std::vector<double> w2;
  df::effectiveWeights(base, state, w1, w2);
  return df::forwardLogits(w1, w2, df::holdoutFeatures(samples), samples.size());
}

inline NativeJson
holdoutRowsJson(const std::vector<df::DigitsSample>& samples)
{
  NativeJson row = NativeJson::array();
  for (const auto& sample : samples)
    row.push_back(sample.id);
  return row;
}

/** Write the held-out evaluation samples (validation and test) so the
 *  requester never reads the training tables: it receives only the frozen
 *  base, the trained adapter and these evaluation rows. */
inline NativeJson
heldoutSamplesJson(const std::vector<df::DigitsSample>& samples)
{
  NativeJson rows = NativeJson::array();
  for (const auto& sample : samples) {
    NativeJson features = NativeJson::array();
    NativeJson labels = NativeJson::array();
    for (const auto value : sample.features)
      features.push_back(static_cast<double>(value));
    for (const auto value : sample.labels)
      labels.push_back(static_cast<double>(value));
    rows.push_back(NativeJson{{"id", sample.id}, {"label", sample.label},
                              {"features", std::move(features)},
                              {"labels", std::move(labels)}});
  }
  return rows;
}

inline std::vector<df::DigitsSample>
heldoutSamplesFromJson(const NativeJson& rows, const char* name)
{
  if (!rows.is_array())
    throw std::runtime_error(std::string("heldout ") + name + " is not an array");
  std::vector<df::DigitsSample> samples;
  samples.reserve(rows.size());
  for (const auto& row : rows) {
    df::DigitsSample sample;
    sample.id = row.at("id").get<std::string>();
    sample.label = row.at("label").get<int>();
    for (const auto& value : row.at("features"))
      sample.features.push_back(static_cast<float>(value.get<double>()));
    for (const auto& value : row.at("labels"))
      sample.labels.push_back(static_cast<float>(value.get<double>()));
    if (sample.features.size() != static_cast<std::size_t>(df::kFeatureWidth) ||
        sample.labels.size() != static_cast<std::size_t>(df::kLabelWidth))
      throw std::runtime_error(std::string("heldout ") + name +
                               " sample has the wrong shape: " + sample.id);
    samples.push_back(std::move(sample));
  }
  return samples;
}

struct Holdout
{
  std::vector<df::DigitsSample> validation;
  std::vector<df::DigitsSample> test;
};

inline Holdout
readHoldout(const std::filesystem::path& root, const NativeJson& manifest,
            const NativeJson& reference, Report& report)
{
  const auto wire = readFile(root / "heldout.json");
  if (nativePlanningDigest(wire) != manifest.at("heldout_digest").get<std::string>())
    throw std::runtime_error("heldout.json differs from the prepared evaluation data");
  const auto document = nativeParseJson(wire);
  if (document.value("schema", std::string{}) != "ndnsf-di-training-heldout-v1")
    throw std::runtime_error("heldout.json schema is unsupported");
  const auto& split = reference.at("split");
  const auto checkedRows = [&] (const std::string& name, std::size_t count) {
    auto samples = heldoutSamplesFromJson(document.at(name), name.c_str());
    if (samples.size() != count || split.at(name + "_rows").get<std::size_t>() != count ||
        split.at(name + "_ids_digest").get<std::string>() != idsDigest(samples))
      throw std::runtime_error("the " + name + " split differs from the prepared reference");
    report.check("holdout-ids-" + name, true, "");
    return samples;
  };
  const auto checkSource = [&] (const std::string& kind, const char* digest) {
    const auto key = kind + "_file_sha256";
    if (document.at(key).get<std::string>() != digest ||
        reference.at(key).get<std::string>() != digest)
      throw std::runtime_error("unexpected " + kind + " table digest");
    report.check(kind + "-file-sha256", true, "");
  };
  checkSource("training", df::kTrainingFileSha256);
  checkSource("test", df::kTestFileSha256);
  return {checkedRows("validation", df::kValidationRows), checkedRows("test", df::kTestFileRows)};
}

inline void
writeShardFile(const std::filesystem::path& path, const std::string& id,
               const std::string& version, const std::vector<df::DigitsSample>& samples,
               std::string& digest)
{
  NativeJson samplesJson = NativeJson::array();
  for (const auto& sample : samples) {
    NativeJson features = NativeJson::array();
    NativeJson labels = NativeJson::array();
    for (const auto value : sample.features)
      features.push_back(static_cast<double>(value));
    for (const auto value : sample.labels)
      labels.push_back(static_cast<double>(value));
    samplesJson.push_back(NativeJson{{"features", features}, {"labels", labels}});
  }
  const auto wire = nativeCanonicalJson(NativeJson{
    {"schema", TRAINING_PROVIDER_SHARD_SCHEMA_V1},
    {"id", id},
    {"version", version},
    {"feature_width", static_cast<std::uint64_t>(df::kFeatureWidth)},
    {"label_width", static_cast<std::uint64_t>(df::kLabelWidth)},
    {"samples", std::move(samplesJson)}});
  writeFile(path, wire);
  digest = nativePlanningDigest(wire);
}

/** Evaluate one holdout split with the prediction graph: base (zero adapter)
 *  or the reloaded adapter. Every batch is an ordinary User::request through
 *  the installed prediction model. */
struct EvaluationOutcome
{
  df::DigitsMetrics metrics;
  std::vector<float> logits;
};

inline EvaluationOutcome
evaluateHoldout(User& user, const PreparedModel& predictionModel,
                const std::string& providerIdentity,
                const std::vector<df::DigitsSample>& samples,
                const TrainingResult& reloaded,
                bool baseAdapter)
{
  EvaluationOutcome outcome;
  const auto rows = samples.size();
  const auto batchRows = static_cast<std::size_t>(df::kSampleCapacity);
  outcome.logits.reserve(rows * static_cast<std::size_t>(df::kLabelWidth));
  for (std::size_t begin = 0; begin < rows; begin += batchRows) {
    const auto count = std::min(batchRows, rows - begin);
    NamedTensor x;
    x.name = "X";
    x.elementType = TensorElementType::Float32;
    x.shape = {df::kSampleCapacity, df::kFeatureWidth};
    x.payload.assign(static_cast<std::size_t>(df::kSampleCapacity) *
                     static_cast<std::size_t>(df::kFeatureWidth) * sizeof(float), 0);
    for (std::size_t row = 0; row < count; ++row) {
      const auto& sample = samples[begin + row];
      std::memcpy(x.payload.data() + row * static_cast<std::size_t>(df::kFeatureWidth) * sizeof(float),
                  sample.features.data(), static_cast<std::size_t>(df::kFeatureWidth) * sizeof(float));
    }
    std::vector<NamedTensor> tensors;
    tensors.push_back(x);
    if (baseAdapter) {
      // The frozen base is reproduced by an all-zero adapter: W_eff = W0.
      const auto addZero = [&tensors] (const std::string& name,
                                       std::initializer_list<std::int64_t> shape,
                                       std::size_t count) {
        NamedTensor tensor;
        tensor.name = name;
        tensor.elementType = TensorElementType::Float32;
        tensor.shape.assign(shape.begin(), shape.end());
        tensor.payload.assign(count * sizeof(float), 0);
        tensors.push_back(std::move(tensor));
      };
      addZero("A1", {2, df::kFeatureWidth}, 2 * static_cast<std::size_t>(df::kFeatureWidth));
      addZero("B1", {df::kHiddenWidth, 2}, static_cast<std::size_t>(df::kHiddenWidth) * 2);
      addZero("A2", {2, df::kHiddenWidth}, 2 * static_cast<std::size_t>(df::kHiddenWidth));
      addZero("B2", {df::kLabelWidth, 2}, static_cast<std::size_t>(df::kLabelWidth) * 2);
    }
    const auto featureInput = Input::inlineBytes(encodeTensorBundle(tensors));
    const auto predictionInput = baseAdapter
      ? featureInput : reloaded.predictionInput(predictionModel, featureInput);
    RequestOptions predictionOptions;
    predictionOptions.timeout = std::chrono::milliseconds(120000);
    predictionOptions.ackTimeout = std::chrono::milliseconds(30000);
    predictionOptions.outputMode = "FULL";
    predictionOptions.providerNames = {providerIdentity};
    const auto handle = user.request(predictionModel, predictionInput, predictionOptions);
    const auto result = handle.result(std::chrono::milliseconds(120000));
    const auto bundle = decodeTensorBundle(result.payload);
    const NamedTensor* logits = nullptr;
    for (const auto& tensor : bundle)
      if (tensor.name == "logits")
        logits = &tensor;
    if (logits == nullptr)
      throw std::runtime_error("prediction result carries no logits tensor");
    const auto values = static_cast<std::size_t>(df::kSampleCapacity) *
                        static_cast<std::size_t>(df::kLabelWidth);
    if (logits->elementType != TensorElementType::Float32 ||
        logits->shape != Shape{df::kSampleCapacity, df::kLabelWidth} ||
        logits->payload.size() != values * sizeof(float))
      throw std::runtime_error("prediction output must be FP32 logits[32,10]");
    const auto offset = outcome.logits.size();
    const auto valid = count * static_cast<std::size_t>(df::kLabelWidth);
    outcome.logits.resize(offset + valid);
    std::memcpy(outcome.logits.data() + offset, logits->payload.data(), valid * sizeof(float));
    for (std::size_t i = offset; i < outcome.logits.size(); ++i) {
      if (!std::isfinite(outcome.logits[i]))
        throw std::runtime_error("non-finite logit at index " + std::to_string(i));
    }
  }
  // This path never sees the oracle. All observed metrics use returned FP32 logits.
  outcome.metrics = df::computeMetrics(toDouble(outcome.logits), df::holdoutLabels(samples));
  return outcome;
}

} // namespace detail

inline int
runPrepare(const DigitsPrepareOptions& options)
{
  using namespace detail;
  const auto root = absolutePath(options.workRoot);
  const auto dataDirectory = absolutePath(options.dataDirectory);
  const auto providerIdentities = options.providerIdentities.empty()
    ? std::vector<std::string>{"/ndnsf-di-training/provider"}
    : options.providerIdentities;
  const auto replicas = static_cast<std::uint64_t>(providerIdentities.size());
  if (replicas != 2)
    throw std::runtime_error("the handwritten-digit recipe fixes two roles (DP-2 and FedAvg-2)");
  const bool fedAvg = options.mode == "fedavg";
  if (options.mode != "sync-dp" && !fedAvg)
    throw std::runtime_error("--mode must be sync-dp or fedavg");

  const auto dataset = df::buildDigitsDataset(dataDirectory);
  const auto baseTraining = df::trainFrozenBase(dataset.base);
  const auto base = baseTraining.base;
  const auto adapter = df::initialAdapter();

  const auto modelsDirectory = root / "models";
  const auto catalogDirectory = root / "catalog";
  const auto shardRoot = root / "shards";
  const auto materialDirectory = root / "program-material";
  for (const auto& directory : {modelsDirectory, catalogDirectory, shardRoot, materialDirectory})
    std::filesystem::create_directories(directory);

  const auto training = writeSourceCatalog(modelsDirectory, "digits-train",
                                           "/ndnsf-di-training/digits/train",
                                           digitsTrainingModel(base));
  const auto prediction = writeSourceCatalog(modelsDirectory, "digits-predict",
                                             "/ndnsf-di-training/digits/predict",
                                             digitsPredictionModel(base));
  const auto trainingCatalogPath = catalogDirectory / "train-catalog.json";
  const auto predictionCatalogPath = catalogDirectory / "predict-catalog.json";
  writeFile(trainingCatalogPath, nativeCanonicalJson(training.catalog));
  writeFile(predictionCatalogPath, nativeCanonicalJson(prediction.catalog));

  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {df::kSampleCapacity, df::kFeatureWidth}},
                   {"Y", "float32", {df::kSampleCapacity, df::kLabelWidth}},
                   {"mask", "float32", {df::kSampleCapacity, 1}}};
  layout.lossOutput = "lossSum";
  layout.parameters = {
    {"A1", "grad_A1", "float32", {2, df::kFeatureWidth}, 0, "W0_1", "layer1", "A", 2, df::kLoraAlpha},
    {"B1", "grad_B1", "float32", {df::kHiddenWidth, 2}, 128, "W0_1", "layer1", "B", 2, df::kLoraAlpha},
    {"A2", "grad_A2", "float32", {2, df::kHiddenWidth}, 192, "W0_2", "layer2", "A", 2, df::kLoraAlpha},
    {"B2", "grad_B2", "float32", {df::kLabelWidth, 2}, 256, "W0_2", "layer2", "B", 2, df::kLoraAlpha}};
  layout.outputNames = {"lossSum", "grad_A1", "grad_B1", "grad_A2", "grad_B2"};
  layout.predictionInputs = {{"X", "float32", {df::kSampleCapacity, df::kFeatureWidth}}};
  layout.predictionOutputNames = {"logits"};
  layout.frozenInitializers = {"W0_1", "W0_2", "alpha_r"};
  layout.sampleCapacity = static_cast<std::uint64_t>(df::kSampleCapacity);

  const TrainingProgram program("train", "predict", layout,
                                {adapter.a1, adapter.b1, adapter.a2, adapter.b2});
  const auto trainingBytes = toBytes(readFile(modelsDirectory / "digits-train.onnx"));
  const auto predictionBytes = toBytes(readFile(modelsDirectory / "digits-predict.onnx"));
  const auto frozenBaseDigest = program.validateSource(trainingBytes, &predictionBytes);
  const auto material = encodeTrainingProgramMaterial(program);
  const auto materialPath = materialDirectory / (program.digest() + ".json");
  writeFile(materialPath, material);

  const std::vector<df::DigitsSample>* roleSamples[2] = {&dataset.role0, &dataset.role1};
  struct RoleShard
  {
    std::string id;
    std::string digest;
    std::filesystem::path path;
    std::uint64_t rows = 0;
  };
  std::vector<RoleShard> roleShards;
  for (std::uint64_t role = 0; role < 2; ++role) {
    const auto id = options.shardId + "-role" + std::to_string(role);
    const auto path = shardRoot / id / (options.shardVersion + ".shard");
    std::filesystem::create_directories(path.parent_path());
    std::string digest;
    writeShardFile(path, id, options.shardVersion, *roleSamples[role], digest);
    roleShards.push_back({id, digest, path,
                          static_cast<std::uint64_t>(roleSamples[role]->size())});
  }

  // Per-role step ranges: DP-2 has 30 global steps; role 0 reads 24 rows per
  // step and role 1 reads 19/19/18 rows per group of three. FedAvg-2 has no
  // per-step table; each role traverses its whole shard every round.
  std::vector<std::vector<std::pair<std::uint64_t, std::uint64_t>>> stepRanges(2);
  if (!fedAvg) {
    for (std::uint64_t step = 0; step < df::kDpSteps; ++step) {
      stepRanges[0].push_back({step * df::kRole0StepsPerGroup, df::kRole0StepsPerGroup});
      const auto group = step / 3;
      const auto position = step % 3;
      const auto begin = group * df::kRole1GroupSamples +
        (position == 0 ? 0 : position == 1 ? 19 : 38);
      stepRanges[1].push_back({begin, df::kRole1GroupCounts[position]});
    }
  }

  // Provider-local training configurations, same schema as the synthetic path.
  std::vector<std::filesystem::path> trainingConfigPaths;
  std::vector<std::filesystem::path> saveDirectories;
  std::vector<std::filesystem::path> cacheDirectories;
  std::vector<std::vector<std::string>> roleReceivers;
  for (std::uint64_t role = 0; role < 2; ++role) {
    const auto saveDirectory = root / ("provider-save-" + std::to_string(role));
    const auto providerCache = root / ("provider-artifact-cache-" + std::to_string(role));
    std::filesystem::create_directories(saveDirectory);
    std::filesystem::create_directories(providerCache);
    std::vector<std::string> receivers;
    if (fedAvg) {
      if (role == 0) receivers.push_back(providerIdentities[1]);
      else receivers.push_back(providerIdentities[0]);
    }
    else {
      receivers.push_back(providerIdentities[1 - role]);
    }
    std::sort(receivers.begin(), receivers.end());
    NativeTrainingOfferGrantV1 grant;
    grant.requesterIdentity = options.requesterIdentity;
    grant.programDigest = program.digest();
    grant.trainingSourceDigest = training.sourceDigest;
    grant.trainingGraphDigest = training.graphDigest;
    grant.shards = {{roleShards[role].id, options.shardVersion, roleShards[role].digest}};
    grant.updateReceivers = receivers;
    NativeJson permissions = NativeJson::array();
    permissions.push_back(nativeParseJson(grant.canonicalJson()));
    NativeJson trainingConfig = NativeJson::object();
    trainingConfig["schema"] = "ndnsf-di-local-training-config-v1";
    trainingConfig["shard_root"] = shardRoot.string();
    trainingConfig["save_dir"] = saveDirectory.string();
    trainingConfig["max_shard_samples"] = roleShards[role].rows;
    trainingConfig["max_shard_bytes"] = static_cast<std::uint64_t>(1U << 20);
    trainingConfig["max_program_material_bytes"] = static_cast<std::uint64_t>(1U << 20);
    trainingConfig["shard_permissions"] = permissions;
    trainingConfig["program_material_dir"] = materialDirectory.string();
    configureDecisionLog(trainingConfig, root, role);
    const auto trainingConfigPath = root / ("provider-training-" + std::to_string(role) + ".json");
    writeFile(trainingConfigPath, nativeCanonicalJson(trainingConfig));
    trainingConfigPaths.push_back(trainingConfigPath);
    saveDirectories.push_back(saveDirectory);
    cacheDirectories.push_back(providerCache);
    roleReceivers.push_back(std::move(receivers));
  }

  // Independent FP64 references: frozen base, initial adapter, the selected
  // strategy's exact result, every wrong variant and the base/adapter metrics.
  const auto initialState = df::stateFromAdapter(adapter);
  const df::DigitsState exactState = fedAvg
    ? df::fedAvgReference(base, adapter, dataset.role0, dataset.role1, df::FedAvgVariant::Exact)
    : df::dpReference(base, adapter, dataset.role0, dataset.role1, df::DpVariant::Exact);
  NativeJson alternatives = NativeJson::object();
  if (fedAvg) {
    alternatives = NativeJson{
      {"equal_weight_deltas", digitsParameterTableJson(df::fedAvgReference(
        base, adapter, dataset.role0, dataset.role1, df::FedAvgVariant::EqualWeightDeltas))},
      {"dropped_tail", digitsParameterTableJson(df::fedAvgReference(
        base, adapter, dataset.role0, dataset.role1, df::FedAvgVariant::DroppedTail))},
      {"missing_alpha", digitsParameterTableJson(df::fedAvgReference(
        base, adapter, dataset.role0, dataset.role1, df::FedAvgVariant::MissingAlpha))},
      {"frozen_w2", digitsParameterTableJson(df::fedAvgReference(
        base, adapter, dataset.role0, dataset.role1, df::FedAvgVariant::FrozenW2Backprop))},
      {"mean_composed_delta", digitsParameterTableJson(df::fedAvgReference(
        base, adapter, dataset.role0, dataset.role1, df::FedAvgVariant::MeanComposedDelta))}};
  }
  else {
    alternatives = NativeJson{
      {"per_role_mean", digitsParameterTableJson(df::dpReference(
        base, adapter, dataset.role0, dataset.role1, df::DpVariant::PerRoleMean))},
      {"foreign_shard", digitsParameterTableJson(df::dpReference(
        base, adapter, dataset.role0, dataset.role0, df::DpVariant::Exact))},
      {"missing_alpha", digitsParameterTableJson(df::dpReference(
        base, adapter, dataset.role0, dataset.role1, df::DpVariant::MissingAlpha))},
      {"frozen_w2", digitsParameterTableJson(df::dpReference(
        base, adapter, dataset.role0, dataset.role1, df::DpVariant::FrozenW2Backprop))}};
  }
  const NativeJson reference{
    {"schema", kReferenceSchema},
    {"dataset", "digits"},
    {"training_file_sha256", dataset.trainingSha256},
    {"test_file_sha256", dataset.testSha256},
    {"split", NativeJson{
       {"base_rows", dataset.base.size()},
       {"role0_rows", dataset.role0.size()},
       {"role1_rows", dataset.role1.size()},
       {"validation_rows", dataset.validation.size()},
       {"test_rows", dataset.test.size()},
       {"base_ids_digest", idsDigest(dataset.base)},
       {"role0_ids_digest", idsDigest(dataset.role0)},
       {"role1_ids_digest", idsDigest(dataset.role1)},
       {"validation_ids_digest", idsDigest(dataset.validation)},
       {"test_ids_digest", idsDigest(dataset.test)}}},
    {"base", NativeJson{{"w1", vectorJson(base.w1)}, {"w2", vectorJson(base.w2)},
                        {"train_ce_fp64", baseTraining.finalTrainCeFp64},
                        {"train_ce_fp32", baseTraining.finalTrainCeFp32}}},
    {"adapter_initial", digitsParameterTableJson(initialState)},
    {"strategy", fedAvg ? "fedavg" : "sync-dp"},
    {"steps", fedAvg ? std::uint64_t{0} : static_cast<std::uint64_t>(df::kDpSteps)},
    {"rounds", fedAvg ? static_cast<std::uint64_t>(df::kFedAvgRounds) : std::uint64_t{0}},
    {"parameters", digitsParameterTableJson(exactState)},
    {"alternatives", std::move(alternatives)},
    {"base_metrics", NativeJson{{"validation", metricsJson(metricsForState(
                        base, df::zeroState(), dataset.validation))},
                                {"test", metricsJson(metricsForState(
                        base, df::zeroState(), dataset.test))}}},
    {"metrics", NativeJson{{"validation", metricsJson(metricsForState(
                   base, exactState, dataset.validation))},
                           {"test", metricsJson(metricsForState(
                   base, exactState, dataset.test))}}}};
  const auto referencePath = root / "reference.json";
  writeFile(referencePath, nativeCanonicalJson(reference));

  // Held-out evaluation rows for the requester: the verifier must not read the
  // training tables. The training rows stay in the Provider shards only.
  const NativeJson heldout{
    {"schema", "ndnsf-di-training-heldout-v1"},
    {"training_file_sha256", dataset.trainingSha256},
    {"test_file_sha256", dataset.testSha256},
    {"validation", heldoutSamplesJson(dataset.validation)},
    {"test", heldoutSamplesJson(dataset.test)}};
  const auto heldoutPath = root / "heldout.json";
  const auto heldoutWire = nativeCanonicalJson(heldout);
  writeFile(heldoutPath, heldoutWire);

  NativeJson roleRows = NativeJson::array();
  for (std::uint64_t role = 0; role < 2; ++role) {
    NativeJson ranges = NativeJson::array();
    for (const auto& range : stepRanges[role])
      ranges.push_back(NativeJson{{"begin", range.first}, {"count", range.second}});
    NativeJson receivers = NativeJson::array();
    for (const auto& receiver : roleReceivers[role])
      receivers.push_back(receiver);
    roleRows.push_back(NativeJson{
      {"role_index", role},
      {"provider_identity", providerIdentities[role]},
      {"shard", {{"id", roleShards[role].id}, {"version", options.shardVersion},
                 {"digest", roleShards[role].digest}, {"rows", roleShards[role].rows},
                 {"path", roleShards[role].path.string()}}},
      {"training_config", trainingConfigPaths[role].string()},
      {"save_dir", saveDirectories[role].string()},
      {"artifact_cache_dir", cacheDirectories[role].string()},
      {"update_receivers", receivers},
      {"step_ranges", ranges}});
  }
  const NativeJson manifest{
    {"schema", kManifestSchema},
    {"dataset", "digits"},
    {"training_model_key", "train"},
    {"prediction_model_key", "predict"},
    {"program_canonical_json", program.canonicalJson()},
    {"program_digest", program.digest()},
    {"layout_digest", program.layoutDigest()},
    {"initializer_digest", program.initializerDigest()},
    {"frozen_base_digest", frozenBaseDigest},
    {"training_source_digest", training.sourceDigest},
    {"training_graph_digest", training.graphDigest},
    {"prediction_source_digest", prediction.sourceDigest},
    {"prediction_graph_digest", prediction.graphDigest},
    {"training_catalog", trainingCatalogPath.string()},
    {"prediction_catalog", predictionCatalogPath.string()},
    {"training_model_file", (modelsDirectory / "digits-train.onnx").string()},
    {"prediction_model_file", (modelsDirectory / "digits-predict.onnx").string()},
    {"program_material", materialPath.string()},
    {"reference", referencePath.string()},
    {"heldout", heldoutPath.string()},
    {"heldout_digest", nativePlanningDigest(heldoutWire)},
    {"provider_training_config", trainingConfigPaths.front().string()},
    {"shard", {{"id", roleShards.front().id}, {"version", options.shardVersion},
               {"digest", roleShards.front().digest}, {"rows", roleShards.front().rows},
               {"path", roleShards.front().path.string()}}},
    {"geometry", {{"feature_width", static_cast<std::uint64_t>(df::kFeatureWidth)},
                  {"label_width", static_cast<std::uint64_t>(df::kLabelWidth)},
                  {"sample_capacity", static_cast<std::uint64_t>(df::kSampleCapacity)},
                  {"batch_rows", static_cast<std::uint64_t>(df::kBatchRows)}}},
    {"requester_identity", options.requesterIdentity},
    {"provider_identity", providerIdentities.front()},
    {"replicas", replicas},
    {"mode", fedAvg ? "fedavg" : "sync-dp"},
    {"layout_steps", fedAvg ? std::uint64_t{0} : static_cast<std::uint64_t>(df::kDpSteps)},
    {"layout_rounds", fedAvg ? static_cast<std::uint64_t>(df::kFedAvgRounds) : std::uint64_t{0}},
    {"roles", roleRows},
    {"supported_steps", NativeJson::array()},
    {"supported_rounds", NativeJson::array()}};
  const auto manifestPath = root / "probe-manifest.json";
  writeFile(manifestPath, nativeCanonicalJson(manifest));

  std::cout << "PHASE prepare\n";
  std::cout << "DATASET digits\n";
  std::cout << "TRAINING_FILE_SHA256 " << dataset.trainingSha256 << "\n";
  std::cout << "TEST_FILE_SHA256 " << dataset.testSha256 << "\n";
  std::cout << "SPLIT base=" << dataset.base.size() << " role0=" << dataset.role0.size()
            << " role1=" << dataset.role1.size() << " validation=" << dataset.validation.size()
            << " test=" << dataset.test.size() << "\n";
  std::cout << "BASE_TRAIN_CE_FP64 " << baseTraining.finalTrainCeFp64 << "\n";
  std::cout << "BASE_TRAIN_CE_FP32 " << baseTraining.finalTrainCeFp32 << "\n";
  std::cout << "WORK_ROOT " << root.string() << "\n";
  std::cout << "PROGRAM_DIGEST " << program.digest() << "\n";
  std::cout << "LAYOUT_DIGEST " << program.layoutDigest() << "\n";
  std::cout << "INITIALIZER_DIGEST " << program.initializerDigest() << "\n";
  std::cout << "FROZEN_BASE_DIGEST " << frozenBaseDigest << "\n";
  std::cout << "TRAINING_SOURCE_DIGEST " << training.sourceDigest << "\n";
  std::cout << "TRAINING_GRAPH_DIGEST " << training.graphDigest << "\n";
  std::cout << "PREDICTION_SOURCE_DIGEST " << prediction.sourceDigest << "\n";
  std::cout << "PREDICTION_GRAPH_DIGEST " << prediction.graphDigest << "\n";
  std::cout << "SHARD id=" << roleShards.front().id << " version=" << options.shardVersion
            << " rows=" << roleShards.front().rows << " digest=" << roleShards.front().digest
            << "\n";
  std::cout << "REQUESTER_IDENTITY " << options.requesterIdentity << "\n";
  std::cout << "PROVIDER_IDENTITY " << providerIdentities.front() << "\n";
  std::cout << "REPLICAS " << replicas << "\n";
  std::cout << "LAYOUT_STEPS " << (fedAvg ? std::uint64_t{0} : static_cast<std::uint64_t>(df::kDpSteps))
            << "\n";
  std::cout << "MODE " << (fedAvg ? "fedavg" : "sync-dp") << "\n";
  std::cout << "LAYOUT_ROUNDS "
            << (fedAvg ? static_cast<std::uint64_t>(df::kFedAvgRounds) : std::uint64_t{0}) << "\n";
  std::cout << "MANIFEST " << manifestPath.string() << "\n";
  std::cout << "REFERENCE " << referencePath.string() << "\n";
  std::cout << "PROVIDER_ARG --config <orchestration-supplied local-provider.json>\n";
  std::cout << "PROVIDER_ARG --serve\n";
  std::cout << "PROVIDER_ARG --selection-provisioned\n";
  std::cout << "PROVIDER_ARG --selection-offer-key-file <orchestration-supplied ed25519.pem>\n";
  std::cout << "PROVIDER_ARG --offer-backend onnxruntime-cpu\n";
  std::cout << "PROVIDER_ARG --tensor-auth ecdsa-manifest\n";
  for (std::uint64_t role = 0; role < 2; ++role) {
    std::string receivers;
    for (const auto& receiver : roleReceivers[role]) {
      if (!receivers.empty()) receivers += ",";
      receivers += receiver;
    }
    if (receivers.empty()) receivers = "none";
    std::cout << "PROVIDER_ROLE role=" << role
              << " identity=" << providerIdentities[role]
              << " shard_id=" << roleShards[role].id
              << " shard_version=" << options.shardVersion
              << " shard_digest=" << roleShards[role].digest
              << " rows=" << roleShards[role].rows
              << " update_receivers=" << receivers
              << " training_config=" << trainingConfigPaths[role].string()
              << " save_dir=" << saveDirectories[role].string()
              << " artifact_cache_dir=" << cacheDirectories[role].string() << "\n";
    std::cout << "PROVIDER_ARG_ROLE " << role << " " << providerIdentities[role]
              << " --training-config " << trainingConfigPaths[role].string()
              << " --artifact-cache-dir " << cacheDirectories[role].string() << "\n";
    std::cout << "SHARD_ROLE role=" << role << " id=" << roleShards[role].id
              << " version=" << options.shardVersion << " rows=" << roleShards[role].rows
              << " digest=" << roleShards[role].digest << "\n";
  }
  std::cout << "PROVIDER_NOTE --selection-provisioned implies --serve, provisioning and the "
               "execution lease; --training-config requires it\n";
  std::cout << "PROVIDER_NOTE every Provider identity needs its own --config, credential home, "
               "offer key and recipient key; the probe prints only the training arguments\n";
  std::cout << "CONTROLLER_GRANT_SERVICE " << EXECUTION_LEASE_SERVICE_NAME << "\n";
  std::cout << "CONTROLLER_NOTE the Controller policy must grant this service to the Provider "
               "identity and to the requester identity, in addition to the served service\n";
  std::cout << "VERIFY_COMMAND di-training-probe verify --work-root " << root.string()
            << " --requester-config <deployment requester.json>"
            << (fedAvg ? " --mode fedavg --rounds 3" : " --steps 30")
            << " --replicas 2 --dataset digits\n";
  std::cout << "PHASE prepare DONE\n";
  return 0;
}

inline int
runVerify(const DigitsVerifyOptions& options)
{
  using namespace detail;
  Report report;
  const auto root = absolutePath(options.workRoot);
  const auto manifest = nativeParseJson(readFile(root / "probe-manifest.json"));
  if (manifest.value("schema", std::string{}) != kManifestSchema)
    throw std::runtime_error("probe manifest schema is not " + std::string(kManifestSchema));
  if (manifest.value("dataset", std::string{}) != "digits")
    throw std::runtime_error("this work root was not prepared for --dataset digits");
  const auto providerIdentity = manifest.value("provider_identity", std::string{});
  if (providerIdentity.empty())
    throw std::runtime_error("probe manifest carries no provider identity");
  const bool fedAvg = options.mode == "fedavg";
  if (options.mode != "sync-dp" && !fedAvg)
    throw std::runtime_error("--mode must be sync-dp or fedavg");
  if (options.replicas != 2)
    throw std::runtime_error("the handwritten-digit recipe fixes two roles");
  const auto expectedVersion = fedAvg ? static_cast<std::uint64_t>(df::kFedAvgRounds)
                                      : static_cast<std::uint64_t>(df::kDpSteps);
  if (fedAvg && options.rounds != expectedVersion)
    throw std::runtime_error("the handwritten-digit FedAvg recipe fixes 3 rounds");
  if (!fedAvg && options.steps != expectedVersion)
    throw std::runtime_error("the handwritten-digit DP recipe fixes 30 steps");
  const auto roles = fedAvg ? manifestFedAvgRoles(manifest, 2, expectedVersion)
                            : manifestRoles(manifest, 2, expectedVersion);
  // The verifier never reads the training tables: prepare wrote the held-out
  // validation and test rows to heldout.json and the Provider shards hold the
  // training rows. Requester holds only references, the prepared model and
  // these evaluation samples.
  const auto reference = nativeParseJson(readFile(manifest.at("reference").get<std::string>()));
  if (reference.value("schema", std::string{}) != kReferenceSchema)
    throw std::runtime_error("probe reference schema is not " + std::string(kReferenceSchema));
  if (reference.value("dataset", std::string{}) != "digits")
    throw std::runtime_error("the probe reference is not the handwritten-digit reference");
  const auto program = TrainingProgram::fromCanonicalJson(
    manifest.at("program_canonical_json").get<std::string>());
  if (program.layout().parameters.size() != 4 ||
      program.layout().parameterCount() != df::kTrainableParameters)
    throw std::runtime_error("the handwritten-digit program does not carry the 276 trainable factors");

  readHoldout(root, manifest, reference, report);

  const auto base = df::DigitsBase{
    [&] { std::vector<float> w; for (const auto v : detail::vectorFromJson(
            reference.at("base").at("w1"))) w.push_back(static_cast<float>(v)); return w; }(),
    [&] { std::vector<float> w; for (const auto v : detail::vectorFromJson(
            reference.at("base").at("w2"))) w.push_back(static_cast<float>(v)); return w; }()};

  const auto temporary = root / "verify-tmp";
  std::filesystem::remove_all(temporary);
  std::filesystem::create_directories(temporary);
  struct TemporaryGuard
  {
    std::filesystem::path path;
    ~TemporaryGuard()
    {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } guard{temporary};

  const auto trainingCatalog = nativeParseJson(readFile(manifest.at("training_catalog")));
  const auto predictionCatalog = nativeParseJson(readFile(manifest.at("prediction_catalog")));
  const auto trainingConfig = writeDerivedRequesterConfig(
    options.requesterConfig, trainingCatalog, temporary / "requester-train.json");
  const auto predictionConfig = writeDerivedRequesterConfig(
    options.requesterConfig, predictionCatalog, temporary / "requester-predict.json");
  const auto primaryConfig = writeDerivedRequesterConfig(
    options.requesterConfig, predictionCatalog, temporary / "requester-primary.json");
  RuntimeConfig config;
  config.nativeConfigPath = primaryConfig.string();
  config.models.push_back({"train", trainingConfig.string()});
  config.models.push_back({"predict", predictionConfig.string()});
  config.maxPreparedBytes = 128U * 1024U * 1024U;
  config.preparationJobTimeout = std::chrono::seconds(120);
  if (options.placement == "fixed") {
    std::map<std::string, std::string> providerByRole;
    for (std::size_t index = 0; index < roles.size(); ++index)
      providerByRole.emplace("trainer-" + std::to_string(index), roles[index].providerIdentity);
    config.fixedPlacementStrategy =
      std::make_shared<NativeFixedProviderPlacement>(std::move(providerByRole));
  }
  auto runtime = Runtime::open(std::move(config));
  auto user = runtime->user();

  const auto prepared = user.prepareTraining(program, PrepareOptions{});
  report.check("prepare-training", prepared.trainingBinding().has_value(),
               "prepared model carries no training binding");

  TrainingSpec spec;
  spec.mode = fedAvg ? TrainingReplicaMode::FedAvg : TrainingReplicaMode::SyncDp;
  spec.replicas = 2;
  spec.optimizer.kind = TrainingOptimizerKind::Sgd;
  spec.optimizer.learningRate = df::kLearningRate;
  spec.maxResultBytes = 1U << 20;
  std::uint64_t accumulation = 1;
  for (std::size_t index = 0; index < roles.size(); ++index) {
    TrainingRoleAssignment role;
    role.roleIndex = index;
    role.shard = {roles[index].shardId, roles[index].shardVersion, roles[index].shardDigest,
                  0, roles[index].rows, static_cast<std::uint64_t>(df::kBatchRows)};
    spec.roles.push_back(role);
  }
  if (fedAvg) {
    spec.rounds = expectedVersion;
    spec.accumulation = 1;
  }
  else {
    for (std::uint64_t step = 0; step < expectedVersion; ++step) {
      TrainingStepAssignment assignment;
      assignment.stepIndex = step;
      for (std::size_t index = 0; index < roles.size(); ++index) {
        const auto& range = roles[index].stepRanges[step];
        TrainingStepRoleRange entry;
        entry.roleIndex = index;
        entry.range = {roles[index].shardId, roles[index].shardVersion,
                       roles[index].shardDigest, range.first, range.second,
                       static_cast<std::uint64_t>(df::kBatchRows)};
        assignment.ranges.push_back(entry);
        accumulation = std::max(accumulation,
          (range.second + df::kBatchRows - 1) / df::kBatchRows);
      }
      spec.steps.push_back(assignment);
    }
    spec.accumulation = accumulation;
  }

  TrainingRequest request{prepared, spec, NativeRequestOptions{}, nullptr};
  request.options.timeoutMs = 600000;
  request.options.ackTimeoutMs = 30000;
  request.options.outputMode = "FULL";
  for (const auto& role : roles)
    request.options.providerNames.push_back(ndn::Name(role.providerIdentity));
  if (options.placement == "fixed") {
    request.placement = runtime->placementStrategy("native-fixed-provider-map");
    report.check("fixed-placement-strategy", request.placement != nullptr,
                 "the fixed placement strategy was not registered");
  }

  const auto submittedAt = std::chrono::steady_clock::now();
  const auto handle = user.request(std::move(request));
  // Sample the public progress view while the 30-step or 3-round run executes.
  // The training progress overlay is refreshed on a bounded interval, so the
  // samples show the committed global count growing toward the sealed total.
  std::uint64_t observedCompleted = 0;
  std::uint64_t observedTotal = 0;
  bool observedCompletedKnown = false;
  bool observedTotalKnown = false;
  std::set<int> observedPhases;
  std::atomic<bool> progressStop{false};
  std::thread progressThread([&] {
    while (!progressStop.load()) {
      try {
        const auto snapshot = handle.progress();
        observedPhases.insert(static_cast<int>(snapshot.phase));
        if (snapshot.completed.has_value()) {
          observedCompletedKnown = true;
          observedCompleted = std::max(observedCompleted, *snapshot.completed);
        }
        if (snapshot.total.has_value()) {
          observedTotalKnown = true;
          observedTotal = std::max(observedTotal, *snapshot.total);
        }
      }
      catch (...) {
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  });
  const auto result = [&] {
    try {
      return handle.result(std::chrono::milliseconds(600000));
    }
    catch (...) {
      progressStop.store(true);
      progressThread.join();
      throw;
    }
  }();
  const auto trainingUs = std::chrono::duration_cast<std::chrono::microseconds>(
    std::chrono::steady_clock::now() - submittedAt).count();
  progressStop.store(true);
  progressThread.join();
  const auto trained = result.training();
  report.note("training-us=" + std::to_string(trainingUs));
  report.note("training-request-id=" + trained.requestId);
  {
    const auto terminal = handle.progress();
    std::ostringstream line;
    line << "observedCompleted="
         << (observedCompletedKnown ? std::to_string(observedCompleted) : std::string("unknown"))
         << " observedTotal="
         << (observedTotalKnown ? std::to_string(observedTotal) : std::string("unknown"))
         << " terminalCompleted="
         << (terminal.completed.has_value() ? std::to_string(*terminal.completed)
                                            : std::string("unknown"))
         << " terminalTotal="
         << (terminal.total.has_value() ? std::to_string(*terminal.total) : std::string("unknown"))
         << " terminalPhase=" << static_cast<int>(terminal.phase) << " phases=";
    for (const auto phase : observedPhases)
      line << phase << ",";
    report.note("progress " + line.str());
  }
  report.check(fedAvg ? "committed-rounds" : "committed-steps",
               trained.finalVersion == expectedVersion,
               "final version " + std::to_string(trained.finalVersion) + " differs from " +
               std::to_string(expectedVersion));
  report.check("member-count", trained.memberCount == 2,
               "member count " + std::to_string(trained.memberCount) + " differs from 2");
  {
    // The public progress view must report the committed global work: the
    // terminal snapshot carries the sealed total as both completed and total,
    // and no earlier sample may exceed the committed version.
    const auto terminal = handle.progress();
    const auto consistent =
      (!observedCompletedKnown || observedCompleted <= expectedVersion) &&
      (!observedTotalKnown || observedTotal == expectedVersion) &&
      terminal.completed.has_value() && *terminal.completed == expectedVersion &&
      terminal.total.has_value() && *terminal.total == expectedVersion;
    report.check("progress-updates-consistent", consistent,
                 "observed progress is inconsistent with the committed version: "
                 "observedCompleted=" +
                 (observedCompletedKnown ? std::to_string(observedCompleted)
                                         : std::string("unknown")) +
                 " terminalCompleted=" +
                 (terminal.completed.has_value() ? std::to_string(*terminal.completed)
                                                 : std::string("unknown")) +
                 " terminalTotal=" +
                 (terminal.total.has_value() ? std::to_string(*terminal.total)
                                             : std::string("unknown")) +
                 " expected=" + std::to_string(expectedVersion));
  }

  const auto resultPath = temporary / "training-result.bin";
  writeFile(resultPath, std::string(result.payload.begin(), result.payload.end()));
  const auto expectedDigest = nativePlanningDigest(result.payload.data(), result.payload.size());
  const auto reloaded = TrainingResult::load(resultPath, program, expectedDigest);
  report.check("result-reload", true, "");

  std::vector<std::string> layoutNames;
  for (const auto& parameter : program.layout().parameters)
    layoutNames.push_back(parameter.name);
  std::vector<std::string> resultNames;
  for (const auto& parameter : reloaded.parameters)
    resultNames.push_back(parameter.name);
  report.check("trainable-parameters-only", resultNames == layoutNames,
               "result parameters differ from the trainable layout");
  std::size_t trainableBytes = 0;
  for (const auto& parameter : reloaded.parameters)
    trainableBytes += parameter.values.size() * sizeof(float);
  report.check("trainable-bytes", trainableBytes == df::kTrainableBytes,
               "the result does not carry exactly 1104 bytes of FP32 parameters");
  report.note("trainable-bytes=" + std::to_string(trainableBytes));

  std::map<std::string, std::vector<double>> expectedParameters;
  for (const auto& parameter : reference.at("parameters"))
    expectedParameters[parameter.at("name").get<std::string>()] =
      parameter.at("values").get<std::vector<double>>();
  for (const auto& parameter : reloaded.parameters) {
    const auto found = expectedParameters.find(parameter.name);
    if (found == expectedParameters.end()) {
      report.check("parameter-" + parameter.name, false, "reference has no such parameter");
      continue;
    }
    const auto violation = firstViolation(parameter.values, found->second, kAccumulatedAtol,
                                          kAccumulatedRtol, parameter.name);
    report.check("parameter-" + parameter.name, !violation.has_value(),
                 violation.value_or(""));
  }

  // Each layer must learn both factors.
  for (const auto& entry : reference.at("adapter_initial")) {
    const auto name = entry.at("name").get<std::string>();
    const auto before = entry.at("values").get<std::vector<float>>();
    const auto after = std::find_if(reloaded.parameters.begin(), reloaded.parameters.end(),
      [&] (const auto& parameter) { return parameter.name == name; });
    report.check("lora-moved-" + name,
                 after != reloaded.parameters.end() && before != after->values,
                 name + " did not move from its initial values");
  }

  // Both the training and prediction graphs must retain the exact FP32 base.
  {
    for (const std::string kind : {"training", "prediction"}) {
      onnx::ModelProto graph;
      const auto bytes = readFile(manifest.at(kind + "_model_file").get<std::string>());
      if (!graph.ParseFromString(bytes))
        throw std::runtime_error("cannot parse " + kind + " graph");
      const auto matches = [&] (const std::string& name, const std::vector<float>& expected) {
        for (const auto& initializer : graph.graph().initializer()) {
          if (initializer.name() == name)
            return static_cast<std::size_t>(initializer.float_data_size()) == expected.size() &&
                   std::memcmp(initializer.float_data().data(), expected.data(),
                               expected.size() * sizeof(float)) == 0;
        }
        return false;
      };
      report.check("frozen-base-bytes-" + kind,
                   base.w1.size() + base.w2.size() == df::kBaseParameters &&
                   matches("W0_1", base.w1) && matches("W0_2", base.w2),
                   kind + " graph differs from the prepared FP32 base");
    }
    report.check("frozen-base-digest",
                 trained.frozenBaseDigest == manifest.at("frozen_base_digest").get<std::string>(),
                 "result frozen base digest " + trained.frozenBaseDigest +
                 " differs from the prepared " +
                 manifest.at("frozen_base_digest").get<std::string>());
    report.check("frozen-base-not-in-result",
                 resultNames.size() == 4 &&
                 std::none_of(resultNames.begin(), resultNames.end(),
                   [] (const std::string& name) { return name == "W0_1" || name == "W0_2"; }),
                 "the result exposes a frozen base initializer as a trained parameter");
  }

  // Sealed plan identity and role isolation.
  const auto parameterByteSizes = [&program, &prepared] () {
    const auto& binding = *prepared.trainingBinding();
    std::vector<std::uint64_t> sizes;
    for (const auto& name : binding.inputPorts) {
      if (name == TRAINING_FEATURES_INPUT || name == TRAINING_LABELS_INPUT ||
          name == TRAINING_MASK_INPUT)
        continue;
      const auto found = std::find_if(program.layout().parameters.begin(),
        program.layout().parameters.end(),
        [&name] (const TrainingParameterPort& port) { return port.name == name; });
      if (found == program.layout().parameters.end())
        throw std::runtime_error("prepared training port " + name +
                                 " is not a trainable layout parameter");
      std::uint64_t elements = 1;
      for (const auto dimension : found->shape)
        elements *= static_cast<std::uint64_t>(dimension);
      sizes.push_back(elements * sizeof(float));
    }
    return sizes;
  }();
  {
    const auto& binding = *prepared.trainingBinding();
    const auto plan = buildNativeTrainingPlanV1(spec,
      nativeTrainingGeometryFromLayout(program.layout()), binding.programDigest,
      binding.layoutDigest, binding.initializerDigest, binding.frozenBaseDigest,
      binding.trainingSourceDigest, binding.trainingGraphDigest, parameterByteSizes);
    const auto expectedPlanDigest =
      nativePlanningDigest(nativeCanonicalJson(plan.canonicalJson()));
    report.check("digits-sealed-plan", trained.planDigest == expectedPlanDigest,
                 "result plan digest " + trained.planDigest +
                 " differs from the plan this request sealed " + expectedPlanDigest);
    const auto planRoles = plan.roles();
    bool roleNamesMatch = planRoles.size() == 2;
    for (std::size_t index = 0; roleNamesMatch && index < planRoles.size(); ++index)
      roleNamesMatch = planRoles[index] == "trainer-" + std::to_string(index);
    report.check("digits-sealed-roles", roleNamesMatch,
                 "sealed role names are not trainer-0..trainer-1");
    std::string isolationBoundary;
    for (std::size_t index = 0; index < roles.size() && isolationBoundary.empty(); ++index) {
      const auto roleBinding = nativeTrainingRoleBindingFor(plan, index);
      const std::vector<NativeTrainingShardIdentityV1> expected{
        {roles[index].shardId, roles[index].shardVersion, roles[index].shardDigest}};
      if (roleBinding.shards != expected)
        isolationBoundary = "role " + std::to_string(index) + " is authorized for " +
          std::to_string(roleBinding.shards.size()) + " shard identities instead of exactly its own";
    }
    report.check("digits-role-own-shard", isolationBoundary.empty(), isolationBoundary);
  }

  // Wrong-strategy alternatives: the delivered result must sit outside the
  // tolerance of every wrong computation prepared in reference.json.
  {
    const auto& alternatives = reference.at("alternatives");
    std::vector<std::string> keys;
    if (fedAvg)
      keys = {"equal_weight_deltas", "dropped_tail", "missing_alpha", "frozen_w2",
              "mean_composed_delta"};
    else
      keys = {"per_role_mean", "foreign_shard", "missing_alpha", "frozen_w2"};
    for (const auto& key : keys) {
      std::map<std::string, std::vector<double>> alternative;
      for (const auto& parameter : alternatives.at(key))
        alternative[parameter.at("name").get<std::string>()] =
          parameter.at("values").get<std::vector<double>>();
      std::string divergence;
      for (const auto& parameter : reloaded.parameters) {
        const auto found = alternative.find(parameter.name);
        if (found == alternative.end()) continue;
        const auto violation = firstViolation(parameter.values, found->second, kAccumulatedAtol,
                                              kAccumulatedRtol, parameter.name);
        if (violation) {
          divergence = *violation;
          break;
        }
      }
      report.check((fedAvg ? "fedavg-not-" : "dp-not-") + key, !divergence.empty(),
                   "the delivered result is indistinguishable from the " + key + " alternative");
      if (!divergence.empty())
        report.note((fedAvg ? "fedavg-not-" : "dp-not-") + key + " first-divergence=" +
                    divergence);
    }
  }

  // Persist the encoded result for the new evaluation process. The expected
  // digest is kept beside it by this process; the child never trusts a digest
  // reported inside the file.
  const auto resultDirectory = root / "result";
  std::filesystem::remove_all(resultDirectory);
  std::filesystem::create_directories(resultDirectory);
  const auto savedResultPath = resultDirectory / "training-result.bin";
  writeFile(savedResultPath, std::string(result.payload.begin(), result.payload.end()));
  writeFile(resultDirectory / "expected-digest.txt", expectedDigest + "\n");

  // Negative cases: a tampered file and a wrong expected digest are rejected.
  {
    const auto tamperedPath = temporary / "training-result-tampered.bin";
    auto tampered = result.payload;
    tampered[tampered.size() / 2] ^= 0x5a;
    writeFile(tamperedPath, std::string(tampered.begin(), tampered.end()));
    bool rejected = false;
    std::string boundary;
    try {
      TrainingResult::load(tamperedPath, program, expectedDigest);
    }
    catch (const std::exception& error) {
      rejected = true;
      boundary = describe(error);
    }
    report.check("reject-tampered-result", rejected, boundary);
    if (rejected)
      report.note("reject-tampered-result boundary=" + boundary);
  }
  {
    bool rejected = false;
    std::string boundary;
    try {
      TrainingResult::load(resultPath, program, nativePlanningDigest("wrong-expected-digest"));
    }
    catch (const std::exception& error) {
      rejected = true;
      boundary = describe(error);
    }
    report.check("reject-wrong-expected-digest", rejected, boundary);
    if (rejected)
      report.note("reject-wrong-expected-digest boundary=" + boundary);
  }

  // Evaluation runs in a separate `evaluate` process started by the host
  // orchestration after this verifier exits, so the training Runtime and its
  // NDN Face are fully closed first and the evaluation process shares no
  // inherited Face socket with it. This process only reports that the result
  // and its expected digest were saved for that process.
  runtime->close();
  runtime->drain(std::chrono::milliseconds(30000));
  report.note("evaluation deferred to a separate evaluate process; saved result=" +
              savedResultPath.string() + " expected-digest=" + expectedDigest);
  return report.finish();
}

/** New-process evaluation: TrainingResult::load against the caller-kept digest,
 *  then base and reloaded-adapter prediction over validation and test. The
 *  training tables are never read here; only heldout.json, the prepared graphs
 *  and the saved result are. */
inline int
runEvaluate(const DigitsEvaluateOptions& options)
{
  using namespace detail;
  Report report;
  const auto root = absolutePath(options.workRoot);
  const auto manifest = nativeParseJson(readFile(root / "probe-manifest.json"));
  if (manifest.value("schema", std::string{}) != kManifestSchema)
    throw std::runtime_error("probe manifest schema is not " + std::string(kManifestSchema));
  if (manifest.value("dataset", std::string{}) != "digits")
    throw std::runtime_error("this work root was not prepared for --dataset digits");
  const auto providerIdentity = manifest.value("provider_identity", std::string{});
  if (providerIdentity.empty())
    throw std::runtime_error("probe manifest carries no provider identity");
  const auto reference = nativeParseJson(readFile(manifest.at("reference").get<std::string>()));
  const auto [validation, test] = readHoldout(root, manifest, reference, report);
  const auto program = TrainingProgram::fromCanonicalJson(
    manifest.at("program_canonical_json").get<std::string>());
  const auto base = df::DigitsBase{
    [&] { std::vector<float> w; for (const auto v : vectorFromJson(
            reference.at("base").at("w1"))) w.push_back(static_cast<float>(v)); return w; }(),
    [&] { std::vector<float> w; for (const auto v : vectorFromJson(
            reference.at("base").at("w2"))) w.push_back(static_cast<float>(v)); return w; }()};
  const auto expectedState = stateFromJson(reference.at("parameters"));
  const auto expectedBaseMetrics = reference.at("base_metrics");
  const auto expectedMetrics = reference.at("metrics");

  const auto resultDirectory = root / "result";
  const auto savedResultPath = resultDirectory / "training-result.bin";
  const auto expectedDigest =
    readFile(resultDirectory / "expected-digest.txt");
  std::string expectedTrimmed = expectedDigest;
  while (!expectedTrimmed.empty() &&
         (expectedTrimmed.back() == '\n' || expectedTrimmed.back() == '\r'))
    expectedTrimmed.pop_back();
  TrainingResult reloaded;
  try {
    reloaded = TrainingResult::load(savedResultPath, program, expectedTrimmed);
  }
  catch (const std::exception& error) {
    report.check("new-process-result-load", false, describe(error));
    return report.finish();
  }
  report.check("new-process-result-load", true, "");

  const auto temporary = root / "evaluate-tmp";
  std::filesystem::remove_all(temporary);
  std::filesystem::create_directories(temporary);
  struct TemporaryGuard
  {
    std::filesystem::path path;
    ~TemporaryGuard()
    {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } guard{temporary};

  const auto predictionCatalog = nativeParseJson(readFile(manifest.at("prediction_catalog")));
  const auto predictionConfig = writeDerivedRequesterConfig(
    options.requesterConfig, predictionCatalog, temporary / "requester-predict.json");
  const auto primaryConfig = writeDerivedRequesterConfig(
    options.requesterConfig, predictionCatalog, temporary / "requester-primary.json");
  RuntimeConfig config;
  config.nativeConfigPath = primaryConfig.string();
  config.models.push_back({"predict", predictionConfig.string()});
  config.maxPreparedBytes = 128U * 1024U * 1024U;
  config.preparationJobTimeout = std::chrono::seconds(120);
  auto runtime = Runtime::open(std::move(config));
  auto user = runtime->user();
  const auto predictionModel = user.prepare("predict", PrepareOptions{});

  const auto evaluate = [&] (const std::string& splitName,
                             const std::vector<df::DigitsSample>& samples,
                             const NativeJson& referenceMetrics, bool baseAdapter,
                             const df::DigitsState& expectedStateForLogits,
                             EvaluationOutcome& outcome) {
    const auto expectedLogits = logitsForState(base, expectedStateForLogits, samples);
    outcome = evaluateHoldout(user, predictionModel, providerIdentity, samples,
                              reloaded, baseAdapter);
    const auto violation = firstViolation(outcome.logits, expectedLogits, kAccumulatedAtol,
                                          kAccumulatedRtol, "logits");
    report.check("prediction-logits-" + splitName + (baseAdapter ? "-base" : "-adapter"),
                 !violation, violation.value_or(""));
    const auto referenceCe = referenceMetrics.at("cross_entropy").get<double>();
    const auto referenceAccuracy = referenceMetrics.at("accuracy").get<double>();
    const auto ceOk = std::abs(outcome.metrics.crossEntropy - referenceCe) <= 1e-4;
    const auto accuracyOk = std::abs(outcome.metrics.accuracy - referenceAccuracy) <=
                            1.0 / static_cast<double>(samples.size()) + 1e-12;
    report.check("prediction-metrics-" + splitName + (baseAdapter ? "-base" : "-adapter"),
                 ceOk && accuracyOk && outcome.metrics.rows == samples.size(),
                 "metrics differ from the FP64 reference: ce=" +
                 std::to_string(outcome.metrics.crossEntropy) + " vs " +
                 std::to_string(referenceCe) + " accuracy=" +
                 std::to_string(outcome.metrics.accuracy) + " vs " +
                 std::to_string(referenceAccuracy));
  };
  EvaluationOutcome baseValidation;
  EvaluationOutcome baseTest;
  EvaluationOutcome adapterValidation;
  EvaluationOutcome adapterTest;
  const auto baseState = df::zeroState();
  evaluate("validation", validation, expectedBaseMetrics.at("validation"), true,
           baseState, baseValidation);
  evaluate("test", test, expectedBaseMetrics.at("test"), true,
           baseState, baseTest);
  evaluate("validation", validation, expectedMetrics.at("validation"), false,
           expectedState, adapterValidation);
  evaluate("test", test, expectedMetrics.at("test"), false,
           expectedState, adapterTest);

  const auto reportMetrics = [&] (const std::string& label, const df::DigitsMetrics& metrics) {
    std::ostringstream line;
    line.precision(17);
    line << label << " rows=" << metrics.rows << " ce=" << metrics.crossEntropy
         << " accuracy=" << metrics.accuracy << " correct=[";
    for (std::size_t label = 0; label < metrics.correct.size(); ++label)
      line << (label == 0 ? "" : ",") << metrics.correct[label];
    line << "] wrong=[";
    for (std::size_t label = 0; label < metrics.wrong.size(); ++label)
      line << (label == 0 ? "" : ",") << metrics.wrong[label];
    line << "]";
    report.note(line.str());
  };
  reportMetrics("base-validation", baseValidation.metrics);
  reportMetrics("base-test", baseTest.metrics);
  reportMetrics("adapter-validation", adapterValidation.metrics);
  reportMetrics("adapter-test", adapterTest.metrics);

  const auto deltaCe = [&] (const std::string& splitName, const df::DigitsMetrics& baseMetrics,
                            const df::DigitsMetrics& adapterMetrics) {
    const auto baseCe = baseMetrics.crossEntropy;
    const auto adapterCe = adapterMetrics.crossEntropy;
    const auto delta = baseCe - adapterCe;
    const auto referenceBaseCe = expectedBaseMetrics.at(splitName).at("cross_entropy").get<double>();
    const auto referenceAdapterCe = expectedMetrics.at(splitName).at("cross_entropy").get<double>();
    const auto referenceDelta = referenceBaseCe - referenceAdapterCe;
    report.check("delta-ce-positive-" + splitName, delta > 0.0,
                 "delta CE is not positive: base=" + std::to_string(baseCe) +
                 " adapter=" + std::to_string(adapterCe));
    report.check("delta-ce-direction-" + splitName,
                 (delta > 0.0) == (referenceDelta > 0.0),
                 "delta CE direction differs from the FP64 reference");
    std::ostringstream line;
    line.precision(17);
    line << "delta-ce-" << splitName << " base=" << baseCe << " adapter=" << adapterCe
         << " delta=" << delta << " reference_delta=" << referenceDelta
         << " delta_accuracy=" << adapterMetrics.accuracy - baseMetrics.accuracy;
    report.note(line.str());
  };
  deltaCe("validation", baseValidation.metrics, adapterValidation.metrics);
  deltaCe("test", baseTest.metrics, adapterTest.metrics);

  runtime->close();
  runtime->drain(std::chrono::milliseconds(30000));
  return report.finish();
}

} // namespace digits_probe

#endif
