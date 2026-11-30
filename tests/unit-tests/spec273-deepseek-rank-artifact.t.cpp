#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-rank-artifact.hpp"

#include <onnx/onnx_pb.h>

#include <boost/test/unit_test.hpp>

#include <cstring>
#include <stdexcept>
#include <string>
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

BOOST_AUTO_TEST_SUITE_END()
