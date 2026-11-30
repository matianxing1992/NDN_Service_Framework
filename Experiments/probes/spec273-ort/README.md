# Spec 273 ORT custom-op probes (attempt)

`engram_gather_custom_op.cc` registers `ndnsf.deepseek::EngramGather` as an ORT
custom-op library (CPU kernel). `ort_custom_op_probe.cc` loads
`engram_gather.onnx`, registers the library and checks the output against the
host reference.

Status (2026-11-30): both compile inside the candidate SIF (g++9, ORT 1.31.1),
but the probe segfaults while constructing `Ort::Session` after the custom-op
library is registered. The failure boundary is recorded in
`specs/273-deepseek-v41-1017-full/evidence/t40b-ort-customop-attempt.md`; this is
not product code and is not loaded by NDNSF.

Note: generating the ONNX model on the host requires linking
`build/libndnsf-distributed-inference.so` because standalone links against the
prebuilt `libonnx_proto.a` crash during protobuf static initialization.
