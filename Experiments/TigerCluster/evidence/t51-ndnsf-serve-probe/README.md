# Raw T51 NDNSF serve-backend probe

Job `315205`, Tiger, 2026-12-02. The probe constructs the real
`ndnsf::di::deepseek::GgufServeBackend`, which spawns the native runner in
`--serve` mode and sends token `1`.

Result: `count 129280 first -4.900907 -1.034671 -1.253517`. These match the
direct runner serve smoke (`-4.900907`, `-1.0346713`, `-1.2535169` within the
printed precision). The probe binary and the copied NDNSF/NDN libraries live on
Tiger under `/project/tma1/ndnsf-di/ndnsf-probe/`; source is
`NDNSF-DistributedInference/cpp/tools/ndnsf-di-gguf-serve-probe.cpp`.

This validates the NDNSF backend-to-runner boundary on the real model. It is not
Provider role/profile execution and not T52.
