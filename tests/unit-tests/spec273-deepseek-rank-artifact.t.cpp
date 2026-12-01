#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-rank-artifact.hpp"

#include <onnx/onnx_pb.h>

#include <boost/test/unit_test.hpp>

#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace ndnsf::di::deepseek;

namespace {

std::vector<std::uint8_t>
frozenModel(std::vector<float> values, std::vector<std::int64_t> dims)
{
  onnx::ModelProto model;
  model.set_ir_version(7);
  model.mutable_graph()->set_name("rank-artifact-fixture");
  auto* initializer = model.mutable_graph()->add_initializer();
  initializer->set_name("weight");
  initializer->set_data_type(onnx::TensorProto::FLOAT);
  for (const auto dimension : dims) initializer->add_dims(dimension);
  initializer->set_raw_data(std::string(reinterpret_cast<const char*>(values.data()),
                                        values.size() * sizeof(float)));
  std::string wire;
  BOOST_REQUIRE(model.SerializeToString(&wire));
  return std::vector<std::uint8_t>(wire.begin(), wire.end());
}

std::vector<std::uint8_t>
frozenModelWith(const std::vector<std::pair<std::string, std::pair<std::vector<float>,
                                                   std::vector<std::int64_t>>>>& tensors)
{
  onnx::ModelProto model;
  model.set_ir_version(7);
  model.mutable_graph()->set_name("rank-artifact-fixture");
  for (const auto& [name, data] : tensors) {
    auto* initializer = model.mutable_graph()->add_initializer();
    initializer->set_name(name);
    initializer->set_data_type(onnx::TensorProto::FLOAT);
    for (const auto dimension : data.second) initializer->add_dims(dimension);
    initializer->set_raw_data(std::string(
      reinterpret_cast<const char*>(data.first.data()),
      data.first.size() * sizeof(float)));
  }
  std::string wire;
  BOOST_REQUIRE(model.SerializeToString(&wire));
  return std::vector<std::uint8_t>(wire.begin(), wire.end());
}

std::vector<float>
initializerValues(const std::vector<std::uint8_t>& wire, std::vector<std::int64_t>& dims)
{
  onnx::ModelProto model;
  if (!model.ParseFromArray(wire.data(), static_cast<int>(wire.size())))
    throw std::runtime_error("derived model is not an ONNX ModelProto");
  const auto& initializer = model.graph().initializer(0);
  dims.assign(initializer.dims().begin(), initializer.dims().end());
  std::vector<float> values(initializer.raw_data().size() / sizeof(float));
  std::memcpy(values.data(), initializer.raw_data().data(), initializer.raw_data().size());
  return values;
}

std::vector<float>
rows(std::size_t rowCount, std::size_t columns)
{
  std::vector<float> values;
  for (std::size_t row = 0; row < rowCount; ++row)
    for (std::size_t column = 0; column < columns; ++column)
      values.push_back(static_cast<float>(row * 10 + column));
  return values;
}


std::vector<std::uint8_t>
frozenModelWithDtype(int dataType, const std::vector<std::uint8_t>& bytes,
                     const std::vector<std::int64_t>& dims)
{
  onnx::ModelProto model;
  model.set_ir_version(7);
  model.mutable_graph()->set_name("rank-artifact-fixture");
  auto* initializer = model.mutable_graph()->add_initializer();
  initializer->set_name("weight");
  initializer->set_data_type(dataType);
  for (const auto dimension : dims) initializer->add_dims(dimension);
  initializer->set_raw_data(std::string(bytes.begin(), bytes.end()));
  std::string wire;
  BOOST_REQUIRE(model.SerializeToString(&wire));
  return std::vector<std::uint8_t>(wire.begin(), wire.end());
}


std::vector<std::uint8_t>
frozenExternalModel(std::int64_t offset, std::int64_t length, bool includeChecksum)
{
  onnx::ModelProto model;
  model.set_ir_version(7);
  model.mutable_graph()->set_name("rank-artifact-fixture");
  auto* initializer = model.mutable_graph()->add_initializer();
  initializer->set_name("weight");
  initializer->set_data_type(onnx::TensorProto::FLOAT);
  initializer->add_dims(2);
  initializer->add_dims(2);
  initializer->set_data_location(onnx::TensorProto::EXTERNAL);
  auto* location = initializer->add_external_data();
  location->set_key("location");
  location->set_value("weights.bin");
  auto* offsetEntry = initializer->add_external_data();
  offsetEntry->set_key("offset");
  offsetEntry->set_value(std::to_string(offset));
  if (length >= 0) {
    auto* lengthEntry = initializer->add_external_data();
    lengthEntry->set_key("length");
    lengthEntry->set_value(std::to_string(length));
  }
  if (includeChecksum) {
    auto* checksum = initializer->add_external_data();
    checksum->set_key("checksum");
    checksum->set_value("0123456789abcdef0123456789abcdef01234567");
  }
  std::string wire;
  BOOST_REQUIRE(model.SerializeToString(&wire));
  return std::vector<std::uint8_t>(wire.begin(), wire.end());
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273DeepSeekRankArtifact)

BOOST_AUTO_TEST_CASE(RowSliceKeepsContiguousRowsAndUpdatesShape)
{
  const auto model = frozenModel(rows(4, 6), {4, 6});
  const auto derived = nativeMaterializeRankOnnx(model, {{"weight", 0, 1, 2}});
  std::vector<std::int64_t> dims;
  const auto values = initializerValues(derived, dims);
  BOOST_CHECK(dims == std::vector<std::int64_t>({2, 6}));
  std::vector<float> expected = {10, 11, 12, 13, 14, 15, 20, 21, 22, 23, 24, 25};
  BOOST_CHECK(values == expected);
}

BOOST_AUTO_TEST_CASE(ColumnSliceKeepsEachRowWindow)
{
  const auto model = frozenModel(rows(4, 6), {4, 6});
  const auto derived = nativeMaterializeRankOnnx(model, {{"weight", 1, 2, 3}});
  std::vector<std::int64_t> dims;
  const auto values = initializerValues(derived, dims);
  BOOST_CHECK(dims == std::vector<std::int64_t>({4, 3}));
  std::vector<float> expected = {2, 3, 4,
                                 12, 13, 14,
                                 22, 23, 24,
                                 32, 33, 34};
  BOOST_CHECK(values == expected);
}

BOOST_AUTO_TEST_CASE(TwoRanksPartitionTheTensorWithoutOverlap)
{
  const auto model = frozenModel(rows(4, 6), {4, 6});
  const auto rank0 = nativeMaterializeRankOnnx(model, {{"weight", 0, 0, 2}});
  const auto rank1 = nativeMaterializeRankOnnx(model, {{"weight", 0, 2, 2}});
  std::vector<std::int64_t> dims0;
  std::vector<std::int64_t> dims1;
  const auto values0 = initializerValues(rank0, dims0);
  const auto values1 = initializerValues(rank1, dims1);
  BOOST_CHECK(dims0 == dims1);
  BOOST_CHECK_EQUAL(values0.size() + values1.size(), 24u);
  BOOST_CHECK(values0.front() == 0.0f);
  BOOST_CHECK(values1.back() == 35.0f);
}

BOOST_AUTO_TEST_CASE(InvalidSlicesFailClosed)
{
  const auto model = frozenModel(rows(4, 6), {4, 6});
  const std::vector<DeepSeekV41RankInitializerSlice> missing = {{"other", 0, 0, 1}};
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx(model, missing), std::invalid_argument);
  const std::vector<DeepSeekV41RankInitializerSlice> dimension = {{"weight", 2, 0, 1}};
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx(model, dimension), std::invalid_argument);
  const std::vector<DeepSeekV41RankInitializerSlice> zero = {{"weight", 0, 0, 0}};
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx(model, zero), std::invalid_argument);
  const std::vector<DeepSeekV41RankInitializerSlice> outside = {{"weight", 0, 3, 2}};
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx(model, outside), std::invalid_argument);
  const std::vector<DeepSeekV41RankInitializerSlice> twice = {{"weight", 0, 0, 1},
                                                              {"weight", 0, 1, 1}};
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx(model, twice), std::invalid_argument);
  std::vector<std::uint8_t> truncated(model.begin(), model.end() - 2);
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx(truncated, {}), std::invalid_argument);
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx({}, {}), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(RankWeightPlanDrivesTheInitializerSlices)
{
  const auto sharded = rows(4, 6);
  const std::vector<float> replicated = {1, 2, 3, 4};
  const auto model = frozenModelWith({
    {"w_sharded", {sharded, {4, 6}}},
    {"w_replicated", {replicated, {2, 2}}}});
  const std::vector<DeepSeekV41TensorSpec> tensors = {
    {"w_sharded", 4, {4, 6}, "hidden", 0},
    {"w_replicated", 4, {2, 2}, "", 0},
  };
  DeepSeekV41RankWeightPlan plan0;
  plan0.rank = 0;
  plan0.slices = {
    DeepSeekV41RankTensorSlice{"w_sharded", false, 0, 2, 4, 48},
    DeepSeekV41RankTensorSlice{"w_replicated", true, 0, 2, 2, 16}};
  const auto slices0 = nativeRankArtifactSlices(plan0, tensors);
  BOOST_REQUIRE_EQUAL(slices0.size(), 1u);
  BOOST_CHECK_EQUAL(slices0.front().name, "w_sharded");
  BOOST_CHECK_EQUAL(slices0.front().dimension, 0u);
  BOOST_CHECK_EQUAL(slices0.front().offset, 0u);
  BOOST_CHECK_EQUAL(slices0.front().extent, 2u);
  const auto rank0 = nativeMaterializeRankOnnx(model, slices0);
  onnx::ModelProto derived0;
  BOOST_REQUIRE(derived0.ParseFromArray(rank0.data(), static_cast<int>(rank0.size())));
  BOOST_REQUIRE_EQUAL(derived0.graph().initializer_size(), 2);
  for (const auto& initialized : derived0.graph().initializer()) {
    std::vector<std::int64_t> dims(initialized.dims().begin(), initialized.dims().end());
    if (initialized.name() == "w_sharded")
      BOOST_CHECK(dims == std::vector<std::int64_t>({2, 6}));
    else
      BOOST_CHECK(dims == std::vector<std::int64_t>({2, 2}));
  }

  DeepSeekV41RankWeightPlan plan1;
  plan1.rank = 1;
  plan1.slices = {
    DeepSeekV41RankTensorSlice{"w_sharded", false, 2, 4, 4, 48},
    DeepSeekV41RankTensorSlice{"w_replicated", true, 0, 2, 2, 16}};
  std::vector<std::int64_t> dims1;
  const auto values1 = initializerValues(nativeMaterializeRankOnnx(
    model, nativeRankArtifactSlices(plan1, tensors)), dims1);
  BOOST_CHECK(dims1 == std::vector<std::int64_t>({2, 6}));
  BOOST_CHECK(values1.front() == 20.0f);

  auto wrongExtent = plan0;
  wrongExtent.slices.at(0).extent = 5;
  BOOST_CHECK_THROW(nativeRankArtifactSlices(wrongExtent, tensors), std::invalid_argument);
  auto undeclared = plan0;
  undeclared.slices.at(0).name = "missing";
  BOOST_CHECK_THROW(nativeRankArtifactSlices(undeclared, tensors), std::invalid_argument);
  auto duplicated = plan0;
  duplicated.slices.push_back(duplicated.slices.front());
  BOOST_CHECK_THROW(nativeRankArtifactSlices(duplicated, tensors), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(WeightSlicesProduceAlignedScaleSlices)
{
  const std::vector<float> weight = rows(64, 16);
  const std::vector<float> scales = rows(2, 2);
  const auto model = frozenModelWith({
    {"w_sharded", {weight, {64, 16}}},
    {"w_scale", {scales, {2, 2}}}});
  const std::vector<DeepSeekV41TensorSpec> tensors = {
    {"w_sharded", 4, {64, 16}, "hidden", 0},
  };
  const std::vector<DeepSeekV41ScaleTensorSpec> scaleSpecs = {
    {"w_scale", "w_sharded", 0, 32, {2, 2}},
  };
  DeepSeekV41RankWeightPlan plan0;
  plan0.slices = {DeepSeekV41RankTensorSlice{"w_sharded", false, 0, 32, 64, 0}};
  const auto scale0 = nativeRankArtifactScaleSlices(plan0, scaleSpecs);
  BOOST_REQUIRE_EQUAL(scale0.size(), 1u);
  BOOST_CHECK_EQUAL(scale0.front().name, "w_scale");
  BOOST_CHECK_EQUAL(scale0.front().dimension, 0u);
  BOOST_CHECK_EQUAL(scale0.front().offset, 0u);
  BOOST_CHECK_EQUAL(scale0.front().extent, 1u);
  DeepSeekV41RankWeightPlan plan1;
  plan1.slices = {DeepSeekV41RankTensorSlice{"w_sharded", false, 32, 64, 64, 0}};
  const auto scale1 = nativeRankArtifactScaleSlices(plan1, scaleSpecs);
  BOOST_REQUIRE_EQUAL(scale1.size(), 1u);
  BOOST_CHECK_EQUAL(scale1.front().offset, 1u);
  BOOST_CHECK_EQUAL(scale1.front().extent, 1u);

  // Applying both weight and scale slices yields a rank-local graph.
  auto slices = nativeRankArtifactSlices(plan0, tensors);
  slices.insert(slices.end(), scale0.begin(), scale0.end());
  const auto derived = nativeMaterializeRankOnnx(model, slices);
  onnx::ModelProto parsed;
  BOOST_REQUIRE(parsed.ParseFromArray(derived.data(), static_cast<int>(derived.size())));
  for (const auto& initializer : parsed.graph().initializer()) {
    std::vector<std::int64_t> dims(initializer.dims().begin(), initializer.dims().end());
    if (initializer.name() == "w_sharded")
      BOOST_CHECK(dims == std::vector<std::int64_t>({32, 16}));
    else
      BOOST_CHECK(dims == std::vector<std::int64_t>({1, 2}));
  }

  auto misaligned = plan0;
  misaligned.slices.at(0).begin = 16;
  BOOST_CHECK_THROW(nativeRankArtifactScaleSlices(misaligned, scaleSpecs),
                    std::invalid_argument);
  auto undeclared = plan0;
  undeclared.slices.at(0).name = "missing";
  BOOST_CHECK_THROW(nativeRankArtifactScaleSlices(undeclared, scaleSpecs),
                    std::invalid_argument);
  auto outOfRange = scaleSpecs;
  outOfRange.at(0).dims = {1, 2};
  BOOST_CHECK_THROW(nativeRankArtifactScaleSlices(plan1, outOfRange),
                    std::invalid_argument);
  DeepSeekV41RankWeightPlan replicated;
  replicated.slices = {DeepSeekV41RankTensorSlice{"w_sharded", true, 0, 64, 64, 0}};
  BOOST_CHECK(nativeRankArtifactScaleSlices(replicated, scaleSpecs).empty());
}


BOOST_AUTO_TEST_CASE(ExternalDataInitializersAreInlinedBeforeSlicing)
{
  const auto values = rows(4, 6);
  std::vector<std::uint8_t> file(values.size() * sizeof(float));
  std::memcpy(file.data(), values.data(), file.size());
  onnx::ModelProto model;
  model.set_ir_version(7);
  model.mutable_graph()->set_name("rank-artifact-external");
  auto* initializer = model.mutable_graph()->add_initializer();
  initializer->set_name("weight");
  initializer->set_data_type(onnx::TensorProto::FLOAT);
  initializer->add_dims(4);
  initializer->add_dims(6);
  initializer->set_data_location(onnx::TensorProto::EXTERNAL);
  initializer->add_external_data()->set_key("location");
  initializer->mutable_external_data(0)->set_value("weights.bin");
  initializer->add_external_data()->set_key("offset");
  initializer->mutable_external_data(1)->set_value("0");
  initializer->add_external_data()->set_key("length");
  initializer->mutable_external_data(2)->set_value(std::to_string(file.size()));
  std::string serialized;
  BOOST_REQUIRE(model.SerializeToString(&serialized));
  const std::vector<std::uint8_t> frozen(serialized.begin(), serialized.end());
  const auto loader = [&] (const std::string& location) {
    BOOST_REQUIRE_EQUAL(location, "weights.bin");
    return file;
  };
  const auto derived = nativeMaterializeRankOnnx(frozen, {{"weight", 0, 1, 2}}, loader);
  std::vector<std::int64_t> dims;
  const auto sliced = initializerValues(derived, dims);
  BOOST_CHECK(dims == std::vector<std::int64_t>({2, 6}));
  std::vector<float> expected = {10, 11, 12, 13, 14, 15, 20, 21, 22, 23, 24, 25};
  BOOST_CHECK(sliced == expected);
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx(frozen, {{"weight", 0, 0, 1}}),
                    std::invalid_argument);
  const auto shortLoader = [&] (const std::string&) {
    return std::vector<std::uint8_t>(file.begin(), file.begin() + 64);
  };
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx(frozen, {{"weight", 0, 0, 1}}, shortLoader),
                    std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(ByteAlignedQuantizedInitializersSliceByRow)
{
  std::vector<std::uint8_t> fp8(4 * 32);
  for (std::size_t index = 0; index < fp8.size(); ++index)
    fp8[index] = static_cast<std::uint8_t>(index % 256);
  DeepSeekV41RankInitializerSlice slice;
  slice.name = "weight";
  slice.dimension = 0;
  slice.extent = 2;
  slice.offset = 1;
  const auto slices = std::vector<DeepSeekV41RankInitializerSlice>{slice};
  const auto derived = nativeMaterializeRankOnnx(
    frozenModelWithDtype(onnx::TensorProto::FLOAT8E4M3FN, fp8, {4, 32}), slices,
    [] (const std::string&) { return std::vector<std::uint8_t>{}; });
  onnx::ModelProto model;
  BOOST_REQUIRE(model.ParseFromArray(derived.data(), static_cast<int>(derived.size())));
  const auto& initializer = model.graph().initializer(0);
  BOOST_CHECK_EQUAL(initializer.data_type(), onnx::TensorProto::FLOAT8E4M3FN);
  BOOST_REQUIRE_EQUAL(initializer.dims_size(), 2);
  BOOST_CHECK_EQUAL(initializer.dims(0), 2);
  BOOST_CHECK_EQUAL(initializer.dims(1), 32);
  BOOST_CHECK_EQUAL(initializer.raw_data().size(), 64u);
  BOOST_CHECK(std::equal(initializer.raw_data().begin(), initializer.raw_data().end(),
                         fp8.begin() + 32));

  // Packed 4-bit material is sliced nibble-wise (low nibble first) and repacked.
  std::vector<std::uint8_t> packed(4 * 32 / 2);
  for (std::size_t index = 0; index < packed.size(); ++index)
    packed[index] = static_cast<std::uint8_t>((index * 2) % 16 | (((index * 2 + 1) % 16) << 4));
  const auto packedDerived = nativeMaterializeRankOnnx(
    frozenModelWithDtype(onnx::TensorProto::INT4, packed, {4, 32}), slices,
    [] (const std::string&) { return std::vector<std::uint8_t>{}; });
  onnx::ModelProto packedModel;
  BOOST_REQUIRE(packedModel.ParseFromArray(packedDerived.data(),
                                           static_cast<int>(packedDerived.size())));
  const auto& packedInitializer = packedModel.graph().initializer(0);
  BOOST_CHECK_EQUAL(packedInitializer.data_type(), onnx::TensorProto::INT4);
  BOOST_CHECK_EQUAL(packedInitializer.dims(0), 2);
  BOOST_CHECK_EQUAL(packedInitializer.dims(1), 32);
  BOOST_REQUIRE_EQUAL(packedInitializer.raw_data().size(), 32u);
  for (std::size_t byte = 0; byte < 32; ++byte) {
    const auto first = static_cast<std::uint8_t>(packedInitializer.raw_data().at(byte)) & 0xF;
    const auto second = (static_cast<std::uint8_t>(packedInitializer.raw_data().at(byte)) >> 4) & 0xF;
    const auto sourceNibble = static_cast<std::size_t>(32 + byte * 2);
    BOOST_CHECK_EQUAL(first, sourceNibble % 16);
    BOOST_CHECK_EQUAL(second, (sourceNibble + 1) % 16);
  }

  // A slice whose packed element count is not byte-aligned must fail closed.
  DeepSeekV41RankInitializerSlice unaligned;
  unaligned.name = "weight";
  unaligned.dimension = 0;
  unaligned.extent = 1;
  unaligned.offset = 0;
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx(
                      frozenModelWithDtype(onnx::TensorProto::INT4,
                                           std::vector<std::uint8_t>(3, 0), {2, 3}),
                      std::vector<DeepSeekV41RankInitializerSlice>{unaligned},
                      [] (const std::string&) { return std::vector<std::uint8_t>{}; }),
                    std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(ScaleSlicesFollowTheWeightBlockAlignment)
{
  DeepSeekV41RankWeightPlan plan;
  plan.rank = 1;
  plan.slices.push_back(DeepSeekV41RankTensorSlice{"weight", false, 32, 64, 128, 0});
  DeepSeekV41ScaleTensorSpec fp8Scale;
  fp8Scale.name = "weight_scale";
  fp8Scale.weightName = "weight";
  fp8Scale.dimension = 0;
  fp8Scale.unitsPerScale = 32;
  fp8Scale.dims = {4, 8};
  const auto scales = nativeRankArtifactScaleSlices(plan, {fp8Scale});
  BOOST_REQUIRE_EQUAL(scales.size(), 1u);
  BOOST_CHECK_EQUAL(scales.front().name, "weight_scale");
  BOOST_CHECK_EQUAL(scales.front().dimension, 0u);
  BOOST_CHECK_EQUAL(scales.front().offset, 1u);
  BOOST_CHECK_EQUAL(scales.front().extent, 1u);

  auto misaligned = plan;
  misaligned.slices.front().begin = 16;
  misaligned.slices.front().end = 48;
  BOOST_CHECK_THROW(nativeRankArtifactScaleSlices(misaligned, {fp8Scale}),
                    std::invalid_argument);

  auto replicated = plan;
  replicated.slices.front().replicated = true;
  BOOST_CHECK(nativeRankArtifactScaleSlices(replicated, {fp8Scale}).empty());

  auto outside = fp8Scale;
  outside.dims = {1, 8};
  BOOST_CHECK_THROW(nativeRankArtifactScaleSlices(plan, {outside}), std::invalid_argument);

  auto missing = fp8Scale;
  missing.weightName = "other";
  BOOST_CHECK_THROW(nativeRankArtifactScaleSlices(plan, {missing}), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(ExternalDataDefaultsToTheRestOfTheFile)
{
  std::vector<std::uint8_t> file(24, 0);
  for (std::size_t index = 0; index < file.size(); ++index)
    file[index] = static_cast<std::uint8_t>(index);
  DeepSeekV41RankInitializerSlice slice;
  slice.name = "weight";
  slice.dimension = 0;
  slice.extent = 1;
  slice.offset = 1;
  // offset=8 with no length: the remaining 16 bytes are the [2,2] float tensor.
  const auto derived = nativeMaterializeRankOnnx(
    frozenExternalModel(8, -1, true), {slice},
    [] (const std::string& location) {
      BOOST_CHECK_EQUAL(location, "weights.bin");
      return std::vector<std::uint8_t>(24, 0);
    });
  onnx::ModelProto model;
  BOOST_REQUIRE(model.ParseFromArray(derived.data(), static_cast<int>(derived.size())));
  const auto& initializer = model.graph().initializer(0);
  BOOST_CHECK_EQUAL(initializer.raw_data().size(), 8u);
  BOOST_CHECK_EQUAL(initializer.dims(0), 1);
  BOOST_CHECK_EQUAL(initializer.dims(1), 2);

  // An explicit length still wins and a range past the file is rejected.
  BOOST_CHECK_THROW(nativeMaterializeRankOnnx(
                      frozenExternalModel(16, 16, false), {slice},
                      [] (const std::string&) {
                        return std::vector<std::uint8_t>(24, 0);
                      }),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
