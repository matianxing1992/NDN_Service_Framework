#ifndef NDNSF_DI_QWEN_INIT_EMBEDDING_HPP
#define NDNSF_DI_QWEN_INIT_EMBEDDING_HPP

#include <onnx/onnx_pb.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ndnsf::di::qwen {

/** Find the embedding Gather an INIT graph may drop while staying closed.
 *
 * The candidate must be an axis-0 Gather in the standard ONNX domain whose
 * data input is an embedding-table initializer.  Its token input is supplied
 * by the graph rather than by another INIT node, its only output is not a
 * model output, and no remaining INIT node consumes that output.  At least one
 * other INIT node must remain after the Gather is removed.
 *
 * A reconstructed metadata graph may keep only the initializer name, and may
 * repeat the embedding initializer after the Gather's first two inputs.
 * Returns the candidate's graph node index, or std::nullopt when no candidate
 * exists or the candidates are ambiguous.
 */
inline std::optional<std::uint64_t>
findQwenInitEmbeddingGather(const onnx::GraphProto& graph,
                            const std::vector<std::uint64_t>& initNodes)
{
  if (initNodes.size() < 2) return std::nullopt;

  for (std::size_t i = 0; i < initNodes.size(); ++i) {
    if (initNodes[i] >= static_cast<std::uint64_t>(graph.node_size()))
      return std::nullopt;
    for (std::size_t j = 0; j < i; ++j) {
      if (initNodes[j] == initNodes[i]) return std::nullopt;
    }
  }

  const auto hasEmbeddingSuffix = [] (const std::string& name) {
    static const std::string suffix = "embed_tokens.weight";
    return name.size() >= suffix.size() &&
           name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
  };
  const auto isGraphInput = [&graph] (const std::string& name) {
    if (name.empty()) return false;
    return std::any_of(graph.input().begin(), graph.input().end(),
      [&name] (const auto& input) { return input.name() == name; });
  };
  const auto isInitOutput = [&graph, &initNodes] (const std::string& name) {
    if (name.empty()) return false;
    for (const auto index : initNodes) {
      const auto& node = graph.node(static_cast<int>(index));
      if (std::any_of(node.output().begin(), node.output().end(),
                      [&name] (const auto& output) { return output == name; }))
        return true;
    }
    return false;
  };
  const auto isModelOutput = [&graph] (const std::string& name) {
    if (name.empty()) return false;
    return std::any_of(graph.output().begin(), graph.output().end(),
      [&name] (const auto& output) { return output.name() == name; });
  };
  const auto isEmbeddingInitializer = [&graph, &hasEmbeddingSuffix] (
      const std::string& name) {
    if (name.empty() || !hasEmbeddingSuffix(name)) return false;
    bool found = false;
    for (const auto& initializer : graph.initializer()) {
      if (initializer.name() != name) continue;
      found = true;
      if (initializer.dims_size() != 0 && initializer.dims_size() != 2)
        return false;
    }
    return found;
  };
  const auto hasAxisZero = [] (const onnx::NodeProto& node) {
    bool found = false;
    for (const auto& attribute : node.attribute()) {
      if (attribute.name() != "axis") continue;
      if (found || !attribute.has_i() || attribute.i() != 0) return false;
      found = true;
    }
    // ONNX Gather's axis attribute defaults to zero.
    return true;
  };
  const auto isCandidate = [&graph, &initNodes, &isGraphInput, &isInitOutput,
                            &isModelOutput, &isEmbeddingInitializer,
                            &hasAxisZero] (const onnx::NodeProto& node) {
    if (node.op_type() != "Gather") return false;
    if (!node.domain().empty() && node.domain() != "ai.onnx") return false;
    if (!hasAxisZero(node) || node.input_size() < 2) return false;

    const auto& dataName = node.input(0);
    if (!isEmbeddingInitializer(dataName)) return false;
    const auto& tokenName = node.input(1);
    if (!isGraphInput(tokenName) || isInitOutput(tokenName)) return false;

    // Metadata reconstruction can repeat the initializer operand after the
    // standard (data, token) pair.  Any other extra operand is not this form.
    for (int i = 2; i < node.input_size(); ++i) {
      if (node.input(i) != dataName) return false;
    }

    if (node.output_size() != 1 || node.output(0).empty()) return false;
    const auto& outputName = node.output(0);
    if (isModelOutput(outputName)) return false;
    for (const auto index : initNodes) {
      const auto& consumer = graph.node(static_cast<int>(index));
      if (std::any_of(consumer.input().begin(), consumer.input().end(),
                      [&outputName] (const auto& input) {
                        return input == outputName;
                      }))
        return false;
    }
    return true;
  };

  std::optional<std::uint64_t> result;
  for (const auto index : initNodes) {
    if (!isCandidate(graph.node(static_cast<int>(index)))) continue;
    if (result) return std::nullopt;
    result = index;
  }
  return result;
}

} // namespace ndnsf::di::qwen

#endif // NDNSF_DI_QWEN_INIT_EMBEDDING_HPP
