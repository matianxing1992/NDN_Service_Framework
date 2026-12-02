#include <ggml-backend.h>
#include <ggml-cpu.h>
#include <ggml.h>

#include <memory>

int
main()
{
  if (!ggml_backend_reg_by_name("CUDA") || !ggml_backend_reg_by_name("CPU"))
    return 1;
  std::unique_ptr<ggml_context, decltype(&ggml_free)> context(
    ggml_init({1U << 20, nullptr, false}), ggml_free);
  if (!context)
    return 2;
  auto* left = ggml_new_tensor_1d(context.get(), GGML_TYPE_F32, 1);
  auto* right = ggml_new_tensor_1d(context.get(), GGML_TYPE_F32, 1);
  ggml_set_f32(left, 2.0f);
  ggml_set_f32(right, 3.0f);
  auto* output = ggml_add(context.get(), left, right);
  auto* graph = ggml_new_graph(context.get());
  ggml_build_forward_expand(graph, output);
  if (ggml_graph_compute_with_ctx(context.get(), graph, 1) != GGML_STATUS_SUCCESS)
    return 3;
  return ggml_get_f32_1d(output, 0) == 5.0f ? 0 : 4;
}
