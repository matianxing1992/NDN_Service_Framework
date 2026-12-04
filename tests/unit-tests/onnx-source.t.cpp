#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "tests/boost-test.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-model.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/automatic-onnx-generation.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/onnx-tensor-type.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-ple.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-hc.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-moe.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-delta.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-delta-conv.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-gated-norm.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-delta-decode.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-qsa.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-mrope.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-attention.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-qsa-project.hpp"

#include <boost/process.hpp>
#include <onnx/onnx_pb.h>
#ifdef NDNSF_DI_ENABLE_ONNXRUNTIME_CPP
#include <onnxruntime_cxx_api.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace ndnsf::di::tests {
namespace {

class MemoryRanges final : public NativeCanonicalByteRangeSource
{
public:
  explicit MemoryRanges(std::vector<std::uint8_t> bytes)
    : m_bytes(std::move(bytes))
  {
  }

  std::uint64_t size() const noexcept override { return m_bytes.size(); }

  std::vector<std::uint8_t>
  read(std::uint64_t offset, std::uint64_t length) const override
  {
    if (offset > m_bytes.size() || length > m_bytes.size() - offset ||
        length > NativeCanonicalMaterialBundleMaxBytes) {
      throw std::out_of_range("fixture range outside source");
    }
    return {m_bytes.begin() + offset, m_bytes.begin() + offset + length};
  }

private:
  const std::vector<std::uint8_t> m_bytes;
};

NativeAssemblyControl
control()
{
  return {std::chrono::steady_clock::now() + std::chrono::seconds(30), [] {},
          1U << 20, 1U << 20};
}

NativeCanonicalSource
twoFileSource()
{
  onnx::ModelProto model;
  model.set_ir_version(8);
  model.add_opset_import()->set_version(13);
  auto* graph = model.mutable_graph();
  graph->set_name("two-file-source");
  for (const auto& name : {std::string("a"), std::string("b")}) {
    auto* value = graph->add_initializer();
    value->set_name(name);
    value->set_data_type(onnx::TensorProto::FLOAT);
    value->add_dims(2);
    value->set_data_location(onnx::TensorProto::EXTERNAL);
    for (const auto& pair : std::vector<std::pair<std::string, std::string>>{
           {"location", "weights/" + name + ".bin"}, {"offset", "0"}, {"length", "8"}}) {
      auto* entry = value->add_external_data();
      entry->set_key(pair.first);
      entry->set_value(pair.second);
    }
  }
  auto* node = graph->add_node();
  node->set_op_type("Add");
  node->add_input("a");
  node->add_input("b");
  node->add_output("y");
  auto* output = graph->add_output();
  output->set_name("y");
  auto* type = output->mutable_type()->mutable_tensor_type();
  type->set_elem_type(onnx::TensorProto::FLOAT);
  type->mutable_shape()->add_dim()->set_dim_value(2);
  std::string bytes;
  if (!model.SerializeToString(&bytes)) throw std::runtime_error("fixture serialization");
  NativeCanonicalSource source;
  source.modelBytes.assign(bytes.begin(), bytes.end());
  source.initializerRangeSource = std::make_shared<MemoryRanges>(std::vector<std::uint8_t>{
    0, 0, 128, 63, 0, 0, 0, 64, 0, 0, 64, 64, 0, 0, 128, 64});
  source.externalFileRanges = {{"weights/a.bin", {0, 8}}, {"weights/b.bin", {8, 8}}};
  return source;
}

struct FilesFixture
{
  FilesFixture()
    : root(std::filesystem::temp_directory_path() /
           ("ndnsf-spec233-source-" + std::to_string(::getpid())))
  {
    if (!std::filesystem::create_directory(root)) {
      throw std::runtime_error("source fixture directory already exists");
    }
    try {
      std::filesystem::create_directory(root / "weights");
      const auto source = twoFileSource();
      write(root / "model.onnx", source.modelBytes);
      write(root / "weights/a.bin", {0, 0, 128, 63, 0, 0, 0, 64});
      write(root / "weights/b.bin", {0, 0, 64, 64, 0, 0, 128, 64});
    }
    catch (...) {
      std::filesystem::remove_all(root);
      throw;
    }
  }

  ~FilesFixture()
  {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }

  static void
  write(const std::filesystem::path& file, const std::vector<std::uint8_t>& bytes)
  {
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    output.close();
    if (!output) throw std::runtime_error("source fixture write failed");
  }

  const std::filesystem::path root;
};

onnx::ModelProto
nBitsModel()
{
  onnx::ModelProto model;
  model.set_ir_version(8);
  model.add_opset_import()->set_version(13);
  auto* custom = model.add_opset_import();
  custom->set_domain("com.microsoft");
  custom->set_version(1);
  auto* graph = model.mutable_graph();
  graph->set_name("tail-block");
  auto* weight = graph->add_initializer();
  weight->set_name("packed");
  weight->set_data_type(onnx::TensorProto::UINT8);
  for (const auto dim : {3, 2, 16}) weight->add_dims(dim);
  weight->set_raw_data(std::string(96, static_cast<char>(0x88)));
  auto* scales = graph->add_initializer();
  scales->set_name("scales");
  scales->set_data_type(onnx::TensorProto::FLOAT);
  scales->add_dims(6); // A valid flattened contiguous per-block scale representation.
  for (int i = 0; i < 6; ++i) scales->add_float_data(1.0f);
  auto* node = graph->add_node();
  node->set_op_type("MatMulNBits");
  node->set_domain("com.microsoft");
  for (const auto* name : {"x", "packed", "scales"}) node->add_input(name);
  node->add_output("y");
  for (const auto& item : std::vector<std::pair<std::string, int>>{
         {"K", 33}, {"N", 3}, {"bits", 4}, {"block_size", 32}}) {
    auto* attr = node->add_attribute();
    attr->set_name(item.first);
    attr->set_type(onnx::AttributeProto::INT);
    attr->set_i(item.second);
  }
  for (const auto& name : {std::string("x"), std::string("y")}) {
    auto* value = name == "x" ? graph->add_input() : graph->add_output();
    value->set_name(name);
    auto* type = value->mutable_type()->mutable_tensor_type();
    type->set_elem_type(onnx::TensorProto::FLOAT);
    for (const auto dim : {1, 2, name == "x" ? 33 : 3})
      type->mutable_shape()->add_dim()->set_dim_value(dim);
  }
  return model;
}

void
writeModel(const std::filesystem::path& path, const onnx::ModelProto& model)
{
  std::string bytes;
  if (!model.SerializeToString(&bytes)) throw std::runtime_error("fixture model serialization");
  FilesFixture::write(path, {bytes.begin(), bytes.end()});
}

onnx::ModelProto
integerLiteralModel()
{
  const auto source = twoFileSource();
  onnx::ModelProto model;
  if (!model.ParseFromArray(source.modelBytes.data(), source.modelBytes.size()))
    throw std::runtime_error("fixture parse failed");
  return model;
}

onnx::NodeProto*
addShapeFill(onnx::ModelProto& model, const std::string& name, int type,
             std::int64_t fill, const std::string& raw = {})
{
  auto* shape = model.mutable_graph()->add_initializer();
  shape->set_name(name + "-shape"); shape->set_data_type(onnx::TensorProto::INT64);
  shape->add_dims(1); shape->add_int64_data(2);
  auto* node = model.mutable_graph()->add_node(); node->set_op_type("ConstantOfShape");
  node->add_input(shape->name()); node->add_output(name);
  auto* attr = node->add_attribute(); attr->set_name("value");
  attr->set_type(onnx::AttributeProto::TENSOR);
  auto* tensor = attr->mutable_t(); tensor->set_data_type(type); tensor->add_dims(1);
  if (!raw.empty()) tensor->set_raw_data(raw);
  else if (type == onnx::TensorProto::INT64) tensor->add_int64_data(fill);
  else if (type == onnx::TensorProto::FLOAT) tensor->add_float_data(static_cast<float>(fill));
  else tensor->add_int32_data(static_cast<std::int32_t>(fill));
  return node;
}

onnx::ModelProto
quantizeModel()
{
  onnx::ModelProto model;
  model.set_ir_version(8);
  model.add_opset_import()->set_version(13);
  auto* graph = model.mutable_graph();
  graph->set_name("per-channel");
  auto* scales = graph->add_initializer();
  scales->set_name("s");
  scales->set_data_type(onnx::TensorProto::FLOAT);
  scales->add_dims(3);
  for (int i = 0; i < 3; ++i) scales->add_float_data(0.25f);
  auto* zero = graph->add_initializer();
  zero->set_name("z");
  zero->set_data_type(onnx::TensorProto::INT8);
  zero->add_dims(3);
  zero->set_raw_data(std::string(3, static_cast<char>(0xff)));
  auto* node = graph->add_node();
  node->set_op_type("QuantizeLinear");
  for (const auto* name : {"x", "s", "z"}) node->add_input(name);
  node->add_output("y");
  for (const auto& name : {std::string("x"), std::string("y")}) {
    auto* value = name == "x" ? graph->add_input() : graph->add_output();
    value->set_name(name);
    auto* type = value->mutable_type()->mutable_tensor_type();
    type->set_elem_type(name == "x" ? onnx::TensorProto::FLOAT : onnx::TensorProto::INT8);
    type->mutable_shape()->add_dim()->set_dim_value(2);
    type->mutable_shape()->add_dim()->set_dim_value(3);
  }
  return model;
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec233OnnxSource)

BOOST_AUTO_TEST_CASE(PreservesDistinctFilesAtTheSameDeclaredOffset)
{
  const auto source = twoFileSource();
  const auto original = source.modelBytes;
  const auto manifest = deriveNativeCanonicalMaterialManifest(source, control());
  BOOST_CHECK(source.modelBytes == original);
  BOOST_REQUIRE_EQUAL(manifest->references.size(), 4);
  for (const auto& name : {std::string("a"), std::string("b")}) {
    const auto found = std::find_if(manifest->references.begin(), manifest->references.end(),
      [&name](const auto& item) { return item.logicalName == name; });
    BOOST_REQUIRE(found != manifest->references.end());
    const auto expectedDigest = name == "a"
      ? "sha256:b9c80b5adeca450753a16950c3cc655d271f7bef7a485bc83f112b72fef21d37"
      : "sha256:986c627ee6ef1bcc3d746256a7045624ceeb44c4ed557ca055b2d43933de3489";
    BOOST_CHECK_EQUAL(found->sharedDigest, expectedDigest);
    BOOST_REQUIRE_EQUAL(found->chunkPayloadIds.size(), 1);
    const auto chunk = std::find_if(manifest->payloads.begin(), manifest->payloads.end(),
      [&found](const auto& item) { return item.payloadId == found->chunkPayloadIds.front(); });
    BOOST_REQUIRE(chunk != manifest->payloads.end());
    const std::vector<std::uint8_t> expected = name == "a"
      ? std::vector<std::uint8_t>{0, 0, 128, 63, 0, 0, 0, 64}
      : std::vector<std::uint8_t>{0, 0, 64, 64, 0, 0, 128, 64};
    BOOST_CHECK(chunk->copyBytes() == expected);
  }
}

BOOST_AUTO_TEST_CASE(RejectsAnIndividualFileOverflowDespiteSufficientAggregateBytes)
{
  auto source = twoFileSource();
  source.externalFileRanges = {{"weights/a.bin", {0, 4}}, {"weights/b.bin", {4, 12}}};
  BOOST_CHECK_THROW(deriveNativeCanonicalMaterialManifest(source, control()), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(RejectsInvalidLayoutsAndMissingOwners)
{
  auto source = twoFileSource();
  source.externalFileRanges.at("weights/b.bin").offset = 0;
  BOOST_CHECK_THROW(deriveNativeCanonicalMaterialManifest(source, control()), std::runtime_error);
  source = twoFileSource();
  source.initializerRangeSource.reset();
  BOOST_CHECK_THROW(deriveNativeCanonicalMaterialManifest(source, control()), std::runtime_error);
  source = twoFileSource();
  source.externalFileRanges.clear();
  // Legacy callers must still provide one unambiguous location.
  BOOST_CHECK_THROW(deriveNativeCanonicalMaterialManifest(source, control()), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(OpensPhysicalFilesWithoutRewritingOrCopyingExternalWeights)
{
  FilesFixture files;
  const auto opened = openAutomaticOnnxSource(files.root / "model.onnx", control());
  BOOST_CHECK(opened.source.modelBytes == twoFileSource().modelBytes);
  BOOST_CHECK(!opened.source.initializerBytes);
  BOOST_REQUIRE_EQUAL(opened.externalFiles.size(), 2);
  BOOST_CHECK_EQUAL(opened.externalFiles[0].location, "weights/a.bin");
  BOOST_CHECK_EQUAL(opened.externalFiles[0].digest,
    "sha256:b9c80b5adeca450753a16950c3cc655d271f7bef7a485bc83f112b72fef21d37");
  BOOST_CHECK_EQUAL(opened.externalFiles[1].digest,
    "sha256:986c627ee6ef1bcc3d746256a7045624ceeb44c4ed557ca055b2d43933de3489");
  const auto manifest = deriveNativeCanonicalMaterialManifest(opened.source, control());
  BOOST_CHECK_EQUAL(manifest->references.size(), 4);
  const auto again = openAutomaticOnnxSource(files.root / "model.onnx", control());
  BOOST_CHECK_EQUAL(opened.sourceDigest, again.sourceDigest);
  const auto relative = std::filesystem::path(".") /
    std::filesystem::relative(files.root / "model.onnx", std::filesystem::current_path());
  const auto fromRelative = openAutomaticOnnxSource(relative, control());
  BOOST_CHECK_EQUAL(opened.sourceDigest, fromRelative.sourceDigest);
  FilesFixture::write(files.root / "weights/a.bin", {0, 0, 128, 191, 0, 0, 0, 64});
  BOOST_CHECK_THROW(opened.source.initializerRangeSource->read(0, 8), std::runtime_error);
  const auto changed = openAutomaticOnnxSource(files.root / "model.onnx", control());
  BOOST_CHECK(changed.sourceDigest != opened.sourceDigest);
}

BOOST_AUTO_TEST_CASE(RejectsSymlinksMissingFilesBudgetsAndCancellation)
{
  FilesFixture files;
  std::filesystem::create_symlink(files.root / "model.onnx", files.root / "alias.onnx");
  BOOST_CHECK_THROW(openAutomaticOnnxSource(files.root / "alias.onnx", control()),
                    std::runtime_error);
  std::filesystem::create_directory_symlink(files.root, files.root / "alias-directory");
  BOOST_CHECK_THROW(openAutomaticOnnxSource(files.root / "alias-directory/model.onnx", control()),
                    std::runtime_error);
  std::filesystem::rename(files.root / "weights/a.bin", files.root / "original.bin");
  std::filesystem::create_symlink(files.root / "original.bin", files.root / "weights/a.bin");
  BOOST_CHECK_THROW(openAutomaticOnnxSource(files.root / "model.onnx", control()),
                    std::runtime_error);
  std::filesystem::remove(files.root / "weights/a.bin");
  BOOST_CHECK_THROW(openAutomaticOnnxSource(files.root / "model.onnx", control()),
                    std::runtime_error);
  BOOST_REQUIRE_EQUAL(::mkfifo((files.root / "weights/a.bin").c_str(), 0600), 0);
  BOOST_CHECK_THROW(openAutomaticOnnxSource(files.root / "model.onnx", control()),
                    std::runtime_error);
  std::filesystem::remove(files.root / "weights/a.bin");
  std::filesystem::rename(files.root / "original.bin", files.root / "weights/a.bin");
  auto limited = control();
  limited.maxSourceBytes = std::filesystem::file_size(files.root / "model.onnx") + 15;
  BOOST_CHECK_THROW(openAutomaticOnnxSource(files.root / "model.onnx", limited),
                    std::runtime_error);
  auto cancelled = control();
  cancelled.requireActive = [] { throw std::runtime_error("cancelled"); };
  BOOST_CHECK_THROW(openAutomaticOnnxSource(files.root / "model.onnx", cancelled),
                    std::runtime_error);
  auto expired = control();
  expired.deadline = std::chrono::steady_clock::now();
  BOOST_CHECK_THROW(openAutomaticOnnxSource(files.root / "model.onnx", expired),
                    std::runtime_error);
}

BOOST_AUTO_TEST_CASE(PathReplacementCannotSupplyDifferentBytesToAnOpenedSource)
{
  FilesFixture files;
  const auto opened = openAutomaticOnnxSource(files.root / "model.onnx", control());
  std::filesystem::rename(files.root / "weights/a.bin", files.root / "old-a.bin");
  FilesFixture::write(files.root / "weights/a.bin", {255, 255, 255, 255, 255, 255, 255, 255});
  try {
    const std::vector<std::uint8_t> original{0, 0, 128, 63, 0, 0, 0, 64};
    BOOST_CHECK(opened.source.initializerRangeSource->read(0, 8) == original);
  }
  catch (const std::runtime_error& error) {
    // A rename can change ctime; rejecting that original fd is also safe.
    BOOST_CHECK_EQUAL(error.what(), "DI_AUTOMATIC_ONNX_SOURCE_CHANGED");
  }
}

BOOST_AUTO_TEST_CASE(VerifiesReadsAcrossHashBlocksAndPhysicalFiles)
{
  FilesFixture files;
  std::vector<std::uint8_t> large(NativeCanonicalMaterialBundleMaxBytes + 16, 0x5a);
  FilesFixture::write(files.root / "weights/a.bin", large);
  auto budget = control();
  budget.maxSourceBytes = 4U << 20;
  const auto opened = openAutomaticOnnxSource(files.root / "model.onnx", budget);
  const auto reader = opened.source.initializerRangeSource;
  BOOST_CHECK(reader->read(NativeCanonicalMaterialBundleMaxBytes - 4, 16) ==
              std::vector<std::uint8_t>(16, 0x5a));
  const std::vector<std::uint8_t> crossing{
    0x5a, 0x5a, 0x5a, 0x5a, 0, 0, 64, 64, 0, 0, 128, 64};
  BOOST_CHECK(reader->read(large.size() - 4, crossing.size()) == crossing);
  BOOST_CHECK_THROW(reader->read(0, NativeCanonicalMaterialBundleMaxBytes + 1),
                    std::runtime_error);
  BOOST_CHECK_THROW(reader->read(reader->size() - 1, 2), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(ReleasesDescriptorsAtEveryCancellationFence)
{
  FilesFixture files;
  const auto descriptorCount = [] {
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
      (void)entry;
      ++count;
    }
    return count;
  };
  const auto baseline = descriptorCount();
  std::size_t fences = 0;
  {
    auto measured = control();
    measured.requireActive = [&] { ++fences; };
    const auto opened = openAutomaticOnnxSource(files.root / "model.onnx", measured);
    BOOST_CHECK_EQUAL(opened.externalFiles.size(), 2);
  }
  BOOST_CHECK_EQUAL(descriptorCount(), baseline);
  BOOST_REQUIRE(fences > 0);
  for (std::size_t stop = 1; stop <= fences; ++stop) {
    auto cancelled = control();
    std::size_t calls = 0;
    cancelled.requireActive = [&] {
      if (++calls == stop) throw std::runtime_error("cancelled");
    };
    BOOST_CHECK_THROW(openAutomaticOnnxSource(files.root / "model.onnx", cancelled),
                      std::runtime_error);
    BOOST_CHECK_EQUAL(calls, stop);
    BOOST_CHECK_EQUAL(descriptorCount(), baseline);
  }
}

BOOST_AUTO_TEST_CASE(DerivesDescriptorAndInspectionWithoutCatalogOrProducerPlaceholders)
{
  FilesFixture files;
  const auto model = inspectAutomaticOnnxModel({files.root / "model.onnx"}, control());
  model.descriptor.validate();
  BOOST_CHECK_EQUAL(model.descriptor.contentDigest, model.opened.sourceDigest);
  BOOST_CHECK_EQUAL(model.descriptor.precision, "fp32");
  BOOST_CHECK_EQUAL(model.descriptor.graphDigest, model.inspection.graph.graphDigest);
  BOOST_CHECK(!model.descriptor.artifactReference);
  BOOST_CHECK(!model.descriptor.adapter.splittable);
  BOOST_REQUIRE_EQUAL(model.contract.operators.size(), 1);
  BOOST_CHECK_EQUAL(model.contract.operators[0].opType, "Add");
  BOOST_CHECK_EQUAL(model.contract.operators[0].opset, 13);
  BOOST_CHECK(model.contract.quantization.empty());
  const auto legacy = inspectNativeOnnxSourceGraph(
    model.opened.source, model.descriptor, control());
  BOOST_CHECK_EQUAL(legacy.graph.graphDigest, model.inspection.graph.graphDigest);
  BOOST_CHECK_EQUAL(legacy.canonicalIdentity.initializerDigest,
                    model.inspection.canonicalIdentity.initializerDigest);
}

BOOST_AUTO_TEST_CASE(PreservesUnknownRankScalarUnknownAxisAndOriginalInternalTypes)
{
  FilesFixture files;
  auto source = nBitsModel();
  auto* unknown = source.mutable_graph()->add_input();
  unknown->set_name("unknown-rank");
  unknown->mutable_type()->mutable_tensor_type()->set_elem_type(onnx::TensorProto::DOUBLE);
  auto* scalar = source.mutable_graph()->add_input();
  scalar->set_name("scalar");
  auto* scalarType = scalar->mutable_type()->mutable_tensor_type();
  scalarType->set_elem_type(onnx::TensorProto::INT16);
  scalarType->mutable_shape();
  auto* axes = source.mutable_graph()->add_input();
  axes->set_name("axes");
  auto* axesType = axes->mutable_type()->mutable_tensor_type();
  axesType->set_elem_type(onnx::TensorProto::FLOAT);
  auto* shape = axesType->mutable_shape();
  shape->add_dim()->set_dim_param("B");
  shape->add_dim();
  shape->add_dim()->set_dim_value(0);
  shape->add_dim()->set_dim_value(128);
  writeModel(files.root / "model.onnx", source);
  const auto model = inspectAutomaticOnnxModel({files.root / "model.onnx"}, control());
  const auto find = [&](const std::string& name) -> const AutomaticTensorContract& {
    const auto it = std::find_if(model.contract.tensors.begin(), model.contract.tensors.end(),
      [&](const auto& contract) { return contract.name == "graph/" + name; });
    if (it == model.contract.tensors.end()) throw std::runtime_error("missing tensor fact");
    return *it;
  };
  const auto& unknownContract = find("unknown-rank");
  BOOST_CHECK_EQUAL(unknownContract.onnxElementType, onnx::TensorProto::DOUBLE);
  BOOST_CHECK(!unknownContract.wireElementType);
  BOOST_CHECK(!unknownContract.dimensions);
  const auto& scalarContract = find("scalar");
  BOOST_CHECK_EQUAL(scalarContract.onnxElementType, onnx::TensorProto::INT16);
  BOOST_CHECK(!scalarContract.wireElementType);
  BOOST_REQUIRE(scalarContract.dimensions);
  BOOST_CHECK(scalarContract.dimensions->empty());
  const auto& axesContract = find("axes");
  BOOST_REQUIRE(axesContract.wireElementType);
  BOOST_CHECK(*axesContract.wireElementType == TensorElementType::Float32);
  BOOST_REQUIRE(axesContract.dimensions);
  const auto& dimensions = *axesContract.dimensions;
  BOOST_REQUIRE_EQUAL(dimensions.size(), 4);
  BOOST_CHECK(dimensions[0].kind == DimensionConstraint::Kind::SYMBOL);
  BOOST_CHECK_EQUAL(dimensions[0].symbol, "graph/B");
  BOOST_CHECK(!dimensions[0].upperBound);
  BOOST_CHECK(dimensions[1].kind == DimensionConstraint::Kind::UNKNOWN);
  BOOST_CHECK(!dimensions[1].upperBound);
  BOOST_CHECK(dimensions[2].kind == DimensionConstraint::Kind::FIXED);
  BOOST_REQUIRE(dimensions[2].upperBound);
  BOOST_CHECK_EQUAL(*dimensions[2].upperBound, 0);
  BOOST_CHECK_EQUAL(dimensions[3].fixed, 128);
  BOOST_CHECK_EQUAL(axesContract.provenance.front(), "graph-input-v1");
}

BOOST_AUTO_TEST_CASE(SharesExactOnnxScalarMappingWithTheRuntimeBoundary)
{
  const std::vector<std::pair<int, TensorElementType>> expected = {
    {1, TensorElementType::Float32}, {10, TensorElementType::Float16},
    {7, TensorElementType::Int64}, {6, TensorElementType::Int32},
    {9, TensorElementType::Bool}, {2, TensorElementType::UInt8},
    {3, TensorElementType::INT8}, {16, TensorElementType::BFLOAT16}};
  for (const auto& [scalar, wire] : expected) {
    BOOST_CHECK_EQUAL(onnxTensorScalarType(wire), scalar);
    const auto actual = onnxTensorWireType(scalar);
    BOOST_REQUIRE(actual);
    BOOST_CHECK(*actual == wire);
  }
  for (const auto internal : {0, 4, 5, 8, 11, 17, 21, 22, 999})
    BOOST_CHECK(!onnxTensorWireType(internal));
  BOOST_CHECK_THROW(onnxTensorScalarType(static_cast<TensorElementType>(999)),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ConstantHeaderOverridesStaleScalarAnnotationWithoutChangingLegacyInspection)
{
  FilesFixture files;
  onnx::ModelProto source;
  source.set_ir_version(8);
  source.add_opset_import()->set_version(13);
  auto* graph = source.mutable_graph();
  graph->set_name("literal-header-authority");
  const auto port = [](onnx::ValueInfoProto* value, const char* name, std::int64_t extent) {
    value->set_name(name);
    auto* type = value->mutable_type()->mutable_tensor_type();
    type->set_elem_type(onnx::TensorProto::INT64);
    type->mutable_shape()->add_dim()->set_dim_value(extent);
  };
  port(graph->add_input(), "dynamic", 1);
  port(graph->add_output(), "joined", 2);
  auto* stale = graph->add_value_info();
  stale->set_name("literal");
  stale->mutable_type()->mutable_tensor_type()->set_elem_type(onnx::TensorProto::INT64);
  stale->mutable_type()->mutable_tensor_type()->mutable_shape();
  auto* constant = graph->add_node();
  constant->set_op_type("Constant"); constant->add_output("literal");
  auto* attr = constant->add_attribute();
  attr->set_name("value"); attr->set_type(onnx::AttributeProto::TENSOR);
  auto* literal = attr->mutable_t();
  literal->set_data_type(onnx::TensorProto::INT64);
  literal->add_dims(1); literal->add_int64_data(-1);
  auto* concat = graph->add_node();
  concat->set_op_type("Concat"); concat->add_input("literal"); concat->add_input("dynamic");
  concat->add_output("joined");
  auto* axis = concat->add_attribute();
  axis->set_name("axis"); axis->set_type(onnx::AttributeProto::INT); axis->set_i(0);
  const auto bytes = source.SerializeAsString();
  writeModel(files.root / "model.onnx", source);
  const auto model = inspectAutomaticOnnxModel({files.root / "model.onnx"}, control());
  const auto found = std::find_if(model.contract.tensors.begin(), model.contract.tensors.end(),
    [](const auto& tensor) { return tensor.name == "graph/literal"; });
  BOOST_REQUIRE(found != model.contract.tensors.end());
  BOOST_REQUIRE(found->dimensions); BOOST_REQUIRE_EQUAL(found->dimensions->size(), 1);
  BOOST_CHECK_EQUAL(found->dimensions->front().fixed, 1);
  BOOST_CHECK_EQUAL(found->provenance.front(), "constant-header-v1");
  const auto legacy = inspectNativeOnnxSourceGraph(model.opened.source, model.descriptor, control());
  BOOST_CHECK_EQUAL(legacy.graphMetadataJson, model.inspection.graphMetadataJson);
  BOOST_CHECK_EQUAL(std::string(model.opened.source.modelBytes.begin(),
                               model.opened.source.modelBytes.end()), bytes);
  NamedTensor input{"dynamic", TensorElementType::Int64, {1}, std::vector<std::uint8_t>(8)};
  const auto envelope = bindAutomaticOnnxShapes(model.contract, {input}, 0, 32, control());
  BOOST_REQUIRE(envelope.tensors.at("graph/joined").maxBytes);
  BOOST_CHECK_EQUAL(*envelope.tensors.at("graph/joined").maxBytes, 16);
#ifdef NDNSF_DI_ENABLE_ONNXRUNTIME_CPP
  // The original graph is executable: ORT resolves the literal header correctly.
  Ort::Env environment(ORT_LOGGING_LEVEL_FATAL, "spec233-literal");
  Ort::SessionOptions options;
  options.SetIntraOpNumThreads(1);
  Ort::Session session(environment, bytes.data(), bytes.size(), options);
  auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  std::array<std::int64_t, 1> data{7}, shape{1};
  auto actual = Ort::Value::CreateTensor<std::int64_t>(memory, data.data(), data.size(),
                                                     shape.data(), shape.size());
  const char* inputs[] = {"dynamic"}; const char* outputs[] = {"joined"};
  auto result = session.Run(Ort::RunOptions{nullptr}, inputs, &actual, 1, outputs, 1);
  const auto actualShape = result.at(0).GetTensorTypeAndShapeInfo().GetShape();
  BOOST_REQUIRE_EQUAL(actualShape.size(), 1); BOOST_CHECK_EQUAL(actualShape[0], 2);
  const auto* values = result.at(0).GetTensorData<std::int64_t>();
  BOOST_CHECK_EQUAL(values[0], -1); BOOST_CHECK_EQUAL(values[1], 7);
#endif
}

BOOST_AUTO_TEST_CASE(ConstantQuantizationInputReplacesExistingOutputShapeInsteadOfAppendingAxes)
{
  FilesFixture files;
  auto source = quantizeModel();
  auto* graph = source.mutable_graph();
  const auto originalInput = graph->input(0);
  graph->mutable_input()->Clear();
  graph->add_output()->CopyFrom(originalInput);
  auto* constant = graph->add_node();
  constant->set_op_type("Constant"); constant->add_output(originalInput.name());
  auto* attr = constant->add_attribute();
  attr->set_name("value"); attr->set_type(onnx::AttributeProto::TENSOR);
  auto* literal = attr->mutable_t();
  literal->set_data_type(onnx::TensorProto::FLOAT); literal->add_dims(2); literal->add_dims(3);
  for (int i = 0; i < 6; ++i) literal->add_float_data(1.0F);
  graph->mutable_node()->SwapElements(0, graph->node_size() - 1);
  writeModel(files.root / "model.onnx", source);
  const auto valid = inspectAutomaticOnnxModel({files.root / "model.onnx"}, control());
  BOOST_REQUIRE_EQUAL(valid.contract.quantization.size(), 1);
  BOOST_CHECK(valid.contract.quantization.front().staticParametersValidated);
  auto* axis = graph->mutable_node(1)->add_attribute();
  axis->set_name("axis"); axis->set_type(onnx::AttributeProto::INT); axis->set_i(3);
  writeModel(files.root / "model.onnx", source);
  BOOST_CHECK_THROW(inspectAutomaticOnnxModel({files.root / "model.onnx"}, control()),
                    std::runtime_error);
}

BOOST_AUTO_TEST_CASE(ReadsNBitsTailPackingAndImplicitZeroPointFromActualAttributes)
{
  FilesFixture files;
  const auto path = files.root / "model.onnx";
  writeModel(path, nBitsModel());
  const auto model = inspectAutomaticOnnxModel({path}, control());
  BOOST_CHECK_EQUAL(model.descriptor.precision, "int4");
  BOOST_CHECK_EQUAL(model.descriptor.quantizationSubtype, "weight_only_int4");
  BOOST_REQUIRE_EQUAL(model.contract.quantization.size(), 1);
  const auto& quant = model.contract.quantization.front();
  BOOST_REQUIRE(quant.bits && quant.blockSize && quant.implicitZeroPoint);
  BOOST_CHECK_EQUAL(*quant.bits, 4);
  BOOST_CHECK_EQUAL(*quant.blockSize, 32);
  BOOST_CHECK_EQUAL(*quant.implicitZeroPoint, 8);
  BOOST_CHECK(quant.staticParametersValidated);
  BOOST_REQUIRE_EQUAL(quant.constantInputs.size(), 2);
  BOOST_CHECK_EQUAL(quant.constantInputs.front().storageBytes, 96);
  BOOST_CHECK_EQUAL(quant.constantInputs.front().onnxElementType, onnx::TensorProto::UINT8);
  auto renamed = nBitsModel();
  renamed.mutable_graph()->mutable_node(0)->set_name("unregistered-exporter-name");
  writeModel(path, renamed);
  const auto other = inspectAutomaticOnnxModel({path}, control());
  BOOST_CHECK_EQUAL(other.descriptor.precision, "int4");
  BOOST_CHECK(other.descriptor.modelDigest() != model.descriptor.modelDigest());
}

BOOST_AUTO_TEST_CASE(RejectsBadPackedGeometryAndWrongScaleTypes)
{
  FilesFixture files;
  const auto path = files.root / "model.onnx";
  auto bad = nBitsModel();
  bad.mutable_graph()->mutable_initializer(0)->set_dims(2, 15);
  bad.mutable_graph()->mutable_initializer(0)->set_raw_data(std::string(90, 'x'));
  writeModel(path, bad);
  BOOST_CHECK_THROW(inspectAutomaticOnnxModel({path}, control()), std::runtime_error);
  bad = nBitsModel();
  auto* scales = bad.mutable_graph()->mutable_initializer(1);
  scales->set_data_type(onnx::TensorProto::INT32);
  scales->clear_float_data();
  for (int i = 0; i < 6; ++i) scales->add_int32_data(1);
  writeModel(path, bad);
  BOOST_CHECK_THROW(inspectAutomaticOnnxModel({path}, control()), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(PreservesOneInitializerConsumedByMultipleOperators)
{
  FilesFixture files;
  auto source = nBitsModel();
  auto* graph = source.mutable_graph();
  graph->mutable_initializer(0)->set_dims(0, 33);
  graph->mutable_initializer(0)->set_raw_data(std::string(1056, static_cast<char>(0x88)));
  auto* scale = graph->mutable_initializer(1);
  scale->set_dims(0, 66);
  scale->clear_float_data();
  for (int i = 0; i < 66; ++i) scale->add_float_data(1.0f);
  for (auto& attr : *graph->mutable_node(0)->mutable_attribute())
    if (attr.name() == "N") attr.set_i(33);
  auto* next = graph->add_node();
  next->CopyFrom(graph->node(0));
  next->set_input(0, "y");
  next->set_output(0, "z");
  graph->mutable_output(0)->set_name("z");
  graph->mutable_output(0)->mutable_type()->mutable_tensor_type()
    ->mutable_shape()->mutable_dim(2)->set_dim_value(33);
  const auto path = files.root / "model.onnx";
  writeModel(path, source);
  const auto model = inspectAutomaticOnnxModel({path}, control());
  BOOST_REQUIRE_EQUAL(model.contract.quantization.size(), 2);
  BOOST_REQUIRE(!model.contract.quantization[0].constantInputs.empty());
  BOOST_REQUIRE(!model.contract.quantization[1].constantInputs.empty());
  const std::vector<std::uint64_t> expected{0, 1};
  BOOST_CHECK(model.inspection.initializerConsumers.at("packed") == expected);
  BOOST_CHECK_EQUAL(model.contract.quantization[0].constantInputs[0].normalizedContentDigest,
                    model.contract.quantization[1].constantInputs[0].normalizedContentDigest);
}

BOOST_AUTO_TEST_CASE(PreservesBfloatScalesAndActivationTypesInNBitsInspection)
{
  FilesFixture files;
  auto source = nBitsModel();
  auto* graph = source.mutable_graph();
  auto* scale = graph->mutable_initializer(1);
  scale->set_data_type(onnx::TensorProto::BFLOAT16);
  scale->clear_float_data();
  std::string bits;
  for (int i = 0; i < 6; ++i) bits.append("\x80\x3f", 2);
  scale->set_raw_data(bits);
  graph->mutable_input(0)->mutable_type()->mutable_tensor_type()
    ->set_elem_type(onnx::TensorProto::BFLOAT16);
  graph->mutable_output(0)->mutable_type()->mutable_tensor_type()
    ->set_elem_type(onnx::TensorProto::BFLOAT16);
  const auto path = files.root / "model.onnx";
  writeModel(path, source);
  const auto model = inspectAutomaticOnnxModel({path}, control());
  BOOST_REQUIRE_EQUAL(model.contract.quantization.size(), 1);
  BOOST_CHECK(model.contract.quantization[0].staticParametersValidated);
  BOOST_REQUIRE_EQUAL(model.inspection.graph.modelOutputs.size(), 1);
  BOOST_CHECK_EQUAL(model.inspection.graph.modelOutputs[0].dtype, "bfloat16");
}

BOOST_AUTO_TEST_CASE(NormalizesZeroElementInitializerWithoutDivisionByZero)
{
  onnx::TensorProto tensor;
  tensor.set_name("empty-state");
  tensor.set_data_type(onnx::TensorProto::FLOAT16);
  for (const auto dim : {1, 8, 0, 128}) tensor.add_dims(dim);
  tensor.set_raw_data("");
  std::string bytes;
  BOOST_REQUIRE(tensor.SerializeToString(&bytes));
  const auto result = normalizedOnnxInitializerPayload({bytes.begin(), bytes.end()});
  BOOST_CHECK(result.content.empty());
  const std::vector<std::int64_t> expected{1, 8, 0, 128};
  BOOST_CHECK(result.shape == expected);
}

BOOST_AUTO_TEST_CASE(UsesInstalledStandardSchemaDefaultsAndRejectsBadChannelScales)
{
  FilesFixture files;
  const auto path = files.root / "model.onnx";
  writeModel(path, quantizeModel());
  const auto model = inspectAutomaticOnnxModel({path}, control());
  BOOST_REQUIRE_EQUAL(model.contract.quantization.size(), 1);
  const auto& quant = model.contract.quantization.front();
  BOOST_REQUIRE(quant.axis && quant.bits);
  BOOST_CHECK_EQUAL(*quant.axis, 1);
  BOOST_CHECK_EQUAL(*quant.bits, 8);
  BOOST_CHECK(quant.staticParametersValidated);
  BOOST_CHECK_EQUAL(model.descriptor.quantizationSubtype, "none");
  auto bad = quantizeModel();
  auto* scale = bad.mutable_graph()->mutable_initializer(0);
  scale->set_dims(0, 2);
  scale->mutable_float_data()->RemoveLast();
  writeModel(path, bad);
  BOOST_CHECK_THROW(inspectAutomaticOnnxModel({path}, control()), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(RejectsMalformedArityEvenWhenAttributesAreUnresolved)
{
  FilesFixture files;
  auto source = quantizeModel();
  auto* node = source.mutable_graph()->mutable_node(0);
  node->clear_input();
  auto* attr = node->add_attribute();
  attr->set_name("axis");
  attr->set_type(onnx::AttributeProto::INT);
  attr->set_ref_attr_name("caller-axis");
  const auto path = files.root / "model.onnx";
  writeModel(path, source);
  BOOST_CHECK_THROW(inspectAutomaticOnnxModel({path}, control()), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(RecordsReferencedFunctionScopesWithoutInventingDynamicParameterValues)
{
  FilesFixture files;
  auto source = quantizeModel();
  auto* custom = source.add_opset_import();
  custom->set_domain("org.ndnsf.fixture");
  custom->set_version(1);
  auto* function = source.add_functions();
  function->set_name("UnregisteredFunction");
  function->set_domain("org.ndnsf.fixture");
  function->add_opset_import()->set_version(13);
  for (const auto* name : {"fx", "fs", "fz"}) function->add_input(name);
  function->add_output("fy");
  auto* body = function->add_node();
  body->set_op_type("QuantizeLinear");
  for (const auto* name : {"fx", "fs", "fz"}) body->add_input(name);
  body->add_output("fy");
  auto* call = source.mutable_graph()->mutable_node(0);
  call->set_domain("org.ndnsf.fixture");
  call->set_op_type("UnregisteredFunction");
  const auto path = files.root / "model.onnx";
  writeModel(path, source);
  const auto model = inspectAutomaticOnnxModel({path}, control());
  BOOST_REQUIRE_EQUAL(model.contract.operators.size(), 2);
  BOOST_CHECK(model.contract.operators[0].atomicBody);
  BOOST_CHECK_EQUAL(model.contract.operators[1].scope, "function/0");
  BOOST_REQUIRE_EQUAL(model.contract.quantization.size(), 1);
  BOOST_CHECK(!model.contract.quantization[0].staticParametersValidated);
  BOOST_CHECK(model.contract.quantization[0].constantInputs.empty());
  BOOST_CHECK(!model.contract.quantization[0].bits);
}

BOOST_AUTO_TEST_CASE(ReadsTypedAndRawIntegerLiteralsWithoutSignednessOrEndianLoss)
{
  FilesFixture files;
  auto source = integerLiteralModel();
  auto* typed = source.mutable_graph()->add_initializer();
  typed->set_name("small,I32=values"); typed->set_data_type(onnx::TensorProto::INT32);
  typed->add_dims(4);
  for (const auto v : {std::numeric_limits<std::int32_t>::min(), -1, 0,
                        std::numeric_limits<std::int32_t>::max()}) typed->add_int32_data(v);
  auto* raw = source.mutable_graph()->add_initializer();
  raw->set_name("raw-I64"); raw->set_data_type(onnx::TensorProto::INT64); raw->add_dims(2);
  raw->set_raw_data(std::string(7, '\0') + std::string(1, static_cast<char>(0x80)) +
                    std::string(7, static_cast<char>(0xff)) +
                    std::string(1, static_cast<char>(0x7f)));
  auto* node = source.mutable_graph()->add_node();
  node->set_op_type("Constant"); node->add_output("tensor-scalar");
  auto* attr = node->add_attribute(); attr->set_name("value");
  attr->set_type(onnx::AttributeProto::TENSOR);
  attr->mutable_t()->set_data_type(onnx::TensorProto::INT64);
  attr->mutable_t()->add_int64_data(-7);
  const auto path = files.root / "model.onnx"; writeModel(path, source);
  const auto model = inspectAutomaticOnnxModel({path}, control());
  const std::vector<std::int64_t> expected32{std::numeric_limits<std::int32_t>::min(), -1, 0,
                                           std::numeric_limits<std::int32_t>::max()};
  const std::vector<std::int64_t> expected64{std::numeric_limits<std::int64_t>::min(),
                                           std::numeric_limits<std::int64_t>::max()};
  BOOST_CHECK(model.contract.integerLiterals.at("graph/small,I32=values") == expected32);
  BOOST_CHECK(model.contract.integerLiterals.at("graph/raw-I64") == expected64);
  BOOST_CHECK(model.contract.integerLiterals.at("graph/tensor-scalar") ==
              std::vector<std::int64_t>{-7});
  BOOST_CHECK_EQUAL(model.contract.integerLiterals.size(), 3);
}

BOOST_AUTO_TEST_CASE(BoundsScalarEmptyListAndLiteralElementCountWithoutInventingValues)
{
  FilesFixture files;
  auto source = integerLiteralModel();
  for (const auto count : {0, 64, 65}) {
    auto* node = source.mutable_graph()->add_node(); node->set_op_type("Constant");
    node->add_output("list-" + std::to_string(count));
    auto* attr = node->add_attribute(); attr->set_name("value_ints");
    attr->set_type(onnx::AttributeProto::INTS);
    for (int i = 0; i < count; ++i) attr->add_ints(i - 32);
    auto* tensor = source.mutable_graph()->add_initializer();
    tensor->set_name("tensor-" + std::to_string(count));
    tensor->set_data_type(onnx::TensorProto::INT64); tensor->add_dims(count);
    for (int i = 0; i < count; ++i) tensor->add_int64_data(i - 32);
  }
  auto* scalar = source.mutable_graph()->add_node(); scalar->set_op_type("Constant");
  scalar->add_output("integer-scalar");
  auto* attr = scalar->add_attribute(); attr->set_name("value_int");
  attr->set_type(onnx::AttributeProto::INT); attr->set_i(-99);
  const auto path = files.root / "model.onnx"; writeModel(path, source);
  const auto model = inspectAutomaticOnnxModel({path}, control());
  const auto& literals = model.contract.integerLiterals;
  BOOST_CHECK(literals.at("graph/list-0").empty());
  BOOST_CHECK(literals.at("graph/tensor-0").empty());
  BOOST_REQUIRE_EQUAL(literals.at("graph/list-64").size(), 64);
  BOOST_CHECK_EQUAL(literals.at("graph/list-64").front(), -32);
  BOOST_CHECK_EQUAL(literals.at("graph/list-64").back(), 31);
  BOOST_CHECK(literals.at("graph/list-64") == literals.at("graph/tensor-64"));
  BOOST_CHECK_EQUAL(literals.count("graph/list-65"), 0);
  BOOST_CHECK_EQUAL(literals.count("graph/tensor-65"), 0);
  BOOST_CHECK(literals.at("graph/integer-scalar") == std::vector<std::int64_t>{-99});
}

BOOST_AUTO_TEST_CASE(ReadsSmallExternalIntegerRangeWithoutChangingPhysicalSource)
{
  FilesFixture files;
  auto source = integerLiteralModel();
  auto* tensor = source.mutable_graph()->add_initializer();
  tensor->set_name("range"); tensor->set_data_type(onnx::TensorProto::INT32); tensor->add_dims(2);
  tensor->set_data_location(onnx::TensorProto::EXTERNAL);
  for (const auto& pair : std::vector<std::pair<std::string, std::string>>{
         {"location", "weights/integers.bin"}, {"offset", "4"}, {"length", "8"}}) {
    auto* item = tensor->add_external_data(); item->set_key(pair.first); item->set_value(pair.second);
  }
  const std::vector<std::uint8_t> bytes{42, 42, 42, 42, 0, 0, 0, 128, 255, 255, 255, 127};
  FilesFixture::write(files.root / "weights/integers.bin", bytes);
  const auto path = files.root / "model.onnx"; writeModel(path, source);
  std::string original; BOOST_REQUIRE(source.SerializeToString(&original));
  const auto model = inspectAutomaticOnnxModel({path}, control());
  const std::vector<std::int64_t> expected{std::numeric_limits<std::int32_t>::min(),
                                         std::numeric_limits<std::int32_t>::max()};
  BOOST_CHECK(model.contract.integerLiterals.at("graph/range") == expected);
  BOOST_CHECK(model.opened.source.modelBytes ==
              std::vector<std::uint8_t>(original.begin(), original.end()));
  std::ifstream input(files.root / "weights/integers.bin", std::ios::binary);
  const std::vector<std::uint8_t> after{std::istreambuf_iterator<char>(input),
                                       std::istreambuf_iterator<char>()};
  BOOST_CHECK(after == bytes);
}

BOOST_AUTO_TEST_CASE(LocalFunctionShadowCannotInventABuiltinConstantLiteral)
{
  FilesFixture files;
  auto source = integerLiteralModel();
  auto* fn = source.add_functions();
  fn->set_name("Constant"); fn->add_input("arg"); fn->add_output("result");
  fn->add_attribute("value_int");
  fn->add_opset_import()->set_version(13);
  auto* body = fn->add_node(); body->set_op_type("Identity"); body->add_input("arg");
  body->add_output("result");
  auto* input = source.mutable_graph()->add_input(); input->set_name("function-argument");
  auto* type = input->mutable_type()->mutable_tensor_type();
  type->set_elem_type(onnx::TensorProto::FLOAT);
  type->mutable_shape()->add_dim()->set_dim_value(2);
  auto* call = source.mutable_graph()->add_node();
  call->set_op_type("Constant"); call->add_input("function-argument"); call->add_output("opaque");
  auto* attr = call->add_attribute(); attr->set_name("value_int");
  attr->set_type(onnx::AttributeProto::INT); attr->set_i(777);
  auto* floating = call->add_attribute(); floating->set_name("value_float");
  floating->set_type(onnx::AttributeProto::FLOAT); floating->set_f(1.0F);
  const auto path = files.root / "model.onnx"; writeModel(path, source);
  const auto model = inspectAutomaticOnnxModel({path}, control());
  BOOST_CHECK(model.contract.integerLiterals.empty());
  BOOST_CHECK(model.contract.floatingLiterals.empty());
}

BOOST_AUTO_TEST_CASE(ReferencedAttributeDoesNotSupplyItsUnresolvedFallbackValue)
{
  FilesFixture files;
  auto source = integerLiteralModel();
  auto* floating = source.mutable_graph()->add_node(); floating->set_op_type("Constant");
  floating->add_output("unresolved-float");
  auto* floatingAttribute = floating->add_attribute(); floatingAttribute->set_name("value_float");
  floatingAttribute->set_type(onnx::AttributeProto::FLOAT);
  floatingAttribute->set_ref_attr_name("unbound-float"); floatingAttribute->set_f(1.0F);
  auto* node = source.mutable_graph()->add_node(); node->set_op_type("Constant");
  node->add_output("unresolved");
  auto* attr = node->add_attribute(); attr->set_name("value_int");
  attr->set_type(onnx::AttributeProto::INT); attr->set_ref_attr_name("unbound");
  attr->set_i(555);
  const auto path = files.root / "model.onnx"; writeModel(path, source);
  const auto model = inspectAutomaticOnnxModel({path}, control());
  BOOST_CHECK(model.contract.integerLiterals.empty());
  BOOST_CHECK(model.contract.floatingLiterals.empty());
  BOOST_CHECK_EQUAL(model.contract.operators.back().attributeReferences.at("value_int"), "unbound");
}

BOOST_AUTO_TEST_CASE(ZeroElementTensorCannotDiscardNonemptyTypedOrRawSourceValues)
{
  for (const auto field : {0, 1, 2, 3, 4, 5, 6}) {
    onnx::TensorProto tensor;
    tensor.set_name("malformed-empty"); tensor.add_dims(0);
    tensor.set_data_type(onnx::TensorProto::INT32);
    if (field == 0) tensor.add_int32_data(1);
    if (field == 1) tensor.add_int64_data(1);
    if (field == 2) tensor.add_float_data(1);
    if (field == 3) tensor.add_double_data(1);
    if (field == 4) tensor.add_uint64_data(1);
    if (field == 5) tensor.add_string_data("unexpected");
    if (field == 6) tensor.set_raw_data(std::string(4, '\0'));
    std::string encoded; BOOST_REQUIRE(tensor.SerializeToString(&encoded));
    BOOST_CHECK_THROW(normalizedOnnxInitializerPayload({encoded.begin(), encoded.end()}),
                      std::runtime_error);
  }
  FilesFixture files;
  for (const auto type : {onnx::TensorProto::INT32, onnx::TensorProto::INT64}) {
    auto source = integerLiteralModel();
    auto* tensor = source.mutable_graph()->add_initializer();
    tensor->set_name("bad-zero"); tensor->set_data_type(type); tensor->add_dims(0);
    if (type == onnx::TensorProto::INT32) tensor->add_int32_data(1);
    else tensor->add_int64_data(1);
    const auto path = files.root / "model.onnx"; writeModel(path, source);
    BOOST_CHECK_THROW(inspectAutomaticOnnxModel({path}, control()), std::runtime_error);
  }
}

BOOST_AUTO_TEST_CASE(OneShotOwnerExceptionsInsideGenerationCannotBecomeUnsupportedDiagnostics)
{
  FilesFixture files;
  const auto path = files.root / "model.onnx";
  writeModel(path, integerLiteralModel());
  std::uint64_t allFences = 0;
  auto counting = control(); counting.requireActive = [&] { ++allFences; };
  const auto baseline = inspectAutomaticOnnxModel({path}, counting);
  BOOST_REQUIRE(!baseline.contract.generation);
  std::uint64_t finalValidation = 0;
  counting = control(); counting.requireActive = [&] { ++finalValidation; };
  baseline.contract.validate(counting);
  // The inspected source path validates the contract and checks one final
  // owner fence after derivation. Select the last fence inside that derivation.
  BOOST_REQUIRE_GT(allFences, finalValidation + 1);
  const auto insideDerivation = allFences - finalValidation - 1;
  const auto descriptors = [] {
    return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                         std::filesystem::directory_iterator());
  };
  const auto before = descriptors();
  for (const bool semanticType : {false, true}) {
    std::uint64_t calls = 0;
    bool fired = false;
    auto cancelled = control();
    cancelled.requireActive = [&] {
      if (++calls != insideDerivation) return;
      fired = true;
      if (semanticType) throw AutomaticGenerationUnproven("one-shot owner cancellation");
      throw std::invalid_argument("one-shot owner cancellation");
    };
    BOOST_CHECK_EXCEPTION(inspectAutomaticOnnxModel({path}, cancelled), std::invalid_argument,
      [](const auto& error) { return std::string(error.what()) == "one-shot owner cancellation"; });
    BOOST_CHECK(fired);
    BOOST_CHECK_EQUAL(descriptors(), before);
  }
}

BOOST_AUTO_TEST_CASE(FloatingScalarFactsPreserveIndependentIeeeBitPatterns)
{
  FilesFixture files;
  auto source = integerLiteralModel();
  struct Scalar
  {
    std::string name;
    int type;
    std::vector<std::uint8_t> bytes;
  };
  const std::vector<Scalar> scalars{
    {"f32-one", 1, {0, 0, 128, 63}}, {"f32-negative-zero", 1, {0, 0, 0, 128}},
    {"f32-negative-infinity", 1, {0, 0, 128, 255}}, {"f32-nan", 1, {69, 35, 193, 127}},
    {"f16-one", 10, {0, 60}}, {"f16-negative-zero", 10, {0, 128}},
    {"f16-negative-infinity", 10, {0, 252}}, {"f16-nan", 10, {85, 126}},
    {"bf16-one", 16, {128, 63}}, {"bf16-negative-zero", 16, {0, 128}},
    {"bf16-negative-infinity", 16, {128, 255}}, {"bf16-nan", 16, {197, 127}}};
  for (std::size_t index = 0; index < scalars.size(); ++index) {
    const auto& scalar = scalars[index];
    onnx::TensorProto* tensor = nullptr;
    if (index % 2 == 0) {
      tensor = source.mutable_graph()->add_initializer();
      tensor->set_name(scalar.name);
    }
    else {
      auto* node = source.mutable_graph()->add_node();
      node->set_op_type("Constant"); node->add_output(scalar.name);
      auto* attribute = node->add_attribute();
      attribute->set_name("value"); attribute->set_type(onnx::AttributeProto::TENSOR);
      tensor = attribute->mutable_t();
    }
    tensor->set_data_type(scalar.type);
    if (index % 3 == 0) tensor->add_dims(1);
    if (scalar.name == "f32-one") tensor->add_float_data(1.0F);
    else if (scalar.name == "f16-one") tensor->add_int32_data(0x3c00);
    else if (scalar.name == "bf16-one") tensor->add_int32_data(0x3f80);
    else tensor->set_raw_data(std::string(scalar.bytes.begin(), scalar.bytes.end()));
  }
  for (const bool list : {false, true}) {
    auto* node = source.mutable_graph()->add_node(); node->set_op_type("Constant");
    node->add_output(list ? "compact-list" : "compact-scalar");
    auto* attribute = node->add_attribute();
    attribute->set_name(list ? "value_floats" : "value_float");
    attribute->set_type(list ? onnx::AttributeProto::FLOATS : onnx::AttributeProto::FLOAT);
    if (list) attribute->add_floats(-0.0F);
    else attribute->set_f(-std::numeric_limits<float>::infinity());
  }
  writeModel(files.root / "model.onnx", source);
  const auto model = inspectAutomaticOnnxModel({files.root / "model.onnx"}, control());
  BOOST_REQUIRE_EQUAL(model.contract.floatingLiterals.size(), scalars.size() + 2);
  for (const auto& scalar : scalars)
    BOOST_CHECK(model.contract.floatingLiterals.at("graph/" + scalar.name) == scalar.bytes);
  BOOST_CHECK(model.contract.floatingLiterals.at("graph/compact-list") ==
              std::vector<std::uint8_t>({0, 0, 0, 128}));
  BOOST_CHECK(model.contract.floatingLiterals.at("graph/compact-scalar") ==
              std::vector<std::uint8_t>({0, 0, 128, 255}));
  const auto encoded = model.contract.canonicalJson(control());
  const auto decoded = AutomaticOnnxContract::fromCanonicalJson(encoded, control());
  BOOST_CHECK(decoded.floatingLiterals == model.contract.floatingLiterals);
  BOOST_CHECK_EQUAL(decoded.canonicalJson(control()), encoded);
  auto noScalars = model.contract; noScalars.floatingLiterals.clear();
  BOOST_CHECK_EQUAL(noScalars.factsJson(), model.contract.factsJson());
  BOOST_CHECK_NE(noScalars.digest(control()), model.contract.digest(control()));
}

#ifdef NDNSF_DI_ENABLE_ONNXRUNTIME_CPP
BOOST_AUTO_TEST_CASE(Qwen4PleEosUsesPreviousTokensBeforeReset)
{
  qwen4::PleConfig config;
  config.vocabSize = 256;
  config.eosTokenId = 255;
  config.ngramVocabSizeBase = 17;
  config.headsPerNgram = 1;
  // The EOS hashes with {6, 5}, while the next token hashes with {EOS, EOS}.
  const std::vector<std::int64_t> expected{11, 33, 11, 17, 4, 22};
  BOOST_CHECK(qwen4::qwen4PleNgramIdsWithContext({255, 7, 8}, {5, 6}, config) == expected);
  const auto all = qwen4::qwen4PleNgramIds({5, 6, 255, 7, 8}, config);
  BOOST_REQUIRE_EQUAL(all.size(), 10);
  BOOST_CHECK(std::equal(expected.begin(), expected.end(), all.begin() + 4));
}

BOOST_AUTO_TEST_CASE(Qwen4PleNgramIdsMatchFrozenLayerOneFacts)
{
  qwen4::PleConfig config;
  config.vocabSize = 1000;
  config.eosTokenId = 9;
  config.ngramVocabSizeBase = 10000;
  config.ngramSize = 3;
  config.headsPerNgram = 8;
  config.pleLayerIndex = 1;
  config.seed = 1234;
  const std::vector<std::int64_t> ids{5, 6, 7};
  const std::vector<std::int64_t> expected{
    8241, 16868, 22731, 30530, 49697, 51462, 61757, 70517,
    89512, 100171, 103287, 118929, 123277, 133925, 144794, 155286,
    7853, 11591, 29890, 30416, 49037, 50757, 67232, 74666,
    83672, 95100, 106517, 111479, 121159, 135038, 147738, 155115,
    3414, 17554, 26725, 36746, 40419, 51319, 65069, 73464,
    82134, 93553, 110577, 120031, 128755, 134894, 142649, 151350};
  BOOST_CHECK(qwen4::qwen4PleNgramIds(ids, config) == expected);
  auto bad = config;
  bad.ngramSize = 1;
  BOOST_CHECK_THROW(qwen4::qwen4PleNgramIds(ids, bad), std::invalid_argument);
  BOOST_CHECK_THROW(qwen4::qwen4PleNgramIds({}, config), std::invalid_argument);

  const std::vector<std::uint16_t> table{
    0x3f80, 0x4000, 0x4040, 0x4080,
    0x40a0, 0x40c0, 0x40e0, 0x4100,
    0x4120, 0x4140, 0x4160, 0x4180};
  const std::vector<std::int64_t> rows{2, 0, 1};
  const auto gathered = qwen4::qwen4PleGatherBf16({table.data(), 3, 4}, rows);
  const std::vector<std::uint16_t> expectedGather{
    0x4120, 0x4140, 0x4160, 0x4180,
    0x3f80, 0x4000, 0x4040, 0x4080,
    0x40a0, 0x40c0, 0x40e0, 0x4100};
  BOOST_CHECK(gathered == expectedGather);
  BOOST_CHECK_THROW(qwen4::qwen4PleGatherBf16({table.data(), 3, 4}, {3}),
                    std::invalid_argument);
  BOOST_CHECK_THROW(qwen4::qwen4PleGatherBf16({nullptr, 3, 4}, rows),
                    std::invalid_argument);
  const qwen4::PleShardLayout layout;
  const auto first = qwen4::qwen4PleLocateRow(0, layout);
  BOOST_CHECK_EQUAL(first.shard, 0); BOOST_CHECK_EQUAL(first.row, 0);
  const auto boundary = qwen4::qwen4PleLocateRow(layout.rowsPerShard, layout);
  BOOST_CHECK_EQUAL(boundary.shard, 1); BOOST_CHECK_EQUAL(boundary.row, 0);
  const auto last = qwen4::qwen4PleLocateRow(layout.rowsPerShard * layout.shardCount - 1,
                                             layout);
  BOOST_CHECK_EQUAL(last.shard, layout.shardCount - 1);
  BOOST_CHECK_EQUAL(last.row, layout.rowsPerShard - 1);
  BOOST_CHECK_THROW(qwen4::qwen4PleLocateRow(layout.rowsPerShard * layout.shardCount, layout),
                    std::invalid_argument);
  const qwen4::PleShortConvResult conv = qwen4::qwen4PleShortConv(
    {1.0F, 2.0F}, 2, 1, {0.5F, 0.25F, 0.125F, 0.0625F},
    std::vector<float>(9, 0.0F));
  BOOST_CHECK_CLOSE(conv.output.at(0), 0.0322262447F, 0.0001);
  BOOST_CHECK_CLOSE(conv.output.at(1), 0.0664011717F, 0.0001);
  const std::vector<float> expectedState{0, 0, 0, 0, 0, 0, 0, 1, 2};
  BOOST_CHECK(conv.state == expectedState);
  BOOST_CHECK_THROW(qwen4::qwen4PleShortConv({1.0F}, 2, 1, {1, 1, 1, 1},
                                              std::vector<float>(9, 0)), std::invalid_argument);
  const auto normed = qwen4::qwen4PleRmsNorm({3.0F, 4.0F}, 1, 1, 2, 0.0F, {0.0F, 0.0F});
  BOOST_CHECK_CLOSE(normed.at(0), 0.8485281374F, 0.0001);
  BOOST_CHECK_CLOSE(normed.at(1), 1.1313708499F, 0.0001);
  const auto normedPlusOne = qwen4::qwen4PleRmsNorm({3.0F, 4.0F}, 1, 1, 2, 0.0F, {1.0F, 1.0F});
  BOOST_CHECK_CLOSE(normedPlusOne.at(0), 1.6970562748F, 0.0001);
  const auto gated = qwen4::qwen4PleGateValue({3.0F, 4.0F}, {3.0F, 4.0F}, {10.0F, 10.0F},
                                               1, 1, 2);
  BOOST_CHECK_CLOSE(gated.at(0), 9.8529106665F, 0.0001);
  BOOST_CHECK_CLOSE(gated.at(1), 9.8529106665F, 0.0001);
  BOOST_CHECK_THROW(qwen4::qwen4PleGateValue({3.0F}, {3.0F, 4.0F}, {10.0F, 10.0F}, 1, 1, 2),
                    std::invalid_argument);
  const auto linear = qwen4::qwen4PleLinear({1, 2, 3, 4}, 2, 2, 2, {1, 0, 0, 1});
  const std::vector<float> expectedLinear{1, 2, 3, 4};
  BOOST_CHECK(linear == expectedLinear);
  BOOST_CHECK_THROW(qwen4::qwen4PleLinear({1, 2}, 1, 2, 2, {1, 0, 0, 1, 1, 1}),
                    std::invalid_argument);
  const std::vector<std::uint16_t> pleTable{0x3f80};
  qwen4::PleLayerWeights pleWeights;
  pleWeights.key.assign(16, 1.0F);
  pleWeights.value.assign(16, 1.0F);
  pleWeights.normKey.assign(1, 0.0F);
  pleWeights.normQuery.assign(1, 0.0F);
  pleWeights.normConv.assign(1, 0.0F);
  const std::vector<float> pleHidden{1.0F};
  const std::vector<std::int64_t> pleIds(16, 0);
  std::vector<float> nextState;
  const auto pleOutput = qwen4::qwen4PleLayer(
    pleHidden, pleIds, {pleTable.data(), 1, 1}, 1, 1, 1, pleWeights, 1e-6F,
    std::vector<float>(9, 0.0F), {0, 0, 0, 0}, &nextState);
  BOOST_CHECK_CLOSE(pleOutput.at(0), 11.6969366F, 0.0001);
  std::vector<float> expectedPleState(9, 0.0F);
  expectedPleState.back() = 1.0F;
  BOOST_CHECK(nextState == expectedPleState);
  qwen4::HcWeights hcWeights;
  hcWeights.norm = {0.0F};
  hcWeights.down = {1.0F};
  hcWeights.up = {1.0F};
  hcWeights.block = {1.0F};
  const auto hc = qwen4::qwen4HcMix(pleHidden, 1, 1, 1, 1, hcWeights, 1e-6F, true);
  BOOST_CHECK_CLOSE(hc.mixed.at(0), 0.6750375274F, 0.0001);
  BOOST_CHECK_CLOSE(hc.injection.at(0), 1.46211716F, 0.0001);
  const auto hcNoInject = qwen4::qwen4HcMix(pleHidden, 1, 1, 1, 1, hcWeights, 1e-6F, false);
  BOOST_CHECK(hcNoInject.mixed == hc.mixed);
  BOOST_CHECK(hcNoInject.injection.empty());
  const auto expanded = qwen4::qwen4HcExpand({1, 2, 3, 2}, {10, 10}, {0.5F, 0.5F}, 1, 2, 2);
  BOOST_CHECK(expanded == std::vector<float>({6, 7, 8, 7}));
  BOOST_CHECK_THROW(qwen4::qwen4HcExpand({1, 2}, {10}, {0.5F}, 1, 2, 2),
                    std::invalid_argument);
  const auto routing = qwen4::qwen4MoeRoute({1.0F, 0.0F}, 1, 2, 2, 1, {1.0F, 0.0F, 0.0F, 0.0F});
  BOOST_CHECK_EQUAL(routing.indices.at(0), 0);
  BOOST_CHECK_CLOSE(routing.weights.at(0), 1.0F, 0.0001);
  const auto split = qwen4::qwen4MoeRoute({1.0F, 0.0F}, 1, 2, 2, 2, {1.0F, 0.0F, 0.0F, 0.0F});
  BOOST_CHECK_EQUAL(split.indices.at(0), 0); BOOST_CHECK_EQUAL(split.indices.at(1), 1);
  BOOST_CHECK_CLOSE(split.weights.at(0) + split.weights.at(1), 1.0F, 0.0001);
  BOOST_CHECK_THROW(qwen4::qwen4MoeRoute({1.0F}, 1, 2, 2, 1, {1, 0, 0, 0}),
                    std::invalid_argument);
  const qwen4::MoeRouting partialRouting{{0}, {1.0F}};
  const std::vector<float> gateUp{1, 0, 0, 1, 1, 0, 0, 0};
  const std::vector<float> down{1, 0, 1, 0};
  const auto partial = qwen4::qwen4MoePartial({1.0F, 0.0F}, partialRouting,
                                               1, 2, 2, 1, gateUp, down, 0, 1);
  BOOST_CHECK_CLOSE(partial.at(0), 0.7310585786F, 0.0001);
  BOOST_CHECK_CLOSE(partial.at(1), 0.7310585786F, 0.0001);
  BOOST_CHECK_THROW(qwen4::qwen4MoePartial({1.0F, 0.0F}, partialRouting,
                                           1, 2, 2, 1, gateUp, down, 1, 1),
                    std::invalid_argument);
  const auto range0 = qwen4::qwen4MoeChannelRange(0, 2, 512);
  BOOST_CHECK_EQUAL(range0.lo, 0); BOOST_CHECK_EQUAL(range0.hi, 256);
  const auto range1 = qwen4::qwen4MoeChannelRange(1, 2, 512);
  BOOST_CHECK_EQUAL(range1.lo, 256); BOOST_CHECK_EQUAL(range1.hi, 512);
  BOOST_CHECK_THROW(qwen4::qwen4MoeChannelRange(2, 2, 512), std::invalid_argument);
  const auto summed = qwen4::qwen4MoeSum({{1, 2, 3}, {4, 5, 6}}, 3);
  BOOST_CHECK(summed == std::vector<float>({5, 7, 9}));
  BOOST_CHECK_THROW(qwen4::qwen4MoeSum({{1, 2}}, 3), std::invalid_argument);
  const auto moeBlock = qwen4::qwen4MoeBlock({{1, 2}, {3, 4}}, {5, 6}, 2);
  BOOST_CHECK(moeBlock == std::vector<float>({9, 12}));
  BOOST_CHECK_THROW(qwen4::qwen4MoeBlock({{1, 2}}, {5}, 2), std::invalid_argument);
  const auto delta = qwen4::qwen4GatedDeltaStep(
    {1, 0}, {1, 0}, {2, 0, 2, 0}, {1, 1}, {0, 0},
    std::vector<float>(8, 0.0F), 1, 2, 2, 2);
  BOOST_CHECK_CLOSE(delta.output.at(0), 1.4142135624F, 0.0001);
  BOOST_CHECK_CLOSE(delta.output.at(1), 0.0F, 0.0001);
  BOOST_CHECK_CLOSE(delta.output.at(2), 1.4142135624F, 0.0001);
  BOOST_CHECK_CLOSE(delta.state.at(0), 2.0F, 0.0001);
  BOOST_CHECK_CLOSE(delta.state.at(4), 2.0F, 0.0001);
  BOOST_CHECK_THROW(qwen4::qwen4GatedDeltaStep({1, 0}, {1, 0}, {2, 0}, {1}, {0},
                                               std::vector<float>(8, 0), 1, 1, 2, 2),
                    std::invalid_argument);
  const auto deltaConv = qwen4::qwen4GatedDeltaConv(
    {1, 2}, 2, 1, {0.5F, 0.25F, 0.125F, 0.0625F}, std::vector<float>(3, 0.0F));
  BOOST_CHECK_CLOSE(deltaConv.output.at(0), 0.0322262447F, 0.0001);
  BOOST_CHECK_CLOSE(deltaConv.output.at(1), 0.1405441252F, 0.0001);
  BOOST_CHECK((deltaConv.state == std::vector<float>({0, 1, 2})));
  const auto gatedNorm = qwen4::qwen4RmsNormGated({3.0F, 4.0F}, {1.0F, 1.0F},
                                                  1, 2, 0.0F, {1.0F, 1.0F});
  BOOST_CHECK_CLOSE(gatedNorm.at(0), 0.6203237770F, 0.0001);
  BOOST_CHECK_CLOSE(gatedNorm.at(1), 0.8270984293F, 0.0001);
  const auto gatedNormSigmoid = qwen4::qwen4RmsNormGated(
    {3.0F, 4.0F}, {2.0F, 2.0F}, 1, 2, 0.0F, {1.0F, 1.0F});
  BOOST_CHECK_CLOSE(gatedNormSigmoid.at(0), 0.7473811040F, 0.0001);
  BOOST_CHECK_CLOSE(gatedNormSigmoid.at(1), 0.9965081387F, 0.0001);
  BOOST_CHECK_THROW(qwen4::qwen4RmsNormGated({3.0F}, {3.0F}, 1, 2, 0.0F, {1, 1}),
                    std::invalid_argument);
  qwen4::GatedDeltaWeights deltaWeights;
  deltaWeights.inQkv = {1, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0};
  deltaWeights.inZ = {1, 0, 0, 1};
  deltaWeights.inB = {0, 0};
  deltaWeights.inA = {0, 0};
  deltaWeights.conv.assign(24, 0.0F);
  for (int channel = 0; channel < 6; ++channel) deltaWeights.conv.at(channel * 4 + 3) = 1.0F;
  deltaWeights.out = {1, 0, 0, 1};
  deltaWeights.normGated = {1, 1};
  deltaWeights.aLog = {-10.0F};
  deltaWeights.dtBias = {0.0F};
  qwen4::GatedDeltaState deltaState;
  deltaState.conv.assign(18, 0.0F);
  deltaState.recurrent.assign(4, 0.0F);
  const auto decoded = qwen4::qwen4GatedDeltaDecode(
    {1.0F, 0.0F}, deltaWeights, deltaState, 2, 1, 1, 2, 2, 1e-6F);
  BOOST_CHECK_CLOSE(decoded.output.at(0), 1.0338729568F, 0.001);
  BOOST_CHECK_CLOSE(decoded.output.at(1), 0.0F, 0.0001);
  const auto shared = qwen4::qwen4MoeShared({1.0F}, 1, 1, 1, {1.0F}, {1.0F}, {1.0F}, {0.0F});
  BOOST_CHECK_CLOSE(shared.at(0), 0.3655292893F, 0.0001);
  BOOST_CHECK_THROW(qwen4::qwen4MoeShared({1.0F}, 1, 1, 1, {1.0F}, {1.0F}, {1.0F},
                                           {1.0F, 1.0F}), std::invalid_argument);
  const std::vector<float> qsaQuery{1, 0};
  const std::vector<float> qsaKeys{
    1, 0, 1, 0, 1, 0, 1, 0,
    0, 1, 0, 1, 0, 1, 0, 1};
  const auto selected = qwen4::qwen4QsaSelect(qsaQuery, 1, 2, qsaKeys, 8, 4, 1);
  BOOST_CHECK(selected == std::vector<std::int64_t>({0, 1, 2, 3}));
  BOOST_CHECK_THROW(qwen4::qwen4QsaSelect({1, 0}, 1, 2, qsaKeys, 8, 0, 1),
                    std::invalid_argument);
  const auto mrope = qwen4::qwen4MropeFrequencies(1, 2, 3, 256, 64, 1e7, 11, 11, 10);
  std::vector<float> ropeInput(256, 1.0F);
  const auto rotated = qwen4::qwen4ApplyMrope(ropeInput, 1, 256, mrope);
  BOOST_CHECK_CLOSE(rotated.at(0), -0.30116868F, 0.001);
  BOOST_CHECK_CLOSE(rotated.at(32), 1.38177329F, 0.001);
  BOOST_CHECK_CLOSE(rotated.at(64), 1.0F, 0.0001);
  BOOST_CHECK_THROW(qwen4::qwen4MropeFrequencies(1, 2, 3, 0, 64, 1e7, 11, 11, 10),
                    std::invalid_argument);
  qwen4::AttentionWeights attentionWeights;
  attentionWeights.qProj = {1, 0, 0, 0, 0, 0, 0, 0};
  attentionWeights.kProj = {1, 0, 0, 0};
  attentionWeights.vProj = {1, 0, 0, 0};
  attentionWeights.oProj = {1, 0, 0, 0};
  attentionWeights.qNorm = {0, 0};
  attentionWeights.kNorm = {0, 0};
  const std::vector<float> identityRope{1, 1};
  const std::vector<float> zeroRope{0, 0};
  const auto attention = qwen4::qwen4AttentionStep(
    {1.0F, 0.0F}, attentionWeights, {{}, {}}, 2, 1, 1, 2,
    identityRope, zeroRope, {});
  BOOST_CHECK_CLOSE(attention.output.at(0), 0.5F, 0.0001);
  BOOST_CHECK_CLOSE(attention.output.at(1), 0.0F, 0.0001);
  const auto qsa = qwen4::qwen4QsaProject({1.0F, 0.0F}, 2,
    {1, 0, 0, 0, 1, 0, 0, 0}, {0, 0}, {0, 0}, 1, 1, 2, {1, 1}, {0, 0});
  BOOST_CHECK_CLOSE(qsa.query.at(0), 1.41421211F, 0.0001);
  BOOST_CHECK_CLOSE(qsa.key.at(0), 1.0F, 0.0001);
  const std::vector<float> indexerWeights{1, 0, 0, 1, 3, 0, 0, -2};
  const auto projected = qwen4::qwen4QsaProject({1, 0, 0, 2}, 2, indexerWeights,
    {0, 0}, {0, 0}, 1, 1, 2, {1, 1, 0, 0}, {0, 0, 1, 1}, 2);
  BOOST_REQUIRE_EQUAL(projected.query.size(), 4);
  BOOST_CHECK_CLOSE(projected.query[0], 1.41421211F, 0.0001);
  BOOST_CHECK_EQUAL(projected.query[1], 0.0F);
  BOOST_CHECK_CLOSE(projected.query[2], -1.41421321F, 0.0001);
  BOOST_CHECK_EQUAL(projected.query[3], 0.0F);
  BOOST_CHECK(projected.key == std::vector<float>({3, 0, 0, -4}));
  BOOST_CHECK_THROW(qwen4::qwen4QsaProject({1, 0, 0, 2}, 2, indexerWeights,
    {0, 0}, {0, 0}, 1, 1, 2, {1, 1}, {0, 0}, 2), std::invalid_argument);
  qwen4::MoeWeights moeWeights;
  moeWeights.router.assign(4, 0.0F);
  moeWeights.gateUp.assign(16, 0.0F);
  moeWeights.down.assign(8, 0.0F);
  moeWeights.sharedGateProj.assign(4, 0.0F);
  moeWeights.sharedUpProj.assign(4, 0.0F);
  moeWeights.sharedDownProj.assign(4, 0.0F);
  moeWeights.sharedGate.assign(2, 0.0F);
  const auto moeForward = qwen4::qwen4MoeForward({1.0F, 2.0F}, 1, 2, 2, 2, 1,
                                                 moeWeights, 0, 2);
  BOOST_CHECK(moeForward == std::vector<float>({0.0F, 0.0F}));
  qwen4::MoeWeights splitWeights;
  splitWeights.router = {1, 0, 0, 0};
  splitWeights.gateUp = {1, 0, 0, 1, 1, 0, 0, 0};
  splitWeights.down = {1, 0, 1, 0};
  splitWeights.sharedGateProj.assign(4, 0.0F);
  splitWeights.sharedUpProj.assign(4, 0.0F);
  splitWeights.sharedDownProj.assign(4, 0.0F);
  splitWeights.sharedGate.assign(2, 0.0F);
  const auto fullMoe = qwen4::qwen4MoeForward({1.0F, 0.0F}, 1, 2, 2, 2, 1,
                                              splitWeights, 0, 2);
  const qwen4::MoeRouting splitRouting = qwen4::qwen4MoeRoute(
    {1.0F, 0.0F}, 1, 2, 2, 1, splitWeights.router);
  const auto part0 = qwen4::qwen4MoePartial({1.0F, 0.0F}, splitRouting, 1, 2, 2, 1,
                                             splitWeights.gateUp, splitWeights.down, 0, 1);
  const auto part1 = qwen4::qwen4MoePartial({1.0F, 0.0F}, splitRouting, 1, 2, 2, 1,
                                             splitWeights.gateUp, splitWeights.down, 1, 2);
  const auto splitMoe = qwen4::qwen4MoeSum({part0, part1}, 2);
  BOOST_CHECK_CLOSE(fullMoe.at(0), splitMoe.at(0), 0.0001);
  BOOST_CHECK_CLOSE(fullMoe.at(1), splitMoe.at(1), 0.0001);
  auto expertWeights = splitWeights;
  expertWeights.gateUp.insert(expertWeights.gateUp.end(), splitWeights.gateUp.begin(),
                              splitWeights.gateUp.end());
  expertWeights.down.insert(expertWeights.down.end(), splitWeights.down.begin(),
                            splitWeights.down.end());
  const auto fullExpert = qwen4::qwen4MoeForward(
    {1.0F, 0.0F}, 1, 2, 2, 2, 1, expertWeights, 0, 2);
  const auto expert0 = qwen4::qwen4MoeExpertPartial(
    {1.0F, 0.0F}, splitRouting, 1, 2, 2, 1, expertWeights.gateUp, expertWeights.down, 0, 1);
  const auto expert1 = qwen4::qwen4MoeExpertPartial(
    {1.0F, 0.0F}, splitRouting, 1, 2, 2, 1, expertWeights.gateUp, expertWeights.down, 1, 2);
  const auto expertSum = qwen4::qwen4MoeSum({expert0, expert1}, 2);
  BOOST_CHECK_CLOSE(fullExpert.at(0), expertSum.at(0), 0.0001);
  BOOST_CHECK_CLOSE(fullExpert.at(1), expertSum.at(1), 0.0001);
  const auto checkedSum = qwen4::qwen4MoeSumChecked(
    {expert0, expert1}, 2, {0, 1}, 1, 2, 3, 1, 2, 3);
  BOOST_CHECK_CLOSE(fullExpert.at(0), checkedSum.at(0), 0.0001);
  BOOST_CHECK_CLOSE(fullExpert.at(1), checkedSum.at(1), 0.0001);
  BOOST_CHECK_THROW(qwen4::qwen4MoeSumChecked(
    {expert0, expert1}, 2, {0, 0}, 1, 2, 3, 1, 2, 3), std::invalid_argument);
  BOOST_CHECK_THROW(qwen4::qwen4MoeSumChecked(
    {expert0, expert1}, 2, {0, 1}, 2, 2, 3, 1, 2, 3), std::invalid_argument);
  const auto toBf16 = [] (const std::vector<float>& values) {
    std::vector<std::uint16_t> bits;
    bits.reserve(values.size());
    for (const auto value : values) {
      std::uint32_t wide = 0;
      std::memcpy(&wide, &value, sizeof(wide));
      bits.push_back(static_cast<std::uint16_t>(((wide + 0x8000U) & 0xffff0000U) >> 16));
    }
    return bits;
  };
  const auto bfGateUp = toBf16(expertWeights.gateUp);
  const auto bfDown = toBf16(expertWeights.down);
  const auto bf0 = qwen4::qwen4MoeExpertPartialBf16(
    {1.0F, 0.0F}, splitRouting, 1, 2, 2, 1, bfGateUp, bfDown, 0, 1);
  const auto bf1 = qwen4::qwen4MoeExpertPartialBf16(
    {1.0F, 0.0F}, splitRouting, 1, 2, 2, 1, bfGateUp, bfDown, 1, 2);
  const auto bfSum = qwen4::qwen4MoeSum({bf0, bf1}, 2);
  BOOST_CHECK_CLOSE(fullExpert.at(0), bfSum.at(0), 0.0001);
  BOOST_CHECK_CLOSE(fullExpert.at(1), bfSum.at(1), 0.0001);
  const std::vector<std::uint16_t> local0Gate(bfGateUp.begin(), bfGateUp.begin() + 8);
  const std::vector<std::uint16_t> local1Gate(bfGateUp.begin() + 8, bfGateUp.end());
  const std::vector<std::uint16_t> local0Down(bfDown.begin(), bfDown.begin() + 4);
  const std::vector<std::uint16_t> local1Down(bfDown.begin() + 4, bfDown.end());
  const auto weightBytes = [] (const std::vector<std::uint16_t>& weights) {
    return ndn::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(weights.data()),
                                         weights.size() * sizeof(std::uint16_t));
  };
  std::array<std::int64_t, 1> rank0Executed{999}, rank1Executed{999};
  const auto local0 = qwen4::qwen4MoeExpertPartialBf16Local(
    {1.0F, 0.0F}, splitRouting, 1, 2, 2, 1, weightBytes(local0Gate), weightBytes(local0Down),
    1, 0, 0, 1, rank0Executed);
  const auto local1 = qwen4::qwen4MoeExpertPartialBf16Local(
    {1.0F, 0.0F}, splitRouting, 1, 2, 2, 1, weightBytes(local1Gate), weightBytes(local1Down),
    1, 1, 1, 2, rank1Executed);
  BOOST_CHECK_EQUAL(rank0Executed[0], 0);
  BOOST_CHECK_EQUAL(rank1Executed[0], -1);
  BOOST_CHECK_EXCEPTION(qwen4::qwen4MoeExpertPartialBf16Local(
    {1.0F, 0.0F}, splitRouting, 1, 2, 2, 1, weightBytes(local1Gate).first(15),
    weightBytes(local1Down), 1, 1, 1, 2), std::invalid_argument, [] (const auto& error) {
      return std::string(error.what()) == "QWEN4_MOE_EXPERT_PARTIAL_BF16_LOCAL";
    });
  const auto localSum = qwen4::qwen4MoeSum({local0, local1}, 2);
  BOOST_CHECK_CLOSE(fullExpert.at(0), localSum.at(0), 0.0001);
  BOOST_CHECK_CLOSE(fullExpert.at(1), localSum.at(1), 0.0001);
}

BOOST_AUTO_TEST_CASE(Qwen4QsaAppendUsesCachedKeysAndMasksFutureKeys)
{
  const std::vector<float> queries{1, 0, 0, 1};
  const std::vector<float> keys{1, 0, 1, 0, 0, 1, 0, 1, 0, -1, 0, -1};
  const std::vector<float> cos(keys.size(), 1);
  const std::vector<float> sin(keys.size(), 0);
  // Four cached keys in two blocks. Query 0 selects block 0 plus the incomplete tail.
  // Query 1 selects block 1 and excludes the now-complete third block.
  const auto selected = qwen4::qwen4QsaSelectRopeMask(
    queries, 1, 2, keys, 2, 6, {0, 0}, cos, sin, 2, 1);
  BOOST_CHECK((selected == std::vector<std::int64_t>{1, 1, 0, 0, 1, 0,
                                                    0, 0, 1, 1, 0, 0}));
  BOOST_CHECK_EXCEPTION(qwen4::qwen4QsaSelectRopeMask(
    queries, 1, 2, keys, 2, 1, {0, 0}, cos, sin, 2, 1), std::invalid_argument,
    [] (const auto& error) {
      return std::string(error.what()) == "QWEN4_QSA_SELECT_ROPE_MASK";
    });
}

BOOST_AUTO_TEST_CASE(ExternalBf16RowsRequireCastBeforeCpuMatMul)
{
  FilesFixture files;
  const std::array<std::uint16_t, 8> words{0x3f80, 0x4000, 0x4040, 0x4080,
                                           0x40a0, 0x40c0, 0x40e0, 0x4100};
  std::vector<std::uint8_t> raw;
  for (const auto word : words) {
    raw.push_back(static_cast<std::uint8_t>(word & 0xff));
    raw.push_back(static_cast<std::uint8_t>(word >> 8));
  }
  FilesFixture::write(files.root / "bf16.data", raw);

  const auto build = [&](bool matmul) {
    onnx::ModelProto source;
    source.set_ir_version(8);
    source.add_opset_import()->set_version(17);
    auto* graph = source.mutable_graph();
    graph->set_name("bf16-cpu-contract");
    auto* weight = graph->add_initializer();
    weight->set_name("weight");
    weight->set_data_type(onnx::TensorProto::BFLOAT16);
    weight->set_data_location(onnx::TensorProto::EXTERNAL);
    weight->add_dims(2); weight->add_dims(4);
    for (const auto& pair : std::vector<std::pair<std::string, std::string>>{
           {"location", "bf16.data"}, {"offset", "0"}, {"length", "16"}}) {
      auto* field = weight->add_external_data();
      field->set_key(pair.first); field->set_value(pair.second);
    }
    auto output = [&](onnx::ValueInfoProto* value, const char* name) {
      value->set_name(name);
      auto* type = value->mutable_type()->mutable_tensor_type();
      type->set_elem_type(onnx::TensorProto::FLOAT);
      type->mutable_shape()->add_dim()->set_dim_value(1);
      type->mutable_shape()->add_dim()->set_dim_value(4);
    };
    if (!matmul) {
      auto* index = graph->add_input();
      index->set_name("index");
      auto* indexType = index->mutable_type()->mutable_tensor_type();
      indexType->set_elem_type(onnx::TensorProto::INT64);
      indexType->mutable_shape()->add_dim()->set_dim_value(1);
      auto* gather = graph->add_node();
      gather->set_op_type("Gather"); gather->add_input("weight"); gather->add_input("index");
      gather->add_output("row");
      auto* axis = gather->add_attribute();
      axis->set_name("axis"); axis->set_type(onnx::AttributeProto::INT); axis->set_i(0);
      auto* cast = graph->add_node();
      cast->set_op_type("Cast"); cast->add_input("row"); cast->add_output("float-row");
      auto* to = cast->add_attribute();
      to->set_name("to"); to->set_type(onnx::AttributeProto::INT);
      to->set_i(onnx::TensorProto::FLOAT);
      auto* out = graph->add_output(); output(out, "float-row");
    }
    else {
      auto* input = graph->add_input();
      input->set_name("x");
      auto* inputType = input->mutable_type()->mutable_tensor_type();
      inputType->set_elem_type(onnx::TensorProto::BFLOAT16);
      inputType->mutable_shape()->add_dim()->set_dim_value(1);
      inputType->mutable_shape()->add_dim()->set_dim_value(2);
      auto* matmulNode = graph->add_node();
      matmulNode->set_op_type("MatMul"); matmulNode->add_input("x");
      matmulNode->add_input("weight"); matmulNode->add_output("y");
      auto* out = graph->add_output();
      out->set_name("y");
      auto* type = out->mutable_type()->mutable_tensor_type();
      type->set_elem_type(onnx::TensorProto::BFLOAT16);
      type->mutable_shape()->add_dim()->set_dim_value(1);
      type->mutable_shape()->add_dim()->set_dim_value(4);
    }
    writeModel(files.root / (matmul ? "bf16-matmul.onnx" : "bf16-gather.onnx"), source);
  };

  build(false);
  Ort::Env environment(ORT_LOGGING_LEVEL_FATAL, "bf16-gather");
  Ort::SessionOptions options;
  options.SetIntraOpNumThreads(1);
  Ort::Session session(environment, (files.root / "bf16-gather.onnx").string().c_str(), options);
  auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  std::array<std::int64_t, 1> indexValue{1}, indexShape{1};
  auto index = Ort::Value::CreateTensor<std::int64_t>(memory, indexValue.data(), 1,
                                                      indexShape.data(), 1);
  const char* inputs[] = {"index"}; const char* outputs[] = {"float-row"};
  auto result = session.Run(Ort::RunOptions{nullptr}, inputs, &index, 1, outputs, 1);
  const auto* values = result.at(0).GetTensorData<float>();
  BOOST_CHECK_EQUAL(values[0], 5.0F); BOOST_CHECK_EQUAL(values[1], 6.0F);
  BOOST_CHECK_EQUAL(values[2], 7.0F); BOOST_CHECK_EQUAL(values[3], 8.0F);

  build(true);
  bool rejected = false;
  try {
    Ort::Session matmulSession(environment, (files.root / "bf16-matmul.onnx").string().c_str(),
                               options);
    std::array<Ort::BFloat16_t, 2> data{Ort::BFloat16_t(1.0F), Ort::BFloat16_t(2.0F)};
    std::array<std::int64_t, 2> shape{1, 2};
    auto input = Ort::Value::CreateTensor<Ort::BFloat16_t>(memory, data.data(), data.size(),
                                                           shape.data(), shape.size());
    const char* matmulInputs[] = {"x"}; const char* matmulOutputs[] = {"y"};
    matmulSession.Run(Ort::RunOptions{nullptr}, matmulInputs, &input, 1, matmulOutputs, 1);
  }
  catch (const Ort::Exception& error) {
    rejected = std::string(error.what()).find("MatMul") != std::string::npos;
  }
  BOOST_CHECK(rejected);
}
#endif

BOOST_AUTO_TEST_CASE(FloatingScalarCollectorReadsExactSmallExternalRangesAndSkipsNonScalars)
{
  FilesFixture files;
  auto source = integerLiteralModel();
  const std::array<std::array<int, 3>, 3> ranges{{{1, 2, 4}, {10, 6, 2}, {16, 8, 2}}};
  for (const auto& range : ranges) {
    auto* scalar = source.mutable_graph()->add_initializer();
    scalar->set_name("external-float-" + std::to_string(range[0]));
    scalar->set_data_type(range[0]); scalar->set_data_location(onnx::TensorProto::EXTERNAL);
    for (const auto& pair : std::vector<std::pair<std::string, std::string>>{
           {"location", "weights/scalar.bin"}, {"offset", std::to_string(range[1])},
           {"length", std::to_string(range[2])}}) {
      auto* field = scalar->add_external_data();
      field->set_key(pair.first); field->set_value(pair.second);
    }
  }
  const std::vector<std::uint8_t> bytes{42, 42, 0, 0, 128, 255, 0, 128, 128, 63, 17};
  FilesFixture::write(files.root / "weights/scalar.bin", bytes);
  for (const auto count : {0, 2}) {
    auto* tensor = source.mutable_graph()->add_initializer();
    tensor->set_name("not-scalar-" + std::to_string(count));
    tensor->set_data_type(onnx::TensorProto::FLOAT); tensor->add_dims(count);
    for (int index = 0; index < count; ++index) tensor->add_float_data(1.0F);
  }
  writeModel(files.root / "model.onnx", source);
  const auto model = inspectAutomaticOnnxModel({files.root / "model.onnx"}, control());
  BOOST_REQUIRE_EQUAL(model.contract.floatingLiterals.size(), 3U);
  BOOST_CHECK(model.contract.floatingLiterals.at("graph/external-float-1") ==
              std::vector<std::uint8_t>({0, 0, 128, 255}));
  BOOST_CHECK(model.contract.floatingLiterals.at("graph/external-float-10") ==
              std::vector<std::uint8_t>({0, 128}));
  BOOST_CHECK(model.contract.floatingLiterals.at("graph/external-float-16") ==
              std::vector<std::uint8_t>({128, 63}));
  std::ifstream input(files.root / "weights/scalar.bin", std::ios::binary);
  const std::vector<std::uint8_t> after{std::istreambuf_iterator<char>(input),
                                       std::istreambuf_iterator<char>()};
  BOOST_CHECK(after == bytes);
}

BOOST_AUTO_TEST_CASE(FloatingExternalScalarsRejectRangesBudgetAndCancellation)
{
  FilesFixture files;
  auto source = integerLiteralModel();
  auto* scalar = source.mutable_graph()->add_initializer();
  scalar->set_name("guarded-float"); scalar->set_data_type(onnx::TensorProto::FLOAT);
  scalar->set_data_location(onnx::TensorProto::EXTERNAL);
  for (const auto& pair : std::vector<std::pair<std::string, std::string>>{
         {"location", "weights/scalar.bin"}, {"offset", "0"}, {"length", "4"}}) {
    auto* field = scalar->add_external_data(); field->set_key(pair.first); field->set_value(pair.second);
  }
  FilesFixture::write(files.root / "weights/scalar.bin", {0, 0, 128, 63});
  const auto path = files.root / "model.onnx";
  for (const auto length : {3, 5}) {
    scalar->mutable_external_data(2)->set_value(std::to_string(length));
    writeModel(path, source);
    BOOST_CHECK_THROW(inspectAutomaticOnnxModel({path}, control()), std::exception);
  }
  scalar->mutable_external_data(2)->set_value("4"); writeModel(path, source);
  std::size_t calls = 0;
  auto observed = control(); observed.requireActive = [&] { ++calls; };
  const auto valid = inspectAutomaticOnnxModel({path}, observed);
  BOOST_REQUIRE_EQUAL(valid.contract.floatingLiterals.size(), 1U);
  BOOST_REQUIRE_GT(calls, 2U);
  for (const auto stop : {std::size_t{1}, calls / 2, calls}) {
    auto cancelled = control(); std::size_t seen = 0;
    cancelled.requireActive = [&] {
      if (++seen == stop) throw std::runtime_error("scalar inspection cancelled");
    };
    BOOST_CHECK_EXCEPTION(inspectAutomaticOnnxModel({path}, cancelled), std::runtime_error,
      [] (const auto& error) {
        return std::string(error.what()) == "scalar inspection cancelled";
      });
  }
  auto manyScalars = integerLiteralModel();
  for (unsigned index = 0; index < 2000; ++index) {
    auto* value = manyScalars.mutable_graph()->add_initializer();
    value->set_name("budget-" + std::to_string(index));
    value->set_data_type(onnx::TensorProto::FLOAT); value->add_float_data(1.0F);
  }
  writeModel(path, manyScalars);
  auto bounded = control(); bounded.maxAssembledBytes = 128U << 10;
  BOOST_CHECK_EXCEPTION(inspectAutomaticOnnxModel({path}, bounded), std::runtime_error,
    [] (const auto& error) {
      return std::string(error.what()) == "DI_NATIVE_ONNX_AUTOMATIC_FACTS_LIMIT";
    });
}

BOOST_AUTO_TEST_CASE(InstalledSourceProbeUsesTheCurrentFloatingContractAbi)
{
  const auto executable = std::filesystem::read_symlink("/proc/self/exe");
  const auto probe = executable.parent_path() / "automatic-source-probe";
  BOOST_REQUIRE_MESSAGE(probe.is_absolute() && std::filesystem::is_regular_file(probe) &&
                        ::access(probe.c_str(), X_OK) == 0,
                        "required ONNX source probe missing: " << probe.string());

  FilesFixture files;
  auto source = integerLiteralModel();
  auto* scalar = source.mutable_graph()->add_initializer();
  scalar->set_name("probe-scalar"); scalar->set_data_type(onnx::TensorProto::FLOAT);
  scalar->add_float_data(2.0F);
  addShapeFill(source, "probe-shape-fill", onnx::TensorProto::INT64, 1);
  const auto path = files.root / "model.onnx"; writeModel(path, source);
  const auto expected = inspectAutomaticOnnxModel({path}, control());
  const auto output = files.root / "installed-source-probe.log";
  // The maintained synchronous launcher owns/drains the child; timeout bounds
  // this actual installed ABI consumer without a shell or another protocol.
  const auto status = boost::process::system("/usr/bin/timeout",
    boost::process::args(std::vector<std::string>{"--signal=TERM", "--kill-after=5", "15",
      probe.string(), "--inspect", path.string()}),
    (boost::process::std_out & boost::process::std_err) > output.string());
  BOOST_REQUIRE_EQUAL(status, 0);
  BOOST_REQUIRE_LE(std::filesystem::file_size(output), 1U << 20);
  std::ifstream input(output);
  std::string line;
  const std::string prefix = "ONNX_SOURCE_FACTS_PASS ";
  bool found = false;
  while (std::getline(input, line)) {
    if (line.compare(0, prefix.size(), prefix) == 0) { found = true; break; }
  }
  BOOST_REQUIRE(found);
  const auto facts = nativeParseJson(line.substr(prefix.size())).at("facts");
  BOOST_CHECK_EQUAL(facts.at("contractSchema").get<std::string>(),
                    "ndnsf-di-automatic-onnx-contract-v3");
  BOOST_CHECK(facts.at("floatingLiterals").at("graph/probe-scalar") ==
              NativeJson::array({0, 0, 0, 64}));
  BOOST_CHECK_EQUAL(facts.at("contractDigest").get<std::string>(),
                    expected.contract.digest(control()));
}

BOOST_AUTO_TEST_CASE(ConstantOfShapePreservesTypedAndRawFillFactsAndIdentity)
{
  FilesFixture files;
  auto source = integerLiteralModel();
  struct Fill
  {
    int type;
    std::int64_t value;
    std::string raw;
    std::string key;
  };
  const std::vector<Fill> fills{
    {6, std::numeric_limits<std::int32_t>::min(), std::string(3, '\0') + static_cast<char>(0x80),
      "tensor.value.int32"},
    {6, std::numeric_limits<std::int32_t>::max(), std::string(3, static_cast<char>(0xff)) + static_cast<char>(0x7f),
      "tensor.value.int32"},
    {7, std::numeric_limits<std::int64_t>::min(), std::string(7, '\0') + static_cast<char>(0x80),
      "tensor.value.int64"},
    {7, std::numeric_limits<std::int64_t>::max(), std::string(7, static_cast<char>(0xff)) + static_cast<char>(0x7f),
      "tensor.value.int64"},
    {9, 0, std::string(1, '\0'), "tensor.value.bool"},
    {9, 1, std::string(1, '\1'), "tensor.value.bool"}};
  for (std::size_t i = 0; i < fills.size(); ++i) {
    const auto& fill = fills[i];
    for (const auto raw : {false, true})
      addShapeFill(source, "opaque,fill=" + std::to_string(i) + (raw ? "raw" : "typed"),
                   fill.type, fill.value, raw ? fill.raw : std::string{});
  }
  const auto path = files.root / "model.onnx"; writeModel(path, source);
  const auto model = inspectAutomaticOnnxModel({path}, control());
  std::size_t count = 0;
  for (const auto& op : model.contract.operators) {
    if (op.opType != "ConstantOfShape") continue;
    const auto& expected = fills.at(count++ / 2);
    BOOST_CHECK(op.integerListAttributes.at(expected.key) ==
                std::vector<std::int64_t>{expected.value});
    BOOST_CHECK_EQUAL(op.integerListAttributes.size(), 1);
  }
  BOOST_CHECK_EQUAL(count, 12);
  const auto encoded = model.contract.canonicalJson(control());
  const auto restored = AutomaticOnnxContract::fromCanonicalJson(encoded, control());
  BOOST_CHECK_EQUAL(restored.canonicalJson(control()), encoded);
  auto changed = model.contract;
  for (auto& op : changed.operators) {
    if (op.integerListAttributes.count("tensor.value.bool")) {
      op.integerListAttributes["tensor.value.bool"][0] ^= 1;
      break;
    }
  }
  BOOST_CHECK_NE(changed.factsJson(), model.contract.factsJson());
  changed.factsDigest = nativePlanningDigest(changed.factsJson());
  BOOST_CHECK_NE(changed.digest(control()), model.contract.digest(control()));
}

BOOST_AUTO_TEST_CASE(ConstantOfShapeDefaultFloatAndOtherRanksSupplyNoIntegerFill)
{
  for (int mode = 0; mode < 5; ++mode) {
    FilesFixture files;
    auto source = integerLiteralModel();
    auto* node = addShapeFill(source, "omitted-" + std::to_string(mode),
      mode == 0 ? onnx::TensorProto::FLOAT : onnx::TensorProto::INT64, 1);
    if (mode == 1) node->clear_attribute();
    if (mode == 2) node->mutable_attribute(0)->mutable_t()->clear_dims();
    if (mode == 3) node->mutable_attribute(0)->mutable_t()->add_dims(1);
    if (mode == 4) {
      auto* tensor = node->mutable_attribute(0)->mutable_t();
      tensor->set_dims(0, 2); tensor->add_int64_data(1);
    }
    const auto path = files.root / "model.onnx"; writeModel(path, source);
    if (mode == 2 || mode == 3) {
      // The installed ONNX schema rejects a non-vector attribute before the
      // automatic collector. Preserve that earlier source failure boundary.
      BOOST_CHECK_EXCEPTION(inspectAutomaticOnnxModel({path}, control()), std::exception,
        [](const auto& error) {
          return std::string(error.what()).find("one-dim tensor") != std::string::npos;
        });
    }
    else {
      const auto model = inspectAutomaticOnnxModel({path}, control());
      for (const auto& op : model.contract.operators)
        if (op.opType == "ConstantOfShape") BOOST_CHECK(op.integerListAttributes.empty());
    }
  }
}

BOOST_AUTO_TEST_CASE(ConstantOfShapeCannotUseReferencedShadowedOrSpoofedAttributes)
{
  for (int mode = 0; mode < 6; ++mode) {
    FilesFixture files;
    auto source = integerLiteralModel();
    auto* node = addShapeFill(source, "untrusted-fill", onnx::TensorProto::INT64, 1);
    if (mode == 0) node->mutable_attribute(0)->set_ref_attr_name("unresolved-fill");
    if (mode == 1) {
      auto* fn = source.add_functions(); fn->set_name("ConstantOfShape");
      fn->add_input("arg"); fn->add_output("result"); fn->add_attribute("value");
      fn->add_opset_import()->set_version(13);
      auto* body = fn->add_node(); body->set_op_type("Identity");
      body->add_input("arg"); body->add_output("result");
    }
    if (mode == 2) node->set_overload("opaque");
    if (mode >= 3) {
      auto* spoof = node->add_attribute(); spoof->set_name("tensor.value.int64");
      spoof->set_type(onnx::AttributeProto::INTS); spoof->add_ints(1);
      if (mode == 4) { spoof->set_type(onnx::AttributeProto::INT); spoof->set_i(1); }
      if (mode == 5) spoof->set_ref_attr_name("reserved-reference");
    }
    const auto path = files.root / "model.onnx"; writeModel(path, source);
    if (mode >= 3) {
      BOOST_CHECK_THROW(inspectAutomaticOnnxModel({path}, control()), std::exception);
    }
    else {
      const auto model = inspectAutomaticOnnxModel({path}, control());
      for (const auto& op : model.contract.operators)
        if (op.opType == "ConstantOfShape") BOOST_CHECK(op.integerListAttributes.empty());
    }
  }
}

BOOST_AUTO_TEST_CASE(ConstantOfShapeRejectsNonBooleanOrMissingFillBytes)
{
  for (int mode = 0; mode < 4; ++mode) {
    FilesFixture files;
    auto source = integerLiteralModel();
    auto* node = addShapeFill(source, "invalid-fill", onnx::TensorProto::BOOL,
      mode == 0 ? 2 : mode == 1 ? -1 : 1, mode == 2 ? std::string(1, '\2') : std::string{});
    if (mode == 3) node->mutable_attribute(0)->mutable_t()->clear_int32_data();
    const auto path = files.root / "model.onnx"; writeModel(path, source);
    BOOST_CHECK_THROW(inspectAutomaticOnnxModel({path}, control()), std::exception);
  }
}

BOOST_AUTO_TEST_CASE(ControlledCudaWorkspaceSwitchHasOneCacheSpelling)
{
  for (const auto* value : {"1", "true", "TRUE", "yes", "On"}) {
    BOOST_CHECK_EQUAL(normalizeCudaWorkspaceSwitch(value), "1");
  }
  for (const auto* value : {"0", "false", "FALSE", "no", "off"}) {
    BOOST_CHECK_EQUAL(normalizeCudaWorkspaceSwitch(value), "0");
  }
  BOOST_CHECK_EQUAL(normalizeCudaWorkspaceSwitch("custom"), "custom");
}
BOOST_AUTO_TEST_CASE(CudaSwitchesSplitTheResidentSessionIdentity)
{
  NativeModelRunnerSpec spec;
  spec.role = "encoder";
  spec.kind = "onnx-model";
  spec.backend = "onnxruntime-cuda";
  const std::string digest = "sha256:" + std::string(64, 'a');
  for (const auto* key : {"assembledModelDigest", "graphDigest",
                          "canonicalInitializerDigest", "recipeDigest", "backendAbi"}) {
    spec.metadata[key] = digest;
  }
  OnnxRuntimeProviderSelection selection;
  selection.selectedProvider = "cuda";
  selection.deviceId = "0";
  const auto base = nativeSessionIdentity(spec, selection);
  BOOST_REQUIRE(!base.empty());
  spec.metadata["cudnnConvUseMaxWorkspace"] = "0";
  const auto zero = nativeSessionIdentity(spec, selection);
  BOOST_CHECK(zero != base);
  spec.metadata["cudnnConvUseMaxWorkspace"] = "true";
  const auto enabled = nativeSessionIdentity(spec, selection);
  spec.metadata["cudnn_conv_use_max_workspace"] = "1";
  BOOST_CHECK_EQUAL(nativeSessionIdentity(spec, selection), enabled);
  spec.metadata.erase("cudnnConvUseMaxWorkspace");
  spec.metadata.erase("cudnn_conv_use_max_workspace");
  spec.metadata["arenaExtendStrategy"] = "kSameAsRequested";
  BOOST_CHECK(nativeSessionIdentity(spec, selection) != base);
}

BOOST_AUTO_TEST_CASE(ProtectedSessionIdentityBindsCudaOptionsAndCustomOps)
{
  NativeModelRunnerSpec spec;
  spec.metadata["protectedResidentIdentity"] = "protected-model";
  OnnxRuntimeProviderSelection selection;
  selection.selectedProvider = "cuda";
  BOOST_CHECK_EQUAL(nativeSessionIdentity(spec, selection), "protected-model");

  for (const bool withIo : {false, true}) {
    if (withIo) spec.metadata["automaticIoContract"] = "{}";
    const auto base = nativeSessionIdentity(spec, selection);
    spec.metadata["cudnnConvUseMaxWorkspace"] = "0";
    const auto explicitZero = nativeSessionIdentity(spec, selection);
    BOOST_CHECK_NE(explicitZero, base);

    spec.customOpsLibraryPath = "/opt/ndnsf/lib/deepseek-custom-ops.so";
    spec.customOpsLibraryDigest = "first-digest";
    spec.requiredCustomOpDomains = {"ndnsf.deepseek"};
    spec.requiredCustomOpTypes = {"Gemm", "Reduce"};
    const auto withLibrary = nativeSessionIdentity(spec, selection);
    BOOST_CHECK_NE(withLibrary, explicitZero);
    spec.customOpsLibraryDigest = "replacement-digest";
    BOOST_CHECK_NE(nativeSessionIdentity(spec, selection), withLibrary);
    spec.customOpsLibraryDigest = "first-digest";
    spec.requiredCustomOpDomains = {"ndnsf.deepseek", "Gemm"};
    spec.requiredCustomOpTypes = {"Reduce"};
    BOOST_CHECK_NE(nativeSessionIdentity(spec, selection), withLibrary);

    spec.metadata.erase("cudnnConvUseMaxWorkspace");
    spec.customOpsLibraryPath.clear();
    spec.customOpsLibraryDigest.clear();
    spec.requiredCustomOpDomains.clear();
    spec.requiredCustomOpTypes.clear();
  }
}
BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di::tests
