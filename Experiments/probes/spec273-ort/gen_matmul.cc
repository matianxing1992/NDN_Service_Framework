#include <onnx/onnx_pb.h>
#include <fstream>
int main(int argc, char** argv) {
  onnx::ModelProto model;
  model.set_ir_version(7);
  auto* opset = model.add_opset_import(); opset->set_domain(""); opset->set_version(17);
  auto* graph = model.mutable_graph(); graph->set_name("matmul");
  for (const char* name : {"a", "b"}) {
    auto* input = graph->add_input(); input->set_name(name);
    auto* type = input->mutable_type()->mutable_tensor_type();
    type->set_elem_type(onnx::TensorProto::FLOAT);
    type->mutable_shape()->add_dim()->set_dim_value(2);
    type->mutable_shape()->add_dim()->set_dim_value(2);
  }
  auto* output = graph->add_output(); output->set_name("c");
  auto* outputType = output->mutable_type()->mutable_tensor_type();
  outputType->set_elem_type(onnx::TensorProto::FLOAT);
  outputType->mutable_shape()->add_dim()->set_dim_value(2);
  outputType->mutable_shape()->add_dim()->set_dim_value(2);
  auto* node = graph->add_node(); node->set_op_type("MatMul");
  node->add_input("a"); node->add_input("b"); node->add_output("c");
  std::string wire; if (!model.SerializeToString(&wire)) return 1;
  std::ofstream out(argv[1], std::ios::binary); out.write(wire.data(), wire.size());
  return out ? 0 : 1;
}
