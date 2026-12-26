#ifndef NDNSF_TESTS_FIXTURES_SPEC294_QWEN_PROBE_BRANCH_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_QWEN_PROBE_BRANCH_HPP

// Included in the installed probe's anonymous namespace.
namespace qwen_probe {

constexpr char DOWN_SCHEMA[] = "qwen-down-lora-v1";
constexpr char UP_DOWN_SCHEMA[] = "qwen-up-down-lora-v1";
constexpr std::size_t CLASSES = 4;
constexpr std::size_t BATCH = 4;
constexpr std::size_t GLOBAL_BATCH = 2 * BATCH;
constexpr std::size_t A_ELEMENTS = 2 * 3072;
constexpr std::size_t B_ELEMENTS = 1024 * 2;
constexpr char LAYER[] = "model.layers.27.mlp.down_proj";
constexpr char UP_LAYER[] = "model.layers.27.mlp.up_proj";
constexpr char BASE_SHA256[] = "d43d836fc5e240df9013733ccd214972c5d21bd9ec47e574e4f1e359cf90aed0";

bool
supportsReplicas(std::uint64_t replicas)
{
  return replicas == 1 || replicas == 2 || replicas == 4;
}

/** TrainingProgram's sorted name and content digest over load_frozen() from the
 *  pinned qwen3-0.6b-int4.json export, independent of either supplied graph. */
const char*
frozenDigest(const std::string& schema)
{
  return schema == UP_DOWN_SCHEMA
    ? "sha256:ade967d8c7ce6f7b44a76e76c46ba04dd44dbe653d6a1ce60ce622149e70db2b"
    : "sha256:82bf01522fd0c57c570c316f9e2d5e23ae918c4bdbc5c5a481803917786b5885";
}

TrainingLayout
trainingLayout(const std::string& schema)
{
  const bool upDown = schema == UP_DOWN_SCHEMA;
  if (!upDown && schema != DOWN_SCHEMA)
    throw std::runtime_error("unsupported Qwen LoRA recipe schema");
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {BATCH, upDown ? 5120 : 4096}},
                   {"Y", "float32", {BATCH, CLASSES}},
                   {"mask", "float32", {BATCH, 1}}};
  layout.parameters = {
    {"A", "dA", "float32", {2, 3072}, 0, "Wq", LAYER, "A", 2, 4.0},
    {"B", "dB", "float32", {1024, 2}, A_ELEMENTS, "Wq", LAYER, "B", 2, 4.0}};
  layout.lossOutput = "lossSum";
  layout.outputNames = {"lossSum", "dA", "dB"};
  layout.predictionInputs = {layout.inputs.front()};
  layout.predictionOutputNames = {"logits"};
  layout.frozenInitializers = {"Wq", "scales", "norm", "head"};
  if (upDown) {
    constexpr auto offset = A_ELEMENTS + B_ELEMENTS;
    layout.parameters.push_back(
      {"upA", "dupA", "float32", {2, 1024}, offset, "upWq", UP_LAYER, "A", 2, 4.0});
    layout.parameters.push_back(
      {"upB", "dupB", "float32", {3072, 2}, offset + 2 * 1024, "upWq", UP_LAYER, "B", 2, 4.0});
    layout.outputNames.insert(layout.outputNames.end(), {"dupA", "dupB"});
    layout.frozenInitializers.insert(layout.frozenInitializers.end(), {"upWq", "upScales"});
  }
  layout.sampleCapacity = BATCH;
  return layout;
}

std::vector<float>
readValues(const NativeJson& row, std::size_t width, const std::string& name)
{
  if (!row.is_array() || row.size() != width)
    throw std::runtime_error("wrong Qwen tensor width for " + name);
  auto values = row.get<std::vector<float>>();
  for (const auto value : values)
    if (!std::isfinite(value))
      throw std::runtime_error("non-finite Qwen tensor value in " + name);
  return values;
}

unsigned
readLabel(const NativeJson& sample)
{
  const auto& label = sample.at("label");
  if (!label.is_number_unsigned() || label.get<std::uint64_t>() >= CLASSES)
    throw std::runtime_error("Qwen class index must be in [0,4)");
  return label.get<unsigned>();
}

std::string
readGraph(const std::filesystem::path& file, const std::string& sha256, bool upDown)
{
  if (std::filesystem::file_size(file) > (8U << 20))
    throw std::runtime_error("Qwen tail graph exceeds the catalog source budget");
  auto wire = readFile(file);
  if (nativePlanningDigest(wire) != "sha256:" + sha256)
    throw std::runtime_error("Qwen graph digest mismatch: " + file.string());
  onnx::ModelProto model;
  if (!model.ParseFromString(wire))
    throw std::runtime_error("invalid Qwen ONNX tail");
  // The frozen content digest binds bytes and names. Also pin their interpretation.
  const std::map<std::string, Shape> shapes{
    {"Wq", {1024, 96, 16}}, {"scales", {98304}}, {"norm", {1024}}, {"head", {4, 1024}},
    {"upWq", {3072, 32, 16}}, {"upScales", {98304}}};
  for (const auto& tensor : model.graph().initializer()) {
    const auto expected = shapes.find(tensor.name());
    if (expected == shapes.end())
      continue;
    const bool packed = tensor.name() == "Wq" || tensor.name() == "upWq";
    if (tensor.data_type() != (packed ? onnx::TensorProto::UINT8 : onnx::TensorProto::FLOAT) ||
        Shape(tensor.dims().begin(), tensor.dims().end()) != expected->second)
      throw std::runtime_error("Qwen frozen tensor type or shape mismatch: " + tensor.name());
  }
  std::set<std::string> required{"Wq"};
  if (upDown)
    required.insert("upWq");
  for (const auto& node : model.graph().node()) {
    if (node.domain() != "com.microsoft" || node.op_type() != "MatMulNBits")
      continue;
    std::map<std::string, std::int64_t> attributes;
    for (const auto& attribute : node.attribute())
      attributes.emplace(attribute.name(), attribute.i());
    if (node.input_size() != 3 || required.erase(node.input(1)) != 1)
      throw std::runtime_error("unexpected or duplicate Qwen INT4 projection");
    const bool up = node.input(1) == "upWq";
    if (node.input(0) != (up ? "x" : "u") || node.input(2) != (up ? "upScales" : "scales") ||
        attributes["bits"] != 4 || attributes["block_size"] != 32 ||
        attributes["K"] != (up ? 1024 : 3072) || attributes["N"] != (up ? 3072 : 1024))
      throw std::runtime_error("Qwen projection differs from the INT4 model contract");
  }
  if (!required.empty())
    throw std::runtime_error("missing Qwen INT4 projection: " + *required.begin());
  return wire;
}

/** Only prepare can see the complete recipe. Persist no training rows in the
 *  Requester's held-out file, numerical reference or manifest. */
struct Recipe
{
  ReplicaLayout layout;
  std::string schema;
  TrainingLayout programLayout;
  std::string digest;
  std::string train;
  std::string predict;
  double learningRate = 0;
  std::vector<std::vector<float>> initial;
  std::vector<float> features;
  std::vector<float> labels;
  NativeJson holdout;
  NativeJson reference;
};

Recipe
readRecipe(const std::filesystem::path& directory, std::uint64_t replicas)
{
  Recipe recipe;
  const auto wire = readFile(directory / "recipe.json");
  const auto document = nativeParseJson(wire, 12);
  recipe.schema = document.at("schema").get<std::string>();
  recipe.programLayout = trainingLayout(recipe.schema);
  const auto width = static_cast<std::size_t>(recipe.programLayout.inputs.front().shape.at(1));
  if (document.at("base_sha256") != BASE_SHA256)
    throw std::runtime_error("Qwen source model digest differs from the pinned model");
  recipe.digest = nativePlanningDigest(wire);
  const bool upDown = recipe.schema == UP_DOWN_SCHEMA;
  recipe.train = readGraph(directory / "train.onnx",
                           document.at("train_sha256").get<std::string>(), upDown);
  recipe.predict = readGraph(directory / "predict.onnx",
                             document.at("predict_sha256").get<std::string>(), upDown);
  recipe.learningRate = document.at("learning_rate").get<double>();
  if (!std::isfinite(recipe.learningRate) || recipe.learningRate <= 0 ||
      !document.at("steps").is_number_unsigned())
    throw std::runtime_error("invalid Qwen optimizer settings");
  const auto steps = document.at("steps").get<std::uint64_t>();
  const auto& shards = document.at("shards");
  if (!shards.is_array() || shards.size() != 2 || steps < 2 ||
      steps > std::numeric_limits<std::uint64_t>::max() / GLOBAL_BATCH)
    throw std::runtime_error("Qwen LoRA needs two shards and at least two updates");
  for (const auto& samples : shards) {
    if (!samples.is_array() || samples.size() != steps * BATCH)
      throw std::runtime_error("Qwen source shard must have four rows per step");
  }
  const auto& initial = document.at("initial");
  if (!initial.is_object() || initial.size() != recipe.programLayout.parameters.size())
    throw std::runtime_error("Qwen initial factor count differs from the recipe schema");
  const auto& expected = document.at("reference");
  NativeJson parameters = NativeJson::array();
  for (const auto& port : recipe.programLayout.parameters) {
    const auto count = static_cast<std::size_t>(port.shape[0] * port.shape[1]);
    auto values = readValues(initial.at(port.name), count, port.name);
    const bool nonzero = std::any_of(values.begin(), values.end(),
                                     [] (float value) { return value != 0.0f; });
    if (nonzero != (port.loraFactor == "A"))
      throw std::runtime_error("Qwen LoRA must start with nonzero A and zero B: " + port.name);
    recipe.initial.push_back(std::move(values));
    const auto& reference = expected.at(port.name);
    readValues(reference, count, "reference " + port.name);
    parameters.push_back(NativeJson{{"name", port.name}, {"values", reference}});
  }

  auto& layout = recipe.layout;
  layout.replicas = replicas;
  layout.steps = steps;
  layout.rowsPerStep = GLOBAL_BATCH;
  layout.roleStepRows.resize(replicas);
  layout.roleStepRanges.resize(replicas);
  const auto localRows = GLOBAL_BATCH / replicas;
  layout.roleRows.assign(replicas, steps * localRows);
  // Each step visits source 0 then source 1. With one Provider both
  // microbatches are contiguous in its local shard and share one update.
  for (std::size_t role = 0; role < replicas; ++role) {
    for (std::size_t step = 0; step < steps; ++step) {
      layout.roleStepRanges[role].emplace_back(step * localRows, localRows);
      auto& rows = layout.roleStepRows[role].emplace_back();
      for (std::size_t index = role * localRows; index < (role + 1) * localRows; ++index) {
        const auto& sample = shards.at(index / BATCH).at(step * BATCH + index % BATCH);
        const auto x = readValues(sample.at("x"), width, "X");
        const auto label = readLabel(sample);
        rows.push_back(recipe.features.size() / width);
        recipe.features.insert(recipe.features.end(), x.begin(), x.end());
        for (std::size_t i = 0; i < CLASSES; ++i)
          recipe.labels.push_back(i == label ? 1.0f : 0.0f);
      }
    }
  }
  recipe.reference = NativeJson{
    {"schema", kReferenceSchema},
    {"scenarios", NativeJson::array({NativeJson{{"steps", steps}, {"parameters", parameters}}})}};
  const auto& held = document.at("holdout");
  if (!held.is_array() || held.empty())
    throw std::runtime_error("Qwen requires an independent holdout");
  recipe.holdout = NativeJson::array();
  for (const auto& sample : held) {
    const auto x = readValues(sample.at("x"), width, "holdout X");
    recipe.holdout.push_back(NativeJson{{"x", x}, {"label", readLabel(sample)}});
  }
  for (const std::string name : {"base", "adapted"}) {
    const auto& logits = expected.at(name);
    if (!logits.is_array() || logits.size() != held.size())
      throw std::runtime_error("Qwen holdout and reference lengths differ");
    for (const auto& row : logits)
      readValues(row, CLASSES, "reference logits");
    recipe.reference[name] = logits;
  }
  return recipe;
}

NativeJson
checkedJson(const NativeJson& manifest, const std::string& key)
{
  const auto wire = readFile(manifest.at(key).get<std::string>());
  if (nativePlanningDigest(wire) != manifest.at(key + "_digest").get<std::string>())
    throw std::runtime_error("Qwen " + key + " digest mismatch");
  return nativeParseJson(wire);
}

/** Check both the submitted request and the reloaded result against the same layout. */
void
checkLayout(const NativeJson& manifest, std::uint64_t replicas, std::uint64_t steps)
{
  const auto& roles = manifest.at("roles");
  if (!supportsReplicas(replicas) || !manifest.at("replicas").is_number_unsigned() ||
      manifest.at("replicas") != replicas || !roles.is_array() || roles.size() != replicas)
    throw std::runtime_error("Qwen member count differs from the prepared layout");
  if (steps < 2 || steps > std::numeric_limits<std::uint64_t>::max() / GLOBAL_BATCH ||
      !manifest.at("layout_steps").is_number_unsigned() || manifest.at("layout_steps") != steps ||
      manifest.at("mode") != "sync-dp" || manifest.at("geometry").at("batch_rows") != BATCH)
    throw std::runtime_error("Qwen steps or batch geometry differ from the prepared layout");
  if (manifest.at("shard") != roles.front().at("shard") ||
      manifest.at("provider_identity") != roles.front().at("provider_identity"))
    throw std::runtime_error("Qwen first Provider and shard differ from the role table");

  const auto localRows = GLOBAL_BATCH / replicas;
  std::set<std::string> providers;
  std::set<std::string> shardIds;
  for (std::size_t i = 0; i < replicas; ++i) {
    const auto& role = roles.at(i);
    const auto& shard = role.at("shard");
    const auto& ranges = role.at("step_ranges");
    const auto provider = role.at("provider_identity").get<std::string>();
    const auto id = shard.at("id").get<std::string>();
    if (role.at("role_index") != i || provider.empty() || !providers.insert(provider).second ||
        id.empty() || !shardIds.insert(id).second)
      throw std::runtime_error("Qwen role has an invalid index, Provider or shard identity");
    if (shard.at("rows") != steps * localRows || !ranges.is_array() || ranges.size() != steps)
      throw std::runtime_error("Qwen shard row count differs from the step table");
    for (std::size_t step = 0; step < steps; ++step) {
      const auto& range = ranges.at(step);
      if (!range.at("begin").is_number_unsigned() || range.at("begin") != step * localRows ||
          !range.at("count").is_number_unsigned() || range.at("count") != localRows)
        throw std::runtime_error("Qwen step must consume its consecutive local microbatches");
    }
  }
}

void
checkModel(const NativeJson& manifest, const TrainingProgram& program)
{
  // Manifests prepared before the two-projection recipe used the down projection only.
  const auto schema = manifest.value("recipe_schema", std::string{DOWN_SCHEMA});
  const TrainingProgram expected(kTrainingModelKey, kPredictionModelKey, trainingLayout(schema),
                                 program.initialValues(), frozenDigest(schema));
  if (manifest.at("schema") != kManifestSchema || manifest.at("dataset") != "qwen" ||
      manifest.at("base_sha256") != BASE_SHA256 || manifest.at("program_digest") != program.digest() ||
      manifest.at("frozen_base_digest") != program.frozenBaseDigest() ||
      program.frozenBaseDigest() != expected.frozenBaseDigest() ||
      manifest.at("geometry").at("feature_width") != expected.layout().inputs.front().shape.at(1) ||
      program.layoutDigest() != expected.layoutDigest())
    throw std::runtime_error("Qwen model and program identity mismatch");
  const auto graph = [&manifest] (const std::string& kind) {
    const auto bytes = readFile(manifest.at(kind + "_model_file").get<std::string>());
    const auto digest = nativePlanningDigest(bytes);
    const auto catalog = nativeParseJson(readFile(manifest.at(kind + "_catalog").get<std::string>()));
    if (digest != manifest.at(kind + "_source_digest") ||
        digest != catalog.at("source").at("digest") ||
        catalog.at("source").at("file") != manifest.at(kind + "_model_file"))
      throw std::runtime_error("Qwen " + kind + " graph identity mismatch");
    return toBytes(bytes);
  };
  const auto train = graph("training");
  const auto predict = graph("prediction");
  if (program.validateSource(train, &predict) != program.frozenBaseDigest())
    throw std::runtime_error("Qwen training and prediction frozen weights differ");
}

struct Metrics
{
  double crossEntropy = 0.0;
  std::size_t correct = 0;
};

/** Run the frozen tail with the original zero-B state and with the saved adapter.
 *  Both passes use the same ordered rows and the ordinary installed prediction API. */
int
runEvaluate(const std::filesystem::path& workRoot, const std::filesystem::path& requesterConfig)
{
  Report report;
  const auto root = absolutePath(workRoot);
  const auto manifest = nativeParseJson(readFile(root / "probe-manifest.json"));
  const auto program = TrainingProgram::fromCanonicalJson(
    manifest.at("program_canonical_json").get<std::string>());
  checkModel(manifest, program);
  const auto held = checkedJson(manifest, "heldout");
  const auto reference = checkedJson(manifest, "reference");
  const auto directory = root / "result";
  auto expectedDigest = readFile(directory / "expected-digest.txt");
  if (!expectedDigest.empty() && expectedDigest.back() == '\n')
    expectedDigest.pop_back();
  const auto result = TrainingResult::load(directory / "training-result.bin", program,
                                           expectedDigest);
  checkLayout(manifest, result.memberCount, result.finalVersion);
  report.check("new-process-result-load",
               result.frozenBaseDigest == program.frozenBaseDigest() &&
               result.parameters.size() == program.layout().parameters.size(),
               "saved result differs from the frozen model or DP plan");
  report.note("parameter-digest=" + result.parameterDigest);

  const auto catalog = nativeParseJson(readFile(manifest.at("prediction_catalog")));
  const auto path = writeDerivedRequesterConfig(requesterConfig, catalog,
                                                root / "requester-qwen-predict.json");
  RuntimeConfig config;
  config.nativeConfigPath = path.string();
  config.models.push_back({kPredictionModelKey, path.string()});
  config.maxPreparedBytes = 128U << 20;
  config.preparationJobTimeout = std::chrono::seconds(120);
  auto runtime = Runtime::open(std::move(config));
  auto user = runtime->user();
  const auto predictionModel = user.prepare(kPredictionModelKey, PrepareOptions{});
  RequestOptions options;
  options.timeout = std::chrono::milliseconds(120000);
  options.ackTimeout = std::chrono::milliseconds(30000);
  options.outputMode = "FULL";
  options.providerNames = {manifest.at("provider_identity").get<std::string>()};
  NativeJson predictions = NativeJson::object();
  const auto& inputShape = program.layout().predictionInputs.front().shape;
  const auto width = static_cast<std::size_t>(inputShape.at(1));
  const auto evaluate = [&] (const std::string& name) {
    Metrics metrics;
    auto& rows = predictions[name] = NativeJson::array();
    std::vector<double> expected;
    std::vector<float> observed;
    for (std::size_t begin = 0; begin < held.size(); begin += BATCH) {
      const auto count = std::min(BATCH, held.size() - begin);
      NamedTensor x{"X", TensorElementType::Float32, inputShape, {}};
      x.payload.resize(BATCH * width * sizeof(float), 0);
      for (std::size_t i = 0; i < count; ++i) {
        const auto values = readValues(held.at(begin + i).at("x"), width, "holdout X");
        std::memcpy(x.payload.data() + i * width * sizeof(float), values.data(),
                    width * sizeof(float));
      }
      std::vector<NamedTensor> tensors{std::move(x)};
      if (name == "base") {
        for (std::size_t i = 0; i < program.layout().parameters.size(); ++i) {
          const auto& port = program.layout().parameters[i];
          const auto& values = program.initialValues()[i];
          NamedTensor tensor{port.name, TensorElementType::Float32, port.shape, {}};
          tensor.payload.resize(values.size() * sizeof(float));
          std::memcpy(tensor.payload.data(), values.data(), tensor.payload.size());
          tensors.push_back(std::move(tensor));
        }
      }
      auto input = Input::inlineBytes(encodeTensorBundle(tensors));
      if (name == "adapted")
        input = result.predictionInput(predictionModel, input);
      const auto handle = user.request(predictionModel, input, options);
      const auto bundle = decodeTensorBundle(handle.result(std::chrono::milliseconds(120000)).payload);
      if (bundle.size() != 1 || bundle.front().name != "logits" ||
          bundle.front().elementType != TensorElementType::Float32 ||
          bundle.front().shape != Shape{BATCH, CLASSES} ||
          bundle.front().payload.size() != BATCH * CLASSES * sizeof(float))
        throw std::runtime_error("expected one FP32 logits[4,4] tensor");
      for (std::size_t i = 0; i < count; ++i) {
        std::array<float, CLASSES> row{};
        std::memcpy(row.data(), bundle.front().payload.data() + i * sizeof(row), sizeof(row));
        const auto target = readLabel(held.at(begin + i));
        const auto best = std::max_element(row.begin(), row.end());
        double sum = 0.0;
        for (const auto value : row) {
          if (!std::isfinite(value))
            throw std::runtime_error("non-finite Qwen prediction");
          sum += std::exp(static_cast<double>(value) - *best);
        }
        metrics.crossEntropy += std::log(sum) + *best - row.at(target);
        metrics.correct += static_cast<unsigned>(best - row.begin()) == target;
        rows.push_back(row);
        observed.insert(observed.end(), row.begin(), row.end());
        const auto oracle = reference.at(name).at(begin + i).get<std::vector<double>>();
        expected.insert(expected.end(), oracle.begin(), oracle.end());
      }
    }
    metrics.crossEntropy /= static_cast<double>(held.size());
    const auto violation = firstViolation(observed, expected, 1e-3, 1e-3, name);
    report.check(name + "-logits", !violation, violation.value_or(""));
    report.note(name + " cross-entropy=" + std::to_string(metrics.crossEntropy) +
                " correct=" + std::to_string(metrics.correct) + " rows=" +
                std::to_string(held.size()));
    return metrics;
  };
  const auto base = evaluate("base");
  const auto adapted = evaluate("adapted");
  writeFile(directory / "logits.json", nativeCanonicalJson(predictions));
  report.check("holdout-loss-decreased", adapted.crossEntropy < base.crossEntropy,
               "candidate cross entropy did not decrease");
  report.check("holdout-accuracy-increased", adapted.correct > base.correct,
               "candidate Top-1 accuracy did not increase");
  runtime->close();
  report.check("runtime-drained", runtime->drain(std::chrono::milliseconds(30000)),
               "prediction runtime did not drain");
  return report.finish();
}

} // namespace qwen_probe

#endif // NDNSF_TESTS_FIXTURES_SPEC294_QWEN_PROBE_BRANCH_HPP
