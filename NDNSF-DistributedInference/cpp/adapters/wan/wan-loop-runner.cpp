#include "wan-loop-runner.hpp"

#include "wan-unipc.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ndnsf::di::wan {
namespace {

// The serving Provider names the ONNX runner after the assembled graph
// ("dit/full/rank-0"), while the catalog role is "/dit/single". Match the
// leading role segment in either spelling instead of a fixed "/dit/" infix.
bool
isDitRole(const std::string& role)
{
  std::string trimmed = role;
  while (!trimmed.empty() && trimmed.front() == '/')
    trimmed.erase(trimmed.begin());
  return trimmed == "dit" || trimmed.rfind("dit/", 0) == 0;
}

const NamedTensorView*
findView(const std::vector<NamedTensorView>& views, const std::string& name)
{
  const auto found = std::find_if(views.begin(), views.end(),
    [&name] (const auto& view) { return view.name == name; });
  return found == views.end() ? nullptr : &*found;
}

std::vector<float>
floatsOf(const NamedTensorView& view, const std::string& what)
{
  if (view.elementType != TensorElementType::Float32 || view.payload.size() % sizeof(float) != 0)
    throw std::runtime_error("Wan denoise loop " + what + " is not float32");
  std::vector<float> values(view.payload.size() / sizeof(float));
  if (!values.empty())
    std::memcpy(values.data(), view.payload.data(), view.payload.size());
  return values;
}

// Re-emit a request-scoped bundle under the graph input name the DiT subgraph
// declares, so one admitted condition can feed either CFG branch.
TensorBundle
rebindBundle(const TensorBundle& source, const std::string& name)
{
  auto views = decodeTensorBundleViews(source);
  if (views.size() != 1)
    throw std::runtime_error("Wan denoise loop condition bundle is not a single tensor");
  auto tensor = std::move(views.front());
  tensor.name = name;
  TensorBundle bundle;
  bundle.name = name;
  bundle.payload = encodeTensorBundleViews({std::move(tensor)});
  bundle.expectedBytes = bundle.payload.size();
  return bundle;
}

TensorBundle
bundleOf(const std::string& slot, const std::string& name,
         const std::vector<std::int64_t>& shape, const std::vector<float>& values)
{
  NamedTensorView view{name, TensorElementType::Float32, shape,
    ndn::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(values.data()),
                                  values.size() * sizeof(float))};
  TensorBundle bundle;
  bundle.payload = encodeTensorBundleViews({view});
  return bundle;
}

} // namespace

WanLoopModelRunner::WanLoopModelRunner(std::shared_ptr<NativeModelRunner> child, Config config)
  : m_child(std::move(child))
  , m_config(std::move(config))
{
  if (!m_child)
    throw std::invalid_argument("Wan denoise loop requires a DiT runner");
  if (m_config.steps == 0)
    throw std::invalid_argument("Wan denoise loop requires a bounded step count");
  if (!(m_config.guidance > 0.0) || !(m_config.shift > 0.0))
    throw std::invalid_argument("Wan denoise loop requires positive guidance and shift");
}

std::map<std::string, TensorBundle>
WanLoopModelRunner::run(const RoleExecutionContext& ctx)
{
  // The sealed step runner hands its child the graph-named inputs through
  // `inputsByScope`; a direct call still carries them per step slot. A request
  // tensor that no step slot declares (the negative CFG condition) stays inside
  // the admitted payload bundle, so the lookup also searches every encoded
  // bundle for a tensor with the requested name.
  const auto tensorNamed = [&ctx] (const std::string& name) -> std::optional<TensorBundle> {
    const auto scoped = ctx.inputsByScope.find(name);
    if (scoped != ctx.inputsByScope.end())
      return scoped->second;
    const auto slotted = ctx.stepInputsBySlot.find(name);
    if (slotted != ctx.stepInputsBySlot.end())
      return slotted->second;
    for (const auto& [scope, bundle] : ctx.inputsByScope) {
      if (!isEncodedTensorBundle(bundle.payload))
        continue;
      auto views = decodeTensorBundleViews(bundle);
      const auto found = std::find_if(views.begin(), views.end(),
        [&name] (const auto& view) { return view.name == name; });
      if (found == views.end())
        continue;
      TensorBundle narrowed;
      narrowed.name = name;
      narrowed.payload = encodeTensorBundleViews({std::move(*found)});
      narrowed.expectedBytes = narrowed.payload.size();
      return narrowed;
    }
    return std::nullopt;
  };

  auto latentBundle = tensorNamed(m_config.latentSlot);
  if (!latentBundle)
    throw std::runtime_error("Wan denoise loop has no latent input");
  const auto latentViews = decodeTensorBundleViews(*latentBundle);
  const auto* latentView = findView(latentViews, m_config.latentSlot);
  if (latentView == nullptr && !latentViews.empty())
    latentView = &latentViews.front();
  if (latentView == nullptr)
    throw std::runtime_error("Wan denoise loop latent input is empty");
  const auto latentShape = latentView->shape;
  auto latent = floatsOf(*latentView, "latent");

  // Classifier-free guidance needs both conditions. The request carries the
  // negative condition beside the positive one; falling back to a single
  // condition would silently disable guidance, so a missing negative condition
  // is an error rather than a degraded sample.
  auto positiveBundle = tensorNamed(m_config.positiveContextSlot);
  if (!positiveBundle)
    positiveBundle = tensorNamed(m_config.contextSlot);
  auto negativeBundle = tensorNamed(m_config.negativeContextSlot);
  const auto* positive = positiveBundle ? &*positiveBundle : nullptr;
  const auto* negative = negativeBundle ? &*negativeBundle : nullptr;
  const auto scopeList = [&ctx] {
    std::string names;
    for (const auto& [name, bundle] : ctx.inputsByScope) {
      if (!names.empty())
        names += ',';
      names += name;
    }
    for (const auto& [name, bundle] : ctx.stepInputsBySlot) {
      if (!names.empty())
        names += ',';
      names += "slot:" + name;
    }
    return names;
  };
  if (positive == nullptr)
    throw std::runtime_error("Wan denoise loop has no condition context (scopes: " +
                             scopeList() + ")");
  if (negative == nullptr)
    throw std::runtime_error("Wan denoise loop has no negative context (scopes: " +
                             scopeList() + ")");
  const auto videoValidBundle = tensorNamed(m_config.videoValidSlot);
  const auto* videoValid = videoValidBundle ? &*videoValidBundle : nullptr;

  WanUniPc sampler(m_config.steps, m_config.shift, latent);
  const auto guard = [&ctx] { if (ctx.executionGuard) ctx.executionGuard(); };
  const auto loopStart = std::chrono::steady_clock::now();
  std::string outputPort;
  std::uint64_t iteration = 0;
  while (!sampler.finished()) {
    guard();
    const auto step = sampler.stepIndex();
    const std::int64_t timestep = sampler.timestep();
    const std::vector<float> current = sampler.latent();
    const auto predict = [&] (const TensorBundle& context) {
      std::vector<std::uint8_t> timestepBytes(sizeof(std::int64_t));
      std::memcpy(timestepBytes.data(), &timestep, sizeof(timestep));
      NamedTensorView timestepValue{m_config.timestepSlot, TensorElementType::Int64, {1},
        ndn::span<const std::uint8_t>(timestepBytes.data(), timestepBytes.size())};
      RoleExecutionContext child = ctx;
      child.stepInputsBySlot.clear();
      child.inputsByScope.clear();
      child.inputsByScope.emplace(m_config.latentSlot, bundleOf(m_config.latentSlot,
        "latent", latentShape, current));
      child.inputsByScope.emplace(m_config.contextSlot,
        rebindBundle(context, m_config.contextSlot));
      TensorBundle timestepBundle;
      timestepBundle.payload = encodeTensorBundleViews({timestepValue});
      child.inputsByScope.emplace(m_config.timestepSlot, std::move(timestepBundle));
      if (videoValid != nullptr)
        child.inputsByScope.emplace(m_config.videoValidSlot, *videoValid);
      auto outputs = m_child->run(child);
      if (outputs.size() != 1)
        throw std::runtime_error("Wan denoise loop child returned " +
                                 std::to_string(outputs.size()) + " outputs");
      auto entry = outputs.begin();
      if (outputPort.empty())
        outputPort = entry->first;
      else if (outputPort != entry->first)
        throw std::runtime_error("Wan denoise loop child changed its output port");
      const auto views = decodeTensorBundleViews(entry->second);
      if (views.empty())
        throw std::runtime_error("Wan denoise loop child returned an empty bundle");
      return floatsOf(views.front(), "prediction");
    };
    auto conditioned = predict(*positive);
    auto unconditioned = predict(*negative);
    sampler.advance(step, conditioned, unconditioned,
                    static_cast<float>(m_config.guidance), guard);
    ++iteration;
    if (ctx.streamEventSink) {
      const auto event = nativeCanonicalJson(NativeJson{
        {"schema", "ndnsf-di-wan-denoise-progress-v1"}, {"completed", iteration},
        {"total", m_config.steps}});
      if (!ctx.streamEventSink({event.begin(), event.end()}))
        throw std::runtime_error("Wan denoise progress publication failed");
    }
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - loopStart).count();
    std::fprintf(stderr, "NDNSF_DI_PROVIDER_LOOP_PROGRESS iteration=%llu total=%llu"
                 " elapsed_ms=%lld\n",
                 static_cast<unsigned long long>(iteration),
                 static_cast<unsigned long long>(m_config.steps),
                 static_cast<long long>(elapsedMs));
  }
  const auto loopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - loopStart).count();
  std::fprintf(stderr, "NDNSF_DI_PROVIDER_LOOP_DONE iterations=%llu total_ms=%lld"
               " avg_step_ms=%.1f\n",
               static_cast<unsigned long long>(iteration),
               static_cast<long long>(loopMs),
               iteration == 0 ? 0.0 : static_cast<double>(loopMs) / iteration);
  if (!m_config.outputSlot.empty())
    outputPort = m_config.outputSlot;
  std::map<std::string, TensorBundle> result;
  result.emplace(outputPort, bundleOf(outputPort, outputPort,
    latentShape, sampler.latent()));
  return result;
}

std::optional<ExecutionEvidence>
WanLoopModelRunner::executionEvidenceSnapshot() const
{
  return m_child->executionEvidenceSnapshot();
}

std::optional<NativeRuntimeMetrics>
WanLoopModelRunner::runtimeMetricsSnapshot() const
{
  return m_child->runtimeMetricsSnapshot();
}

std::shared_ptr<NativeModelRunner>
decorateWanDenoiseLoop(const NativeModelRunnerSpec& spec,
                       std::shared_ptr<NativeModelRunner> runner,
                       const std::string& deploymentLoop)
{
  if (!runner)
    return runner;
  std::string encoded;
  const char* source = "metadata";
  if (const auto found = spec.metadata.find("wanDenoiseLoop");
      found != spec.metadata.end() && !found->second.empty())
    encoded = found->second;
  // The sealed deployment carries the loop parameters, so the sampled run is
  // reproducible from its configuration identity. Roles outside the denoiser
  // never take this path, and an empty deployment value keeps the plain runner.
  if (encoded.empty() && !deploymentLoop.empty() && isDitRole(spec.role)) {
    source = "deployment";
    encoded = deploymentLoop;
  }
  if (encoded.empty())
    return runner;
  const auto value = nativeParseJson(encoded);
  WanLoopModelRunner::Config config;
  config.steps = value.at("steps").get<std::uint64_t>();
  if (value.contains("shift"))
    config.shift = value.at("shift").get<double>();
  if (value.contains("guidance"))
    config.guidance = value.at("guidance").get<double>();
  const auto slot = [&value] (const char* key, const std::string& fallback) {
    return value.contains(key) ? value.at(key).get<std::string>() : fallback;
  };
  config.latentSlot = slot("latent_slot", config.latentSlot);
  config.outputSlot = slot("output_slot", std::string());
  config.positiveContextSlot = slot("positive_context_slot", config.positiveContextSlot);
  config.negativeContextSlot = slot("negative_context_slot", config.negativeContextSlot);
  config.contextSlot = slot("context_slot", config.contextSlot);
  config.timestepSlot = slot("timestep_slot", config.timestepSlot);
  config.videoValidSlot = slot("video_valid_slot", config.videoValidSlot);
  std::fprintf(stderr, "NDNSF_DI_WAN_DENOISE_LOOP_DECISION active=1 role=%s source=%s"
               " steps=%llu guidance=%.6g shift=%.6g\n", spec.role.c_str(), source,
               static_cast<unsigned long long>(config.steps), config.guidance, config.shift);
  return std::make_shared<WanLoopModelRunner>(std::move(runner), std::move(config));
}

} // namespace ndnsf::di::wan
