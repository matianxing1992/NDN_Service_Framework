# Spec 273 ORT custom-op probes (attempt)

`engram_gather_custom_op.cc` registers `ndnsf.deepseek::EngramGather` as an ORT
custom-op library (CPU kernel). `ort_custom_op_probe.cc` loads
`engram_gather.onnx`, registers the library and checks the output against the
host reference.

Status (2026-11-30): **passing on CPU**. Both build inside the candidate SIF
(g++9, ORT 1.31.1) and the probe reports
`ORT_CUSTOM_OP_PROBE elements=24576 mismatches=0`.

The first attempt segfaulted in session construction because
`RegisterCustomOps` wrapped the host `OrtSessionOptions*` in the owning C++
wrapper, which released the options on return. The fix is to call the C API
`Ort::GetApi().AddCustomOpDomain(options, domain)` directly. Evidence:
`specs/273-deepseek-v41-1017-full/evidence/t40b-ort-customop-receipt.md`.

This is experiment code, not product code: it is not loaded by NDNSF and does not
cover the CUDA execution provider.

Note: generating the ONNX model on the host requires linking
`build/libndnsf-distributed-inference.so` because standalone links against the
prebuilt `libonnx_proto.a` crash during protobuf static initialization.
