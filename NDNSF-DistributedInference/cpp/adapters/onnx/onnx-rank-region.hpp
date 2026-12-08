#ifndef NDNSF_DISTRIBUTED_INFERENCE_ONNX_RANK_REGION_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_ONNX_RANK_REGION_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"

#include <onnx/onnx_pb.h>

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace ndnsf::di {

/** One step-local input or output slot named by its producing/consuming step. */
using OnnxRankSlot = std::pair<std::string, std::string>;

/** Flat executable ONNX graph for one rank's ordered step template.
 *
 * `exchangeSteps` is the order in which the `ndnsf.di` TensorExchange kernels
 * must run. `stateSuccessors` preserves the declared physical state input and
 * successor output names; it carries no state initialization or update policy.
 */
struct OnnxRankRegion
{
  onnx::ModelProto model;
  std::vector<std::string> exchangeSteps;
  std::map<std::string, std::string> stateSuccessors;
};

/**
 * Compose one rank's CALL subgraphs and SUM exchanges into a flat model.
 *
 * `entries` is keyed by artifact entry id. Internal values are bound by
 * `producerStepId`/`producerSlotId`. A slot produced outside the interval needs
 * an explicit graph port in `inputPorts`. SUM peers remain runtime dependencies.
 * `outputPorts` names requested graph outputs.
 *
 * The loader returns the fragment graph for one contract. External initializer
 * payloads are never read or copied: locations, offsets and lengths survive in
 * the merged graph, and the caller must place the result beside every fragment
 * in the same rank directory.
 *
 * Throws `std::invalid_argument` for an unsupported graph shape, a missing or
 * ambiguous binding, a value/name collision, or an incompatible SUM dtype or
 * shape. It does not perform health, authorization, transport or state policy.
 */
OnnxRankRegion
compileOnnxRankRegion(
  const std::vector<NativeExecutionStepSpec>& orderedSteps,
  const std::map<std::string, NativeSubgraphEntryContract>& entries,
  const std::map<OnnxRankSlot, std::string>& inputPorts,
  const std::map<OnnxRankSlot, std::string>& outputPorts,
  const std::function<onnx::ModelProto(const NativeSubgraphEntryContract&)>& loadEntry);

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_ONNX_RANK_REGION_HPP
