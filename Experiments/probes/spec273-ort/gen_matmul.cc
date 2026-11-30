// Generate the tiny ONNX models used by the ORT probes: a 2x2 MatMul and the
// C15 FP8/FP4 GEMM custom-op models (M=4, N=64, K=64).
//
// Build against the repository's DI shared library (which embeds ONNX proto);
// a standalone onnx_proto link crashes in protobuf static initialization:
//   g++ -std=c++17 -DONNX_ML=1 -DONNX_NAMESPACE=onnx -I<onnx-include> \
//       gen_matmul.cc -L<repo>/build -lndnsf-distributed-inference -lprotobuf \
//       -Wl,-rpath,<repo>/build -o gen_matmul
#include <onnx/onnx_pb.h>
#include <fstream>
#include <string>
#include <vector>

namespace {

void
addInput(onnx::GraphProto* graph, const char* name, int elementType,
         std::vector<long long> dims)
{
  auto* input = graph->add_input();
  input->set_name(name);
  auto* type = input->mutable_type()->mutable_tensor_type();
  type->set_elem_type(elementType);
  for (auto dim : dims) type->mutable_shape()->add_dim()->set_dim_value(dim);
}

void
addOutput(onnx::GraphProto* graph, const char* name, int elementType,
          std::vector<long long> dims)
{
  auto* output = graph->add_output();
  output->set_name(name);
  auto* type = output->mutable_type()->mutable_tensor_type();
  type->set_elem_type(elementType);
  for (auto dim : dims) type->mutable_shape()->add_dim()->set_dim_value(dim);
}

bool
write(const onnx::ModelProto& model, const std::string& path)
{
  std::string wire;
  if (!model.SerializeToString(&wire)) return false;
  std::ofstream stream(path, std::ios::binary);
  stream.write(wire.data(), wire.size());
  return bool(stream);
}

} // namespace

int
main(int argc, char** argv)
{
  if (argc != 3) return 2;
  const std::string output = argv[1];
  const std::string mode = argv[2];
  onnx::ModelProto model;
  model.set_ir_version(7);
  auto* opset = model.add_opset_import();
  opset->set_domain("");
  opset->set_version(17);
  auto* graph = model.mutable_graph();
  if (mode == "matmul") {
    graph->set_name("matmul");
    addInput(graph, "a", onnx::TensorProto::FLOAT, {2, 2});
    addInput(graph, "b", onnx::TensorProto::FLOAT, {2, 2});
    addOutput(graph, "c", onnx::TensorProto::FLOAT, {2, 2});
    auto* node = graph->add_node();
    node->set_op_type("MatMul");
    node->add_input("a");
    node->add_input("b");
    node->add_output("c");
    return write(model, output) ? 0 : 1;
  }
  if (mode == "fp8gemm" || mode == "fp4gemm") {
    const bool fp4 = mode == "fp4gemm";
    auto* custom = model.add_opset_import();
    custom->set_domain("ndnsf.deepseek");
    custom->set_version(1);
    graph->set_name(fp4 ? "fp4-gemm" : "fp8-gemm");
    addInput(graph, "a", onnx::TensorProto::UINT8, fp4 ? std::vector<long long>{4, 32}
                                                       : std::vector<long long>{4, 64});
    addInput(graph, "b", onnx::TensorProto::UINT8, fp4 ? std::vector<long long>{64, 32}
                                                       : std::vector<long long>{64, 64});
    addInput(graph, "aScales", onnx::TensorProto::UINT8, {4, 2});
    addInput(graph, "bScales", onnx::TensorProto::UINT8,
             fp4 ? std::vector<long long>{2, 64} : std::vector<long long>{2, 2});
    addOutput(graph, "c", onnx::TensorProto::FLOAT, {4, 64});
    auto* node = graph->add_node();
    node->set_domain("ndnsf.deepseek");
    node->set_op_type(fp4 ? "FP4Gemm" : "FP8Gemm");
    for (const char* name : {"a", "b", "aScales", "bScales"}) node->add_input(name);
    node->add_output("c");
    return write(model, output) ? 0 : 1;
  }
  return 2;
}
