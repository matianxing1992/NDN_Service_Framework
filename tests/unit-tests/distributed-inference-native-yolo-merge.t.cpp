#include "tests/boost-test.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeYoloMergeRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace ndnsf::di::test {
namespace {
NativeSelectionProjectionV3 mergeProjection()
{
  NativeSelectionProjectionV3 projection;
  auto& assembly = projection.assembly;
  assembly.selectedRole = "Merge";
  assembly.mergeKind = "NATIVE_POSTPROCESS";
  assembly.postprocessIdentity = "YOLO26n-canonical-detection-rows";
  assembly.postprocessOutputName = "predictions";
  assembly.postprocessConfidenceThreshold = .001;
  assembly.postprocessSort = "confidence-desc,class-asc,xyxy-asc";
  assembly.artifactDigest = "sha256:" + std::string(64, 'c');
  assembly.recipeDigest = "sha256:" + std::string(64, 'd');
  assembly.expectedOutputs = {{"predictions", "float32", {"1", "300", "6"}}};
  return projection;
}

NativeModelRunnerSpec withEvidence(NativeModelRunnerSpec spec)
{
  for (const auto& entry : std::map<std::string, std::string>{
         {"evidence.providerName", "/provider/merge"},
         {"evidence.providerBootId", "boot-1"},
         {"evidence.epoch", "1"}, {"evidence.createdAtMs", "1"},
         {"evidence.modelDigest", "sha256:" + std::string(64, 'a')},
         {"evidence.planDigest", "sha256:" + std::string(64, 'b')},
         {"evidence.artifactDigest", "sha256:" + std::string(64, 'c')}}) {
    spec.metadata[entry.first] = entry.second;
  }
  return spec;
}

NativeModelRunnerSpec mergeSpec()
{
  return withEvidence(nativeYoloMergeRunnerSpecFromProjection(mergeProjection()));
}

NativeSelectionProjectionV3 one2OneProjection(
  const std::array<std::string, 6>& names)
{
  auto projection = mergeProjection();
  projection.assembly.postprocessIdentity =
    NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY;
  projection.assembly.expectedInputs = {
    {names[0], "float32", {"1", "4", "4", "8"}},
    {names[1], "float32", {"1", "4", "4", "8"}},
    {names[2], "float32", {"1", "4", "2", "4"}},
    {names[3], "float32", {"1", "4", "2", "4"}},
    {names[4], "float32", {"1", "4", "1", "2"}},
    {names[5], "float32", {"1", "4", "1", "2"}},
  };
  return projection;
}

RoleExecutionContext mergeInputs(
  bool detections, std::array<int, 3> grids = {80, 40, 20},
  std::size_t detectionScale = 0, bool groupByBranch = false,
  std::array<int, 3> widths = {0, 0, 0},
  std::array<std::size_t, 3> classCounts = {80, 80, 80},
  int detectionY = 0, int detectionX = 0,
  std::array<float, 4> detectedBox = {1.0f, 1.0f, 1.0f, 1.0f},
  std::array<std::string, 6> admittedNames = {},
  std::size_t extraScoreClass = 0)
{
  RoleExecutionContext context;
  std::array<std::vector<NamedTensor>, 2> groupedTensors;
  for (int scale = 0; scale < 3; ++scale) {
    for (int branch = 2; branch <= 3; ++branch) {
      const auto grid = grids[scale];
      const auto width = widths[scale] == 0 ? grid : widths[scale];
      const auto plane = static_cast<std::size_t>(grid) *
        static_cast<std::size_t>(width);
      const auto channels = branch == 2 ? std::size_t{4} : classCounts[scale];
      const auto component = "one2one_cv" + std::to_string(branch) + "." +
        std::to_string(scale);
      const auto name = admittedNames[2 * static_cast<std::size_t>(scale) +
                                      static_cast<std::size_t>(branch - 2)].empty()
        ? "/model/model.23/" + component + "/" + component +
          ".2/Conv_output_0"
        : admittedNames[2 * static_cast<std::size_t>(scale) +
                        static_cast<std::size_t>(branch - 2)];
      const auto scope = "input-" + std::to_string(scale) + "-" + std::to_string(branch);
      std::vector<float> values(channels * plane, branch == 2 ? 1.0f : -100.0f);
      if (detections && static_cast<std::size_t>(scale) == detectionScale) {
        const auto cell = static_cast<std::size_t>(detectionY) *
          static_cast<std::size_t>(width) + static_cast<std::size_t>(detectionX);
        if (branch == 2) {
          values[cell] = detectedBox[0];
          values[plane + cell] = detectedBox[1];
          values[2 * plane + cell] = detectedBox[2];
          values[3 * plane + cell] = detectedBox[3];
        }
        else {
          values[cell] = 0.0f;
          if (channels > 1) {
            values[plane + cell] = 0.0f;
          }
          if (extraScoreClass != 0 && extraScoreClass < channels) {
            values[extraScoreClass * plane + cell] = 0.0f;
          }
          if (static_cast<std::size_t>(detectionX + 1) <
              static_cast<std::size_t>(width)) {
            values[cell + 1] = 0.0f;
          }
        }
      }
      std::vector<std::uint8_t> bytes(values.size() * sizeof(float));
      std::memcpy(bytes.data(), values.data(), bytes.size());
      auto tensor = makeFloat32Tensor(
        name, {1, static_cast<std::int64_t>(channels),
               static_cast<std::int64_t>(grid), static_cast<std::int64_t>(width)},
        bytes);
      if (groupByBranch) {
        groupedTensors[static_cast<std::size_t>(branch - 2)].push_back(std::move(tensor));
      }
      else {
        DependencyEdge edge;
        edge.scope = scope;
        edge.tensors = {name};
        context.inputEdgesByScope[scope] = edge;
        context.inputsByScope[scope] = makeEncodedTensorBundle(scope, {tensor});
      }
    }
  }
  if (groupByBranch) {
    for (int branch = 2; branch <= 3; ++branch) {
      const auto scope = "input-group-" + std::to_string(branch);
      const auto& bundleTensors = groupedTensors[static_cast<std::size_t>(branch - 2)];
      DependencyEdge edge;
      edge.scope = scope;
      for (const auto& tensor : bundleTensors) edge.tensors.push_back(tensor.name);
      context.inputEdgesByScope[scope] = std::move(edge);
      context.inputsByScope[scope] = makeEncodedTensorBundle(scope, bundleTensors);
    }
  }
  return context;
}

RoleExecutionContext mergeInputsWithRepeatedProviderBundles(bool detections)
{
  auto individualInputs = mergeInputs(detections);
  std::map<std::string, NamedTensor> tensorsByName;
  for (const auto& item : individualInputs.inputsByScope) {
    for (auto& tensor : decodeTensorBundle(item.second.payload)) {
      tensorsByName.emplace(tensor.name, std::move(tensor));
    }
  }

  std::array<std::vector<std::string>, 2> namesByProvider;
  for (const auto& item : tensorsByName) {
    const auto provider = item.first.find("one2one_cv2.0/") != std::string::npos ||
                          item.first.find("one2one_cv3.0/") != std::string::npos ? 0 : 1;
    namesByProvider[provider].push_back(item.first);
  }

  RoleExecutionContext context;
  std::size_t scopeIndex = 0;
  for (const auto& item : tensorsByName) {
    const auto provider = item.first.find("one2one_cv2.0/") != std::string::npos ||
                          item.first.find("one2one_cv3.0/") != std::string::npos ? 0 : 1;
    const auto scope = "provider-bundle-" + std::to_string(scopeIndex++);
    DependencyEdge edge;
    edge.scope = scope;
    edge.tensors = {item.first};
    edge.bundleTensorNames = namesByProvider[provider];
    std::vector<NamedTensor> bundleTensors;
    for (const auto& name : edge.bundleTensorNames) {
      bundleTensors.push_back(tensorsByName.at(name));
    }
    context.inputEdgesByScope[scope] = std::move(edge);
    context.inputsByScope[scope] = makeEncodedTensorBundle(scope, bundleTensors);
  }
  return context;
}

NamedTensor mergeOutput(const NativeModelRunnerSpec& spec, const RoleExecutionContext& context)
{
  auto runner = makeNativeYoloMergeRunner(spec);
  const auto result = runner->run(context);
  const auto tensors = decodeTensorBundle(result.at("final-response").payload);
  BOOST_REQUIRE_EQUAL(tensors.size(), 1);
  BOOST_REQUIRE(runner->executionEvidence());
  BOOST_CHECK(runner->executionEvidence()->runnerKind == RunnerKind::NativeYoloPostprocess);
  return tensors.front();
}
}

BOOST_AUTO_TEST_CASE(NativeYoloMergeComputesCanonicalRowsAndBudget)
{
  auto spec = mergeSpec();
  auto output = mergeOutput(spec, mergeInputs(true));
  BOOST_CHECK(output.shape == std::vector<std::int64_t>({1, 3, 6}));
  const std::vector<float> expected{
    -4, -4, 12, 12, .5f, 0,
     4, -4, 20, 12, .5f, 0,
    -4, -4, 12, 12, .5f, 1};
  BOOST_REQUIRE_EQUAL(output.payload.size(), expected.size() * sizeof(float));
  BOOST_CHECK_EQUAL(std::memcmp(output.payload.data(), expected.data(), output.payload.size()), 0);
  output = mergeOutput(mergeSpec(), mergeInputs(true, {80, 40, 20}, 0, true));
  BOOST_CHECK(output.shape == std::vector<std::int64_t>({1, 3, 6}));
  BOOST_REQUIRE_EQUAL(output.payload.size(), expected.size() * sizeof(float));
  BOOST_CHECK_EQUAL(std::memcmp(output.payload.data(), expected.data(), output.payload.size()), 0);
  output = mergeOutput(mergeSpec(), mergeInputs(true, {4, 2, 1}));
  BOOST_CHECK(output.shape == std::vector<std::int64_t>({1, 3, 6}));
  BOOST_REQUIRE_EQUAL(output.payload.size(), expected.size() * sizeof(float));
  BOOST_CHECK_EQUAL(std::memcmp(output.payload.data(), expected.data(), output.payload.size()), 0);
  output = mergeOutput(mergeSpec(), mergeInputs(true, {4, 2, 1}, 2));
  const std::vector<float> coarsestScaleExpected{
    -16, -16, 48, 48, .5f, 0,
    -16, -16, 48, 48, .5f, 1};
  BOOST_CHECK(output.shape == std::vector<std::int64_t>({1, 2, 6}));
  BOOST_REQUIRE_EQUAL(output.payload.size(), coarsestScaleExpected.size() * sizeof(float));
  BOOST_CHECK_EQUAL(std::memcmp(output.payload.data(), coarsestScaleExpected.data(),
                                output.payload.size()), 0);
  BOOST_CHECK_THROW(mergeOutput(mergeSpec(), mergeInputs(false, {4, 3, 1})),
                    std::invalid_argument);
  spec.metadata["expectedOutputShape"] = "1,2,6";
  output = mergeOutput(spec, mergeInputs(true));
  BOOST_CHECK(output.shape == std::vector<std::int64_t>({1, 2, 6}));
  BOOST_CHECK_EQUAL(std::memcmp(output.payload.data(), expected.data(), output.payload.size()), 0);
}

BOOST_AUTO_TEST_CASE(NativeYoloMergeUsesAdmittedClassCountAndRectangularGeometry)
{
  const std::array<int, 3> heights{4, 2, 1};
  const std::array<int, 3> widths{8, 4, 2};
  const std::array<std::size_t, 3> classCounts{3, 3, 3};
  const auto output = mergeOutput(
    mergeSpec(), mergeInputs(true, heights, 0, false, widths, classCounts, 2, 5,
                             {1.0f, 2.0f, 3.0f, 4.0f}));
  BOOST_CHECK(output.shape == std::vector<std::int64_t>({1, 3, 6}));
  const std::vector<float> expected{
    36, 4, 68, 52, .5f, 0,
    44, 12, 60, 28, .5f, 0,
    36, 4, 68, 52, .5f, 1};
  BOOST_REQUIRE_EQUAL(output.payload.size(), expected.size() * sizeof(float));
  BOOST_CHECK_EQUAL(std::memcmp(output.payload.data(), expected.data(),
                                output.payload.size()), 0);

  const std::array<std::size_t, 3> wrongClassCounts{3, 3, 4};
  BOOST_CHECK_EXCEPTION(mergeOutput(mergeSpec(), mergeInputs(false, heights, 0, false,
                                                             widths, wrongClassCounts)),
    std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "YOLO Merge scales do not agree on class count";
    });
  const std::array<int, 3> wrongWidths{8, 4, 3};
  BOOST_CHECK_EXCEPTION(mergeOutput(mergeSpec(), mergeInputs(false, heights, 0, false,
                                                             wrongWidths, classCounts)),
    std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "YOLO Merge scales do not match one input resolution";
    });
}

BOOST_AUTO_TEST_CASE(NativeYoloMergeUsesExplicitOne2OneInputOrder)
{
  const std::array<std::string, 6> names{
    "/toy/box-8", "/toy/score-8",
    "/toy/box-16", "/toy/score-16",
    "/toy/box-32", "/toy/score-32"};
  const std::array<int, 3> heights{4, 2, 1};
  const std::array<int, 3> widths{8, 4, 2};
  const std::array<std::size_t, 3> classCounts{4, 4, 4};
  const auto projection = one2OneProjection(names);
  const auto spec = withEvidence(
    nativeYoloMergeRunnerSpecFromProjection(projection));
  BOOST_REQUIRE_EQUAL(spec.metadata.count("postprocessInputNames"), 1u);
  const auto expectedNames = nativeCanonicalJson(NativeJson(
    std::vector<std::string>(names.begin(), names.end())));
  BOOST_CHECK_EQUAL(spec.metadata.at("postprocessInputNames"), expectedNames);
  BOOST_CHECK(!validateNativePreparedRunnerSpec(projection, spec));

  const auto context = mergeInputs(
    true, heights, 0, false, widths, classCounts, 2, 5,
    {1.0f, 2.0f, 3.0f, 4.0f}, names, 3);
  const auto output = mergeOutput(spec, context);
  BOOST_CHECK(output.shape == std::vector<std::int64_t>({1, 4, 6}));
  const std::vector<float> expected{
    36, 4, 68, 52, .5f, 0,
    44, 12, 60, 28, .5f, 0,
    36, 4, 68, 52, .5f, 1,
    36, 4, 68, 52, .5f, 3};
  BOOST_REQUIRE_EQUAL(output.payload.size(), expected.size() * sizeof(float));
  BOOST_CHECK_EQUAL(std::memcmp(output.payload.data(), expected.data(),
                                output.payload.size()), 0);

  auto swappedMetadata = spec;
  swappedMetadata.metadata["postprocessInputNames"] = nativeCanonicalJson(
    NativeJson(std::vector<std::string>{names[1], names[0], names[2],
                                        names[3], names[4], names[5]}));
  BOOST_CHECK_EQUAL(
    validateNativePreparedRunnerSpec(projection, swappedMetadata).value_or(""),
    "DI_PROVIDER_NATIVE_MERGE_METADATA_MISMATCH");

  for (const auto& failure : {0, 1, 2}) {
    auto badSpec = spec;
    if (failure == 0) badSpec.metadata.erase("postprocessInputNames");
    else if (failure == 1) badSpec.metadata["postprocessInputNames"] = "not-json";
    else badSpec.metadata["postprocessInputNames"] = nativeCanonicalJson(
      NativeJson(std::vector<std::string>{names[0], names[0], names[2],
                                          names[3], names[4], names[5]}));
    BOOST_CHECK_THROW(makeNativeYoloMergeRunner(badSpec), std::invalid_argument);
  }
  auto foreignName = spec;
  foreignName.metadata["postprocessInputNames"] = nativeCanonicalJson(
    NativeJson(std::vector<std::string>{names[0], names[1], names[2],
                                        names[3], names[4], "/foreign"}));
  auto foreignRunner = makeNativeYoloMergeRunner(foreignName);
  BOOST_CHECK_THROW(foreignRunner->run(context), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeYoloMergeOne2OneOrderIsExactAndLegacyIsUnreordered)
{
  BOOST_CHECK_EQUAL(mergeSpec().metadata.count("postprocessInputNames"), 0u);
  const std::array<std::string, 6> names{
    "/toy/box-8", "/toy/score-8",
    "/toy/box-16", "/toy/score-16",
    "/toy/box-32", "/toy/score-32"};
  const std::vector<NativeAssemblyTensorContractV3> boundary{
    {names[0], "float32", {"1", "4", "4", "8"}},
    {names[2], "float32", {"1", "4", "2", "4"}},
    {names[4], "float32", {"1", "4", "1", "2"}},
    {names[1], "float32", {"1", "4", "4", "8"}},
    {names[3], "float32", {"1", "4", "2", "4"}},
    {names[5], "float32", {"1", "4", "1", "2"}},
  };
  const auto postprocessing = NativeJson{{"inputNames",
    std::vector<std::string>(names.begin(), names.end())}};
  const auto ordered = nativeYoloOrderedPostprocessInputs(
    NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY, postprocessing, boundary);
  BOOST_REQUIRE_EQUAL(ordered.size(), names.size());
  for (std::size_t i = 0; i < names.size(); ++i)
    BOOST_CHECK_EQUAL(ordered[i].name, names[i]);
  const auto legacy = nativeYoloOrderedPostprocessInputs(
    NATIVE_YOLO_POSTPROCESS_LEGACY_IDENTITY, postprocessing, boundary);
  BOOST_REQUIRE_EQUAL(legacy.size(), boundary.size());
  for (std::size_t i = 0; i < boundary.size(); ++i)
    BOOST_CHECK_EQUAL(legacy[i].name, boundary[i].name);

  auto duplicate = postprocessing;
  duplicate["inputNames"][1] = duplicate["inputNames"][0];
  BOOST_CHECK_THROW(nativeYoloOrderedPostprocessInputs(
    NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY, duplicate, boundary),
    std::invalid_argument);
  auto foreign = postprocessing;
  foreign["inputNames"][5] = "/foreign";
  BOOST_CHECK_THROW(nativeYoloOrderedPostprocessInputs(
    NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY, foreign, boundary),
    std::invalid_argument);
  auto five = postprocessing;
  five["inputNames"].erase(5);
  BOOST_CHECK_THROW(nativeYoloOrderedPostprocessInputs(
    NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY, five, boundary),
    std::invalid_argument);
  auto duplicateBoundary = boundary;
  duplicateBoundary[1].name = duplicateBoundary[0].name;
  BOOST_CHECK_THROW(nativeYoloOrderedPostprocessInputs(
    NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY, postprocessing, duplicateBoundary),
    std::invalid_argument);
  BOOST_CHECK_THROW(nativeYoloOrderedPostprocessInputs(
    NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY, NativeJson::object(), boundary),
    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeYoloMergePreservesEmptyDetectionResult)
{
  const auto output = mergeOutput(mergeSpec(), mergeInputs(false));
  BOOST_CHECK(output.shape == std::vector<std::int64_t>({1, 0, 6}));
  BOOST_CHECK(output.payload.empty());
}

BOOST_AUTO_TEST_CASE(NativeYoloMergeAcceptsRepeatedCompleteProviderBundles)
{
  const auto output = mergeOutput(mergeSpec(), mergeInputs(true));
  const auto bundledOutput = mergeOutput(
    mergeSpec(), mergeInputsWithRepeatedProviderBundles(true));
  BOOST_CHECK_EQUAL(bundledOutput.name, output.name);
  BOOST_CHECK(bundledOutput.shape == output.shape);
  BOOST_CHECK(bundledOutput.payload == output.payload);

  auto conflicting = mergeInputsWithRepeatedProviderBundles(true);
  auto& bundle = conflicting.inputsByScope.begin()->second;
  auto tensors = decodeTensorBundle(bundle.payload);
  tensors.front().payload.front() ^= 1;
  bundle = makeEncodedTensorBundle(bundle.name, tensors);
  BOOST_CHECK_THROW(makeNativeYoloMergeRunner(mergeSpec())->run(conflicting),
                    std::invalid_argument);

  auto omittedEndpoint = mergeInputsWithRepeatedProviderBundles(true);
  auto edge = omittedEndpoint.inputEdgesByScope.begin();
  const auto endpointName = edge->second.tensors.front();
  edge->second.bundleTensorNames.erase(
    std::remove(edge->second.bundleTensorNames.begin(),
                edge->second.bundleTensorNames.end(), endpointName),
    edge->second.bundleTensorNames.end());
  auto& omittedBundle = omittedEndpoint.inputsByScope.at(edge->first);
  auto incompleteBundle = decodeTensorBundle(omittedBundle.payload);
  incompleteBundle.erase(
    std::remove_if(incompleteBundle.begin(), incompleteBundle.end(),
                   [&] (const auto& tensor) { return tensor.name == endpointName; }),
    incompleteBundle.end());
  omittedBundle = makeEncodedTensorBundle(omittedBundle.name, incompleteBundle);
  BOOST_CHECK_THROW(makeNativeYoloMergeRunner(mergeSpec())->run(omittedEndpoint),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeYoloMergeRejectsUnknownPostprocessIdentity)
{
  auto spec = mergeSpec();
  spec.metadata["postprocessIdentity"] = "different-postprocessor";
  BOOST_CHECK_THROW(makeNativeYoloMergeRunner(spec), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeYoloMergeRejectsMalformedNumericMetadata)
{
  for (const auto& value : {"0.001suffix", "nan", "inf", "-0.1", "1.1"}) {
    auto spec = mergeSpec();
    spec.metadata["postprocessConfidenceThreshold"] = value;
    BOOST_CHECK_THROW(makeNativeYoloMergeRunner(spec), std::invalid_argument);
  }
  auto spec = mergeSpec();
  spec.metadata["expectedOutputShape"] = "1,300,6,";
  BOOST_CHECK_THROW(makeNativeYoloMergeRunner(spec), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeYoloMergeRejectsWrongOutputType)
{
  NativeSelectionProjectionV3 projection;
  projection.assembly.selectedRole = "Merge";
  projection.assembly.mergeKind = "NATIVE_POSTPROCESS";
  projection.assembly.postprocessOutputName = "predictions";
  projection.assembly.expectedOutputs = {{"predictions", "int64", {"1", "300", "6"}}};
  BOOST_CHECK_THROW(nativeYoloMergeRunnerSpecFromProjection(projection), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(NativeYoloMergeBindsPreparedOutputBudgetToSelection)
{
  const auto projection = mergeProjection();
  auto spec = mergeSpec();
  BOOST_REQUIRE(!validateNativePreparedRunnerSpec(projection, spec));
  spec.metadata["expectedOutputShape"] = "1,1,6";
  BOOST_CHECK_EQUAL(validateNativePreparedRunnerSpec(projection, spec).value_or(""),
                    "DI_PROVIDER_NATIVE_MERGE_METADATA_MISMATCH");
}

BOOST_AUTO_TEST_CASE(NativeYoloMergeRejectsMissingOrMalformedDependency)
{
  auto runner = makeNativeYoloMergeRunner(mergeSpec());
  auto context = mergeInputs(false);
  context.inputsByScope.erase(context.inputsByScope.begin());
  BOOST_CHECK_THROW(runner->run(context), std::invalid_argument);

  context = mergeInputs(false);
  const auto scope = context.inputEdgesByScope.begin()->first;
  auto selectedTensors = decodeTensorBundle(context.inputsByScope.at(scope).payload);
  auto extra = makeFloat32Tensor("/foreign", {1}, std::vector<std::uint8_t>(sizeof(float)));
  context.inputEdgesByScope.at(scope).tensors.push_back(extra.name);
  selectedTensors.push_back(std::move(extra));
  context.inputsByScope[scope] = makeEncodedTensorBundle(scope, selectedTensors);
  BOOST_CHECK_THROW(runner->run(context), std::invalid_argument);

  context = mergeInputs(false);
  auto& bundle = context.inputsByScope.begin()->second;
  auto tensors = decodeTensorBundle(bundle.payload);
  tensors.front().shape = {1, 4, 1, 6400};
  bundle = makeEncodedTensorBundle(context.inputEdgesByScope.begin()->first, tensors);
  BOOST_CHECK_THROW(runner->run(context), std::invalid_argument);
}
} // namespace ndnsf::di::test
