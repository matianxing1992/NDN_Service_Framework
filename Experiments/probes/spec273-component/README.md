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

## Full-scale publish/reopen

`component_publish.cc` publishes the real 11.86 GB component as two C11 parts into
a disk-backed original-packet store (512 MiB payload chunks) and reopens it from
a fresh store instance, reading every object back:

```bash
component-publish deepseek_v41_1017_cut1_component.onnx model.onnx.data \
  <workdir> 2
```

Observed: 37 objects, 11,862,540,288 B; parts [5,730,467,840 / 6,132,072,448];
publish 214.0 s (55.4 MB/s) and cold/warm reads ~100 MB/s on the local disk
store, 0 mismatches. Optional positional arguments select a byte limit and an
interrupted-then-resumed run (`... <workdir> 2 <limitBytes> 1`); the 11.86 GB
interrupted run completed with `interrupted=true`, 0 read mismatches, publish
218.6 s (54.3 MB/s), cold read 100.5 MB/s, warm read 101.7 MB/s. These are local
pipeline rates, not Repo/network throughput. The temporary store (~16 GB) is
deleted after the run.
