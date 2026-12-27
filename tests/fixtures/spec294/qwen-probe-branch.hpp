#ifndef NDNSF_TESTS_FIXTURES_SPEC294_QWEN_PROBE_BRANCH_HPP
#define NDNSF_TESTS_FIXTURES_SPEC294_QWEN_PROBE_BRANCH_HPP

// Included in the installed probe's anonymous namespace.
namespace qwen_probe {

constexpr char DOWN_SCHEMA[] = "qwen-down-lora-v1";
constexpr char UP_DOWN_SCHEMA[] = "qwen-up-down-lora-v1";
constexpr char TWO_BLOCK_SCHEMA[] = "qwen-two-block-lora-v1";
constexpr std::int64_t SEQUENCE_WIDTH = 64 * 1024 + 1;
constexpr double BLOCK_ADAM_EPSILON = 1e-4;
constexpr std::size_t CLASSES = 4;
constexpr std::size_t BATCH = 4;
constexpr std::size_t DEFAULT_GLOBAL_BATCH = 2 * BATCH;
constexpr std::size_t FULL_GLOBAL_BATCH = 4 * BATCH;
constexpr std::uint64_t LOCAL_STEPS = 32;
constexpr std::uint64_t LOCAL_BATCH_ROWS = 2;
constexpr std::size_t A_ELEMENTS = 2 * 3072;
constexpr std::size_t B_ELEMENTS = 1024 * 2;
constexpr char LAYER[] = "model.layers.27.mlp.down_proj";
constexpr char UP_LAYER[] = "model.layers.27.mlp.up_proj";
constexpr char PREV_LAYER[] = "model.layers.26.mlp.down_proj";
constexpr char BASE_SHA256[] = "d43d836fc5e240df9013733ccd214972c5d21bd9ec47e574e4f1e359cf90aed0";

struct Projection
{
  const char* weights;
  const char* scales;
  const char* input;
  const char* output;
  std::int64_t rows;
  std::int64_t k;
  std::int64_t n;
};

// The first one or two projections also describe the single-block recipes.
constexpr std::array<Projection, 10> PROJECTIONS{{
  {"Wq", "scales", "u", "down", 4, 3072, 1024},
  {"upWq", "upScales", "x", "up", 4, 1024, 3072},
  {"gateWq", "gateScales", "x", "gate", 4, 1024, 3072},
  {"prevWq", "prevScales", "prevU", "prevDown", 256, 3072, 1024},
  {"prevUpWq", "prevUpScales", "prevX", "prevUp", 256, 1024, 3072},
  {"prevGateWq", "prevGateScales", "prevX", "prevGate", 256, 1024, 3072},
  {"qWq", "qScales", "attnLast", "q", 4, 1024, 2048},
  {"kWq", "kScales", "attnX", "k", 256, 1024, 1024},
  {"vWq", "vScales", "attnX", "v", 256, 1024, 1024},
  {"oWq", "oScales", "context", "o", 4, 2048, 1024},
}};

std::size_t
projectionCount(const std::string& schema)
{
  if (schema == TWO_BLOCK_SCHEMA)
    return PROJECTIONS.size();
  if (schema == UP_DOWN_SCHEMA)
    return 2;
  if (schema == DOWN_SCHEMA)
    return 1;
  throw std::runtime_error("unsupported Qwen LoRA recipe schema");
}

CatalogLimits
catalogLimits(const std::string& schema)
{
  // Assembly can hold the source, ModelProto and serialized graph together.
  // The two-block graph exceeds 256 nodes. Prediction carries four rows plus LoRA.
  if (schema == TWO_BLOCK_SCHEMA)
    return {16U << 20, 48U << 20, 512, 2U << 20};
  return {8U << 20, (schema == UP_DOWN_SCHEMA ? 12U : 8U) << 20, 256, 262144};
}

bool
supportsReplicas(std::uint64_t replicas)
{
  return replicas == 1 || replicas == 2 || replicas == 4;
}

std::uint64_t
globalBatch(const NativeJson& document)
{
  const auto field = document.find("global_batch");
  if (field == document.end())
    return DEFAULT_GLOBAL_BATCH;
  if (!field->is_number_unsigned())
    throw std::runtime_error("Qwen global_batch must be an unsigned integer");
  return field->get<std::uint64_t>();
}

/** A full batch joins two consecutive eight-row groups from the same 256-row epoch. */
std::uint64_t
checkedGlobalBatch(const NativeJson& document, const std::string& schema, std::uint64_t steps)
{
  const auto rows = globalBatch(document);
  if (rows != DEFAULT_GLOBAL_BATCH &&
      !(rows == FULL_GLOBAL_BATCH && schema == TWO_BLOCK_SCHEMA && steps == 16))
    throw std::runtime_error("Qwen global_batch must be 8 or 16 for a 16-step two-block recipe");
  if (steps < 2 || steps > std::numeric_limits<std::uint64_t>::max() / rows ||
      (schema == TWO_BLOCK_SCHEMA && steps > 32))
    throw std::runtime_error("invalid Qwen LoRA update count");
  return rows;
}

/** TrainingProgram's sorted name and content digest over load_frozen() from the
 *  pinned qwen3-0.6b-int4.json export, independent of either supplied graph. */
const char*
frozenDigest(const std::string& schema)
{
  if (schema == TWO_BLOCK_SCHEMA)
    return "sha256:ac77bc57a1b4d523bac00b0fe4ab36f1b80836b77b29b297eca778aef04ca8cd";
  return schema == UP_DOWN_SCHEMA
    ? "sha256:ade967d8c7ce6f7b44a76e76c46ba04dd44dbe653d6a1ce60ce622149e70db2b"
    : "sha256:82bf01522fd0c57c570c316f9e2d5e23ae918c4bdbc5c5a481803917786b5885";
}

TrainingLayout
trainingLayout(const std::string& schema)
{
  const auto count = projectionCount(schema);
  const bool upDown = schema == UP_DOWN_SCHEMA;
  const bool twoBlocks = schema == TWO_BLOCK_SCHEMA;
  TrainingLayout layout;
  layout.inputs = {{"X", "float32", {BATCH, twoBlocks ? SEQUENCE_WIDTH : upDown ? 5120 : 4096}},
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
  for (std::size_t i = 1; i < count; ++i) {
    layout.frozenInitializers.push_back(PROJECTIONS[i].weights);
    layout.frozenInitializers.push_back(PROJECTIONS[i].scales);
  }
  constexpr auto offset = A_ELEMENTS + B_ELEMENTS;
  if (upDown) {
    layout.parameters.push_back(
      {"upA", "dupA", "float32", {2, 1024}, offset, "upWq", UP_LAYER, "A", 2, 4.0});
    layout.parameters.push_back(
      {"upB", "dupB", "float32", {3072, 2}, offset + 2 * 1024, "upWq", UP_LAYER, "B", 2, 4.0});
    layout.outputNames.insert(layout.outputNames.end(), {"dupA", "dupB"});
  }
  if (twoBlocks) {
    layout.parameters.push_back(
      {"prevA", "dprevA", "float32", {2, 3072}, offset, "prevWq", PREV_LAYER, "A", 2, 4.0});
    layout.parameters.push_back({"prevB", "dprevB", "float32", {1024, 2}, offset + A_ELEMENTS,
                                 "prevWq", PREV_LAYER, "B", 2, 4.0});
    layout.outputNames.insert(layout.outputNames.end(), {"dprevA", "dprevB"});
    layout.frozenInitializers.insert(layout.frozenInitializers.end(),
      {"prevNorm", "inputNorm", "postNorm", "qNorm", "kNorm", "cos", "sin"});
  }
  layout.sampleCapacity = BATCH;
  return layout;
}

std::vector<float>
readValues(const NativeJson& row, std::size_t width, const std::string& name)
{
  if (!row.is_array() || row.size() != width)
    throw std::runtime_error("wrong Qwen tensor width for " + name);
  if (width == SEQUENCE_WIDTH) {
    const auto length = row.back().get<double>();
    if (!(length >= 1 && length <= 64 && std::floor(length) == length))
      throw std::runtime_error("invalid Qwen sequence length in " + name);
    for (std::size_t i = static_cast<std::size_t>(length) * 1024; i < width - 1; ++i)
      if (row.at(i).get<double>() != 0.0)
        throw std::runtime_error("nonzero Qwen sequence padding in " + name);
  }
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
readGraph(const std::filesystem::path& file, const std::string& digest, const std::string& schema,
          bool training)
{
  const auto limits = catalogLimits(schema);
  if (std::filesystem::file_size(file) > limits.sourceBytes)
    throw std::runtime_error("Qwen tail graph exceeds the catalog source budget");
  auto wire = readFile(file);
  if (nativePlanningDigest(wire) != digest)
    throw std::runtime_error("Qwen graph digest mismatch: " + file.string());
  onnx::ModelProto model;
  if (!model.ParseFromString(wire) ||
      static_cast<std::size_t>(model.graph().node_size()) > limits.nodes)
    throw std::runtime_error("invalid Qwen ONNX tail");
  // The frozen content digest binds bytes and names. Also pin their interpretation.
  const auto count = projectionCount(schema);
  std::map<std::string, const Projection*> required;
  std::map<std::string, Shape> shapes{{"norm", {1024}}, {"head", {4, 1024}}};
  std::map<std::string, Shape> outputs;
  for (std::size_t i = 0; i < count; ++i) {
    const auto& p = PROJECTIONS[i];
    required.emplace(p.weights, &p);
    shapes[p.weights] = {p.n, p.k / 32, 16};
    shapes[p.scales] = {p.n * p.k / 32};
    if (schema == TWO_BLOCK_SCHEMA)
      outputs[p.output] = {p.rows, p.n};
  }
  if (schema == TWO_BLOCK_SCHEMA) {
    shapes.insert({{"prevNorm", {1024}}, {"inputNorm", {1024}}, {"postNorm", {1024}},
                   {"qNorm", {128}}, {"kNorm", {128}}, {"cos", {64, 64}}, {"sin", {64, 64}}});
  }
  for (const auto& tensor : model.graph().initializer()) {
    const auto expected = shapes.find(tensor.name());
    if (expected == shapes.end())
      continue;
    const bool packed = required.count(tensor.name()) != 0;
    if (tensor.data_type() != (packed ? onnx::TensorProto::UINT8 : onnx::TensorProto::FLOAT) ||
        Shape(tensor.dims().begin(), tensor.dims().end()) != expected->second)
      throw std::runtime_error("Qwen frozen tensor type or shape mismatch: " + tensor.name());
  }
  const bool trimmed = training && schema == TWO_BLOCK_SCHEMA &&
                       model.graph().name() == "qwen3_lora_train_trimmed";
  for (const auto& value : model.graph().value_info()) {
    const auto found = outputs.find(value.name());
    if (found == outputs.end())
      continue;
    const auto& tensor = value.type().tensor_type();
    const auto& shape = tensor.shape();
    const auto rows = found->second[0];
    const auto* symbol = rows == static_cast<std::int64_t>(BATCH)
                         ? "active_batch" : "active_tokens";
    if (tensor.elem_type() != onnx::TensorProto::FLOAT || shape.dim_size() != 2 ||
        (trimmed ? shape.dim(0).dim_param() != symbol : shape.dim(0).dim_value() != rows) ||
        shape.dim(1).dim_value() != found->second[1])
      throw std::runtime_error("Qwen projection output shape mismatch: " + value.name());
    outputs.erase(found);
  }
  if (!outputs.empty())
    throw std::runtime_error("missing Qwen projection output shape: " + outputs.begin()->first);
  for (const auto& node : model.graph().node()) {
    if (node.op_type() != "MatMulNBits")
      continue;
    if (node.domain() != "com.microsoft" || node.input_size() != 3 ||
        required.count(node.input(1)) == 0)
      throw std::runtime_error("unexpected or duplicate Qwen INT4 projection");
    const auto& p = *required.at(node.input(1));
    required.erase(node.input(1));
    std::map<std::string, std::int64_t> attributes;
    for (const auto& attribute : node.attribute())
      attributes.emplace(attribute.name(), attribute.i());
    if (node.input(0) != p.input || node.input(2) != p.scales ||
        (schema == TWO_BLOCK_SCHEMA && (node.output_size() != 1 || node.output(0) != p.output ||
                                        node.attribute_size() != 4)) ||
        attributes["bits"] != 4 || attributes["block_size"] != 32 ||
        attributes["K"] != p.k || attributes["N"] != p.n)
      throw std::runtime_error("Qwen projection differs from the INT4 model contract");
  }
  if (!required.empty())
    throw std::runtime_error("missing Qwen INT4 projection: " + required.begin()->first);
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
  bool hasInterval = false;
  std::vector<std::vector<float>> initial;
  std::vector<float> features;
  std::vector<float> labels;
  NativeJson holdout;
  NativeJson reference;
};

bool
dividesLocalSteps(std::uint64_t value)
{
  return value > 0 && LOCAL_STEPS % value == 0;
}

/** A named partition fixes both the ordering of each eight-row group and its split. */
std::string
checkedPartition(const NativeJson& document)
{
  if (!document.count("partition") && !document.count("role_batch_rows"))
    return {};
  const auto name = document.at("partition").get<std::string>();
  const auto& widths = document.at("role_batch_rows");
  constexpr std::array<std::uint64_t, 4> unequal{1, 2, 2, 3};
  if ((name != "mild" && name != "severe" && name != "unequal") ||
      document.at("optimizer") != "sgd" || document.at("mode") != "fedavg" ||
      document.at("local_steps") != LOCAL_STEPS || !widths.is_array() ||
      widths.size() != unequal.size())
    throw std::runtime_error("Qwen partition requires four roles and a single FedAvg round");
  for (std::size_t i = 0; i < unequal.size(); ++i) {
    const auto expected = name == "unequal" ? unequal[i] : LOCAL_BATCH_ROWS;
    if (!widths.at(i).is_number_unsigned() || widths.at(i) != expected)
      throw std::runtime_error("Qwen role batch widths differ from the named partition");
  }
  return name;
}

std::uint64_t
roleBatchRows(const NativeJson& document, std::size_t role, std::uint64_t defaultRows)
{
  return document.count("role_batch_rows")
           ? document.at("role_batch_rows").at(role).get<std::uint64_t>() : defaultRows;
}

std::vector<std::uint64_t>
checkedLookaheadRoles(const NativeJson& document)
{
  if (!document.count("lookahead_roles"))
    return {};
  const auto& roles = document.at("lookahead_roles");
  if (!roles.is_array() || roles.empty() || document.at("optimizer") != "sgd" ||
      document.at("mode") != "fedavg" || document.at("local_steps") == LOCAL_STEPS ||
      document.value("hierarchical", false))
    throw std::runtime_error("Qwen lookahead requires multiple flat FedAvg rounds");
  std::vector<std::uint64_t> result;
  for (const auto& role : roles) {
    if (!role.is_number_unsigned() || role == 0 || role >= 4 ||
        (!result.empty() && role <= result.back()))
      throw std::runtime_error("Qwen lookahead requires ordered distinct roles in 1..3");
    result.push_back(role.get<std::uint64_t>());
  }
  return result;
}

std::uint64_t
localInterval(const NativeJson& document)
{
  const bool localAdam = document.at("optimizer") == "local-adamw";
  if (localAdam) {
    if (document.at("mode") != "fedavg" || document.value("hierarchical", false) ||
        document.count("partition") || document.count("lookahead_roles") ||
        document.at("adam_epsilon") != BLOCK_ADAM_EPSILON)
      throw std::runtime_error("Qwen local AdamW requires flat, balanced FedAvg and fixed epsilon");
  }
  else if (document.at("optimizer") != "sgd" || document.count("adam_epsilon"))
    throw std::runtime_error("invalid Qwen interval optimizer");
  if (!document.at("local_steps").is_number_unsigned() || document.count("global_batch") ||
      document.count("optimizer_digest"))
    throw std::runtime_error("Qwen intervals require integer local_steps and no saved moments");
  const auto interval = document.at("local_steps").get<std::uint64_t>();
  if (!dividesLocalSteps(interval) ||
      (document.at("mode") != "fedavg" && !(document.at("mode") == "sync-dp" && interval == 1)))
    throw std::runtime_error("invalid Qwen interval mode or local update interval");
  return interval;
}

std::uint64_t
checkIntervalSchedule(const NativeJson& document)
{
  const auto interval = localInterval(document);
  const auto rounds = document.at("mode") == "fedavg" ? LOCAL_STEPS / interval : 0;
  if (!document.at("steps").is_number_unsigned() || document.at("steps") != LOCAL_STEPS ||
      !document.at("rounds").is_number_unsigned() || document.at("rounds") != rounds)
    throw std::runtime_error("Qwen interval requires exactly one pass over 32 input groups");
  return interval;
}

Recipe
readRecipe(const std::filesystem::path& directory, std::uint64_t replicas)
{
  Recipe recipe;
  NativeJson document;
  {
    const auto wire = readFile(directory / "recipe.json");
    recipe.digest = nativePlanningDigest(wire);
    document = nativeParseJson(wire, 12);
  }
  recipe.schema = document.at("schema").get<std::string>();
  recipe.programLayout = trainingLayout(recipe.schema);
  const bool twoBlocks = recipe.schema == TWO_BLOCK_SCHEMA;
  const auto partition = checkedPartition(document);
  const auto lookahead = checkedLookaheadRoles(document);
  recipe.hasInterval = document.count("optimizer") || document.count("mode") ||
                       document.count("local_steps") || document.count("rounds");
  std::uint64_t interval = 1;
  if (recipe.hasInterval) {
    if (!twoBlocks || replicas != 4 || document.at("holdout").size() != 32)
      throw std::runtime_error("Qwen interval requires four two-block roles and 32 holdout rows");
    interval = checkIntervalSchedule(document);
    const auto selection = nativeParseJson(readFile(directory / "selection.json"));
    const auto& selected = selection.at("selected");
    if (checkIntervalSchedule(selection) != interval || selection.at("mode") != document.at("mode") ||
        selection.at("optimizer") != document.at("optimizer") ||
        selection.at("rate_selection") !=
          (document.at("optimizer") == "local-adamw" ? "local-adamw" : "sync-sgd") ||
        checkedPartition(selection) != partition ||
        checkedLookaheadRoles(selection) != lookahead ||
        selection.at("pair_schedule") != "grouped" ||
        !selected.at("steps").is_number_unsigned() || selected.at("steps") != LOCAL_STEPS ||
        !selected.at("rate").is_number() || selected.at("rate") != document.at("learning_rate"))
      throw std::runtime_error("Qwen interval recipe differs from validation selection");
  }
  else if (twoBlocks && document.at("adam_epsilon") != BLOCK_ADAM_EPSILON)
    throw std::runtime_error("Qwen two-block AdamW epsilon mismatch");
  const auto width = static_cast<std::size_t>(recipe.programLayout.inputs.front().shape.at(1));
  if (document.at("base_sha256") != BASE_SHA256)
    throw std::runtime_error("Qwen source model digest differs from the pinned model");
  recipe.train = readGraph(directory / "train.onnx",
                           "sha256:" + document.at("train_sha256").get<std::string>(),
                           recipe.schema, true);
  recipe.predict = readGraph(directory / "predict.onnx",
                             "sha256:" + document.at("predict_sha256").get<std::string>(),
                             recipe.schema, false);
  recipe.learningRate = document.at("learning_rate").get<double>();
  if (!std::isfinite(recipe.learningRate) || recipe.learningRate <= 0 ||
      !document.at("steps").is_number_unsigned())
    throw std::runtime_error("invalid Qwen optimizer settings");
  const auto steps = document.at("steps").get<std::uint64_t>();
  const auto batch = checkedGlobalBatch(document, recipe.schema, steps);
  auto& shards = document.at("shards");
  if (!shards.is_array() || shards.size() != batch / BATCH)
    throw std::runtime_error("Qwen source shard count differs from global_batch");
  if (twoBlocks && document.at("holdout").size() > 32)
    throw std::runtime_error("Qwen two-block recipe exceeds 32 holdout rows");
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
  layout.rowsPerStep = batch;
  layout.roleStepRows.resize(replicas);
  layout.roleStepRanges.resize(replicas);
  recipe.features.reserve(steps * batch * width);
  // Split the ordered source microbatches into consecutive role ranges.
  // A role can straddle the boundary between two four-row sources.
  std::size_t first = 0;
  for (std::size_t role = 0; role < replicas; ++role) {
    const auto localRows = roleBatchRows(document, role, batch / replicas);
    layout.roleRows.push_back(steps * localRows);
    for (std::size_t step = 0; step < steps; ++step) {
      if (step % interval == 0)
        layout.roleStepRanges[role].emplace_back(step * localRows, interval * localRows);
      auto& rows = layout.roleStepRows[role].emplace_back();
      for (std::size_t index = first; index < first + localRows; ++index) {
        auto& sample = shards.at(index / BATCH).at(step * BATCH + index % BATCH);
        const auto x = readValues(sample.at("x"), width, "X");
        const auto label = readLabel(sample);
        // Each input row is consumed exactly once. Release its JSON array now.
        sample = nullptr;
        rows.push_back(recipe.features.size() / width);
        recipe.features.insert(recipe.features.end(), x.begin(), x.end());
        for (std::size_t i = 0; i < CLASSES; ++i)
          recipe.labels.push_back(i == label ? 1.0f : 0.0f);
      }
    }
    first += localRows;
  }
  recipe.reference = NativeJson{{"schema", kReferenceSchema}};
  if (recipe.hasInterval) {
    for (const auto* field : {"optimizer", "mode", "steps", "rounds", "local_steps",
                              "learning_rate"})
      recipe.reference[field] = document.at(field);
    if (document.count("adam_epsilon"))
      recipe.reference["adam_epsilon"] = document.at("adam_epsilon");
    recipe.reference["recipe_digest"] = recipe.digest;
    if (!lookahead.empty())
      recipe.reference["lookahead_roles"] = lookahead;
    if (!partition.empty()) {
      recipe.reference["partition"] = partition;
      recipe.reference["role_batch_rows"] = document.at("role_batch_rows");
    }
  }
  if (recipe.hasInterval && document.at("mode") == "fedavg") {
    const auto rounds = document.at("rounds").get<std::uint64_t>();
    recipe.reference["fedavg"] = NativeJson{
      {"rounds", rounds},
      {"scenarios", NativeJson::array({NativeJson{{"rounds", rounds},
                                                 {"parameters", parameters}}})}};
  }
  else {
    recipe.reference["scenarios"] =
      NativeJson::array({NativeJson{{"steps", steps}, {"parameters", parameters}}});
  }
  if (document.count("global_batch"))
    recipe.reference["global_batch"] = batch;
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
  auto document = nativeParseJson(wire);
  if (key == "reference") {
    if (checkedLookaheadRoles(document) != checkedLookaheadRoles(manifest))
      throw std::runtime_error("Qwen lookahead roles differ from the numerical reference");
    if (checkedPartition(document) != checkedPartition(manifest))
      throw std::runtime_error("Qwen partition differs from the numerical reference");
    if (globalBatch(document) != globalBatch(manifest))
      throw std::runtime_error("Qwen global_batch differs from the numerical reference");
    if (manifest.count("optimizer")) {
      const bool fedAvg = manifest.at("mode") == "fedavg";
      if (document.count("fedavg") != static_cast<std::size_t>(fedAvg) ||
          document.at("mode") != manifest.at("mode") ||
          document.at("optimizer") != manifest.at("optimizer") ||
          checkIntervalSchedule(document) != localInterval(manifest) ||
          document.at("recipe_digest") != manifest.at("recipe_digest") ||
          document.at("learning_rate") != manifest.at("learning_rate") ||
          document.at("rounds") != manifest.at("layout_rounds"))
        throw std::runtime_error("Qwen interval reference differs from the prepared recipe");
      const auto& reference = fedAvg ? document.at("fedavg") : document;
      const auto& scenarios = reference.at("scenarios");
      const auto* count = fedAvg ? "rounds" : "steps";
      if (!reference.at(count).is_number_unsigned() || reference.at(count) != document.at(count) ||
          !scenarios.is_array() || scenarios.size() != 1 ||
          !scenarios.front().at(count).is_number_unsigned() ||
          scenarios.front().at(count) != document.at(count))
        throw std::runtime_error("Qwen interval reference has the wrong commit count");
    }
    else if (document.count("fedavg") || document.count("optimizer"))
      throw std::runtime_error("unexpected interval reference for Qwen AdamW");
  }
  return document;
}

/** Check both the submitted request and the reloaded result against the same layout. */
void
checkLayout(const NativeJson& manifest, std::uint64_t replicas, std::uint64_t version, bool fedAvg)
{
  const auto& roles = manifest.at("roles");
  if (!supportsReplicas(replicas) || !manifest.at("replicas").is_number_unsigned() ||
      manifest.at("replicas") != replicas || !roles.is_array() || roles.size() != replicas)
    throw std::runtime_error("Qwen member count differs from the prepared layout");
  const auto schema = manifest.value("recipe_schema", std::string{DOWN_SCHEMA});
  if (manifest.at("mode") != (fedAvg ? "fedavg" : "sync-dp"))
    throw std::runtime_error("Qwen request mode differs from the prepared layout");
  checkedPartition(manifest);
  const bool hasInterval = manifest.count("optimizer") != 0;
  const auto interval = hasInterval ? localInterval(manifest) : 1;
  if (hasInterval) {
    const auto& supported = manifest.at(fedAvg ? "supported_rounds" : "supported_steps");
    if (replicas != 4 || schema != TWO_BLOCK_SCHEMA || version != LOCAL_STEPS / interval ||
        manifest.at(fedAvg ? "supported_steps" : "supported_rounds") != NativeJson::array() ||
        !supported.is_array() || supported.size() != 1 || !supported.front().is_number_unsigned() ||
        supported.front() != version || manifest.value("adamw_resume", false))
      throw std::runtime_error("Qwen interval role or commit count differs from the prepared schedule");
  }
  else if (fedAvg || manifest.count("local_steps"))
    throw std::runtime_error("Qwen synchronous DP requires the AdamW recipe");
  // Each commit consumes one contiguous interval of local batches, including K=32.
  const auto steps = hasInterval ? LOCAL_STEPS : version;
  const auto dpSteps = fedAvg ? 0 : version;
  const auto batch = checkedGlobalBatch(manifest, schema, steps);
  const auto& geometry = manifest.at("geometry");
  if (!manifest.at("layout_steps").is_number_unsigned() || manifest.at("layout_steps") != dpSteps ||
      !manifest.at("layout_rounds").is_number_unsigned() ||
      manifest.at("layout_rounds") != (fedAvg ? version : 0) ||
      !geometry.at("batch_rows").is_number_unsigned() ||
      geometry.at("batch_rows") != (hasInterval ? LOCAL_BATCH_ROWS : BATCH) ||
      !geometry.at("sample_capacity").is_number_unsigned() ||
      geometry.at("sample_capacity") != BATCH)
    throw std::runtime_error("Qwen steps or batch geometry differ from the prepared layout");
  if (manifest.at("shard") != roles.front().at("shard") ||
      manifest.at("provider_identity") != roles.front().at("provider_identity"))
    throw std::runtime_error("Qwen first Provider and shard differ from the role table");

  std::set<std::string> providers;
  std::set<std::string> shardIds;
  for (std::size_t i = 0; i < replicas; ++i) {
    const auto localRows = roleBatchRows(manifest, i, batch / replicas);
    const auto rowsPerCommit = interval * localRows;
    const auto& role = roles.at(i);
    const auto& shard = role.at("shard");
    const auto& ranges = role.at("step_ranges");
    const auto provider = role.at("provider_identity").get<std::string>();
    const auto id = shard.at("id").get<std::string>();
    if (!role.at("role_index").is_number_unsigned() || role.at("role_index") != i ||
        provider.empty() || !providers.insert(provider).second ||
        id.empty() || !shardIds.insert(id).second)
      throw std::runtime_error("Qwen role has an invalid index, Provider or shard identity");
    if (!shard.at("rows").is_number_unsigned() || shard.at("rows") != steps * localRows ||
        !ranges.is_array() || ranges.size() != version)
      throw std::runtime_error("Qwen shard row count differs from the step table");
    for (std::size_t step = 0; step < version; ++step) {
      const auto& range = ranges.at(step);
      if (!range.at("begin").is_number_unsigned() || range.at("begin") != step * rowsPerCommit ||
          !range.at("count").is_number_unsigned() || range.at("count") != rowsPerCommit)
        throw std::runtime_error("Qwen step must consume its consecutive local microbatches");
    }
  }
}

void
checkModel(const NativeJson& manifest, const TrainingProgram& program)
{
  // Manifests prepared before the two-projection recipe used the down projection only.
  const auto schema = manifest.value("recipe_schema", std::string{DOWN_SCHEMA});
  if (schema == TWO_BLOCK_SCHEMA && !manifest.count("optimizer") &&
      manifest.at("adam_epsilon") != BLOCK_ADAM_EPSILON)
    throw std::runtime_error("Qwen two-block AdamW epsilon mismatch");
  const TrainingProgram expected(kTrainingModelKey, kPredictionModelKey, trainingLayout(schema),
                                 program.initialValues(), frozenDigest(schema));
  if (manifest.at("schema") != kManifestSchema || manifest.at("dataset") != "qwen" ||
      manifest.at("base_sha256") != BASE_SHA256 || manifest.at("program_digest") != program.digest() ||
      manifest.at("frozen_base_digest") != program.frozenBaseDigest() ||
      program.frozenBaseDigest() != expected.frozenBaseDigest() ||
      manifest.at("geometry").at("feature_width") != expected.layout().inputs.front().shape.at(1) ||
      program.layoutDigest() != expected.layoutDigest())
    throw std::runtime_error("Qwen model and program identity mismatch");
  const auto graph = [&manifest, &schema] (const std::string& kind) {
    const auto digest = manifest.at(kind + "_source_digest").get<std::string>();
    const auto bytes = readGraph(manifest.at(kind + "_model_file").get<std::string>(),
                                 digest, schema, kind == "training");
    const auto catalog = nativeParseJson(readFile(manifest.at(kind + "_catalog").get<std::string>()));
    if (digest != catalog.at("source").at("digest") ||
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
  const bool fedAvg = manifest.at("mode") == "fedavg";
  checkLayout(manifest, result.memberCount, result.finalVersion, fedAvg);
  const bool hasInterval = manifest.count("optimizer") != 0;
  if (result.optimizerDigest.empty() != hasInterval || (hasInterval && held.size() != 32))
    throw std::runtime_error("Qwen saved optimizer state or holdout differs from the recipe");
  report.check("new-process-result-load",
               result.frozenBaseDigest == program.frozenBaseDigest() &&
               result.parameters.size() == program.layout().parameters.size(),
               "saved result differs from the frozen model or training plan");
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
  if (manifest.value("optimizer", std::string{}) != "sgd") {
    report.check("holdout-loss-decreased", adapted.crossEntropy < base.crossEntropy,
                 "candidate cross entropy did not decrease");
    report.check("holdout-accuracy-increased", adapted.correct > base.correct,
                 "candidate Top-1 accuracy did not increase");
  }
  runtime->close();
  report.check("runtime-drained", runtime->drain(std::chrono::milliseconds(30000)),
               "prediction runtime did not drain");
  return report.finish();
}

} // namespace qwen_probe

#endif // NDNSF_TESTS_FIXTURES_SPEC294_QWEN_PROBE_BRANCH_HPP
