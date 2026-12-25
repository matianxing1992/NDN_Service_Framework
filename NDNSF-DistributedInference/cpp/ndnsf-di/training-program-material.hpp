#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PROGRAM_MATERIAL_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PROGRAM_MATERIAL_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-program.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training.hpp"

#include <string>

namespace ndnsf::di {

/** Canonical schema of the encoded training program material a training
 *  request delivers to the Provider. */
inline constexpr char TRAINING_PROGRAM_MATERIAL_SCHEMA_V1[] =
  "ndnsf-di-training-program-material-v1";

/**
 * Encode the complete program material one training request must deliver.
 *
 * The material carries everything a Provider needs to reconstruct the
 * `TrainingProgram` the sealed plan commits to: the training and prediction
 * model keys, the full `TrainingLayout` (inputs, parameters with their offsets
 * and LoRA metadata, loss output, output names, prediction inputs and outputs,
 * frozen initializers and sample capacity), the immutable initial parameter
 * values and the frozen-base digest. It is protected request input and must
 * never appear in a discovery projection or an ACK.
 *
 * @throws std::invalid_argument when the layout fails `TrainingLayout::validate()`,
 *         a model key is empty, an initial value is non-finite or wrongly
 *         shaped, or the value table does not match the layout's parameters.
 */
std::string
encodeTrainingProgramMaterial(const TrainingProgram& program);

/**
 * Decode one encoded program material and verify its own sealed digests.
 *
 * The fixed key cover, the canonical encoding and every digest inside the
 * material are checked before a program is returned.
 *
 * @throws std::invalid_argument on any schema, cover, canonicality, layout,
 *         value or digest mismatch.
 */
TrainingProgram
decodeTrainingProgramMaterial(const std::string& material);

/**
 * Reconstruct the program of one admitted training role from the delivered
 * material and verify it against the sealed role binding before the program is
 * used. Any program, layout, initializer or frozen-base mismatch throws
 * std::invalid_argument.
 */
TrainingProgram
reconstructTrainingProgram(const std::string& material,
                           const NativeTrainingRoleBindingV1& binding);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_PROGRAM_MATERIAL_HPP
