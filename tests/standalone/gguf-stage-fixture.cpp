#include "tests/fixtures/spec273/gguf-fixture.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"

#include <iostream>

int
main(int argc, char** argv)
{
  using namespace ndnsf::di;
  using namespace ndnsf::test::deepseek;
  using Path = std::filesystem::path;

  if (argc != 2) {
    std::cerr << "usage: gguf-stage-fixture NEW_DIRECTORY\n";
    return 2;
  }
  try {
    const Path root = argv[1];
    if (!std::filesystem::create_directory(root))
      throw std::runtime_error("fixture output directory already exists");
    writeGgufStageFixture(root / "metadata.gguf", root / "weights.gguf", root / "output.gguf");

    constexpr std::int64_t PROMPT = 2;
    NamedTensor input{"input_ids", TensorElementType::Int64, {1, 1},
                      std::vector<std::uint8_t>(sizeof(PROMPT))};
    std::memcpy(input.payload.data(), &PROMPT, sizeof(PROMPT));
    writeFile(root / "input.bundle", encodeTensorBundle({std::move(input)}));

    const auto logits = ggufStageFixtureLogits();
    const auto json = nativeCanonicalJson(NativeJson{
      {"promptTokenIds", {PROMPT}},
      {"tokenIds", {0, 0, 0}},
      {"eosTokenIds", {1}},
      {"logitsByEpoch", {{logits[6], logits[7], logits[8]},
                         {logits[0], logits[1], logits[2]},
                         {logits[0], logits[1], logits[2]}}}});
    writeFile(root / "oracle.json", {json.begin(), json.end()});
    return 0;
  }
  catch (const std::exception& error) {
    std::cerr << "gguf-stage-fixture: " << error.what() << '\n';
    return 1;
  }
}
