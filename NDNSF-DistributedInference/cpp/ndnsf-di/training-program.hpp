#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PROGRAM_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PROGRAM_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace ndnsf::di {

struct NativeInspectedModel;

/** Canonical name of the training graph feature, label and valid-row inputs. */
inline constexpr char TRAINING_FEATURES_INPUT[] = "X";
inline constexpr char TRAINING_LABELS_INPUT[] = "Y";
inline constexpr char TRAINING_MASK_INPUT[] = "mask";

/** One fixed-shape FP32 training graph input. */
struct TrainingInputPort
{
  std::string name;
  std::string dtype = "float32";
  std::vector<std::int64_t> shape;

  void validate() const;
};

/** One trainable parameter and its gradient output in the training graph. */
struct TrainingParameterPort
{
  /** Graph input name carrying the current parameter values. */
  std::string name;
  /** Graph output name carrying the summed gradient for this parameter. */
  std::string gradientOutput;
  std::string dtype = "float32";
  std::vector<std::int64_t> shape;
  /** Stable offset in the flattened parameter vector. */
  std::uint64_t offset = 0;
  /** Optional LoRA frozen-layer and factor metadata.  `loraFactor` is "A"
   * (shape [rank, in]) or "B" (shape [out, rank]) and names the pair inside
   * `loraLayer`; a full-parameter port leaves all four fields empty/zero. */
  std::string frozenLayer;
  std::string loraLayer;
  std::string loraFactor;
  std::uint64_t loraRank = 0;
  double loraAlpha = 0.0;

  void validate() const;
};

/** Frozen port map shared by preparation and Provider-side training. */
struct TrainingLayout
{
  /** X, Y and mask graph inputs in canonical order. */
  std::vector<TrainingInputPort> inputs;
  /** Scalar FP32 loss output. */
  std::string lossOutput = "lossSum";
  /** Trainable parameters in stable order. */
  std::vector<TrainingParameterPort> parameters;
  /** All training graph outputs in a stable independent order. */
  std::vector<std::string> outputNames;
  /** Prediction graph non-parameter inputs with fixed shapes. */
  std::vector<TrainingInputPort> predictionInputs;
  /** Prediction graph outputs. */
  std::vector<std::string> predictionOutputNames = {"logits"};
  /** Names of frozen base initializers that both graphs must share.  Empty for
   * a full-parameter program; LoRA programs name their frozen layer weights. */
  std::vector<std::string> frozenInitializers;
  /** Maximum rows the fixed-shape graph accepts. */
  std::uint64_t sampleCapacity = 0;

  void validate() const;
  /** Total trainable scalar count, accumulated from parameter shapes. */
  std::uint64_t parameterCount() const;
  const TrainingInputPort& input(const std::string& name) const;
};

/** Immutable material binding carried by one prepared training package. */
struct TrainingPreparedBinding
{
  std::string programDigest;
  std::string layoutDigest;
  std::string initializerDigest;
  std::string frozenBaseDigest;
  std::string trainingModelKey;
  std::string trainingSourceDigest;
  std::string trainingGraphDigest;
  std::string predictionModelKey;
  std::string predictionSourceDigest;
  std::string predictionGraphDigest;
  std::vector<std::string> inputPorts;
  std::vector<std::string> outputPorts;
  std::vector<std::string> predictionInputPorts;
  std::vector<std::string> predictionOutputPorts;
  /** Initial trainable parameter values in parameter order. */
  std::vector<std::vector<float>> initialValues;
  /** Frozen initializer names declared by the training layout. */
  std::vector<std::string> frozenInitializers;
  /** Canonical program encoding. A training request delivers this material to
   *  the Provider, which reconstructs the program and re-verifies every digest
   *  against the sealed role binding before reading a sample. */
  std::string programCanonicalJson;
};

/** Reject any registration catalog that is not the maintained ONNX_SOURCE
 * FULL route; training never runs through AUTOMATIC generation catalogs. */
void validateTrainingSourceCatalogJson(const std::string& catalogJson);

/** Immutable training program binding two registered source model keys. */
class TrainingProgram
{
public:
  TrainingProgram() = default;
  TrainingProgram(std::string trainingModelKey, std::string predictionModelKey,
                  TrainingLayout layout, std::vector<std::vector<float>> initialValues = {},
                  std::string frozenBaseDigest = {});

  static TrainingProgram fromCanonicalJson(const std::string& json);
  std::string canonicalJson() const;
  std::string digest() const;

  const std::string& trainingModelKey() const noexcept { return m_trainingModelKey; }
  const std::string& predictionModelKey() const noexcept { return m_predictionModelKey; }
  const TrainingLayout& layout() const noexcept { return m_layout; }
  /** Digest of the immutable initial trainable values bound by this program. */
  const std::string& initializerDigest() const noexcept { return m_initializerDigest; }
  /** Pinned or computed normalized ONNX frozen-base digest. */
  const std::string& frozenBaseDigest() const noexcept { return m_frozenBaseDigest; }
  const std::vector<std::vector<float>>& initialValues() const noexcept { return m_initialValues; }
  /** Layout digest excluding graph/material identities. */
  std::string layoutDigest() const;

  /** Validate the training graph ports and, when given, the prediction graph. */
  void validate(const NativeInspectedModel& trainingModel,
                const NativeInspectedModel* predictionModel = nullptr) const;
  /** Validate the training and paired prediction source ONNX protos directly,
   * including inline frozen initializer values, absence of training_info, the
   * trainable-as-frozen conflict, finite initial values and the shared frozen
   * base and parameter ports of the prediction graph.  The paired prediction
   * graph is required.  Returns the computed frozen-base digest over the
   * declared frozen initializers. */
  std::string validateSource(const std::vector<std::uint8_t>& trainingModelBytes,
                             const std::vector<std::uint8_t>* predictionModelBytes) const;

private:
  std::string m_trainingModelKey;
  std::string m_predictionModelKey;
  TrainingLayout m_layout;
  std::vector<std::vector<float>> m_initialValues;
  std::string m_initializerDigest;
  std::string m_frozenBaseDigest;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PROGRAM_HPP
