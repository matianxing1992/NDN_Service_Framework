# Spec 273 component probe

`component_probe.cc` operates on the official 11.86 GB DeepSeek-V4.1 1017 cut1
component cached at
`/home/tma1/.cache/ndnsf/spec272/realcomp/component/`:

```bash
# C11 part planning over the real initializer list (2 parts, 8 GB budget)
component-probe --plan deepseek_v41_1017_cut1_component.onnx 2 8000000000

# Two-rank materialization of one real external-data initializer
component-probe --slice deepseek_v41_1017_cut1_component.onnx model.onnx.data 2
```

Build against the repository DI shared library (the standalone onnx_proto link
crashes in protobuf static initialization):

```bash
g++ -std=c++17 -DONNX_ML=1 -DONNX_NAMESPACE=onnx -I<repo> -I<onnx-include> \
  component_probe.cc -L<repo>/build -lndnsf-distributed-inference -lprotobuf \
  -Wl,-rpath,<repo>/build -o component-probe
```

Observed results are recorded in
`specs/273-deepseek-v41-1017-full/evidence/t13-real-component-planning.md`.
This is planning/materialization evidence, not a Repo publication or throughput
claim.
