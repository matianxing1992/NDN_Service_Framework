# Spec 285 T01 — readiness receipts

Date: 2026-12-13 (America/Chicago). Branch `spec285` from `Experimental@e7e97749a`.
No experiment, benchmark or model run is recorded here; this is preparation only.

## Environment

| Item | Value |
| --- | --- |
| GPU | 1× RTX 2080 Ti, driver 591.86, CUDA 13.1, 11264 MiB |
| Host compiler | `g++-12` 12.5.0 (ubuntu-toolchain-r PPA) |
| CUDA toolkit | `/home/ndn/cuda-12.8`, nvcc 12.8.93, 12 redistributable components, `READY.json` written |
| CMake | `/home/ndn/tools/cmake-3.31.6-linux-x86_64/bin/cmake` (system 3.16.3 is too old; Strata needs ≥ 3.24) |

`nvcc 12.8.93` ignores `-std=c++20` with the historical host compiler `g++-10`, and
`engine/include/strata/core/geometries/q4_lite.hpp:8` needs a constexpr lambda, so the
candidate is built with `g++-12` as both C++ and CUDA host compiler. This is a candidate
identity difference from the historical `strata-ep` relink and is recorded here.

## Weights

Tracked fetcher `Experiments/prepare-qwen4-35b-a3b-gguf.py`, pinned upstream revision
`252c8a4e6592fd0e6e9a603f0230eb55eddcbe5c`, destination
`/home/ndn/models/qwen4-35b-a3b/UD-IQ4_XS`.

| Shard | Bytes | Status |
| --- | ---: | --- |
| `...-00001-of-00002.gguf` | 20,516,282,464 | downloaded, size and SHA-256 verified against the recipe |
| `...-00002-of-00002.gguf` | 11,520,258,240 | downloading |

## Strata candidate

| Item | Value |
| --- | --- |
| Source | `/home/ndn/ndnsf-qwen4-local/spec285-strata`, Strata `3f72fa282604d2405e00a73c928c5076bc0c0df0`, branch `spec285-ep` |
| Tracked inputs | `Experiments/qwen4-ep/strata-ep-fast-overlap.patch` (`52f6b374…`), `Experiments/qwen4-ep/ndnsf-ep-relay.hpp` (`e2ae800e…`) |
| Build entry | `Experiments/qwen4-ep/build-strata-ep.sh` |
| Configure | `STRATA_ENABLE_CUDA=ON`, `STRATA_BUILD_TESTS=OFF`, `STRATA_NATIVE_EXPERTS=ON`, `STRATA_GEOMETRY=q4_lite`, arch `75-real` |
| Configure output | matches the historical `configure-gcc10.log` lines (looped-core, q4_lite, verify/batch 8 rows, CUDA arch 75-real, CUDA 12.8.93 cuBLASLt MXFP8) |
| Result | 151/151 targets, `build-sm75/strata` sha256 `667f2ac802e8d4bfe38e568385622936211b78d84e099bba79ba30e445c61f92` |

## Provider profile inputs

| Item | Value |
| --- | --- |
| `trunk.gguf` | regenerated with Strata `terminal/tools/qwen4_split_gguf.py` from shard 1: 1021 tensors, trunk 40 (+1 MTP left out), 320 splits |
| `trunk.gguf` digest | `2d1d1cd54a2020ada6740f8b629ab2a82348f710751d67750ba477958e6fe7f7`, 19,922,402,432 bytes — **identical to the historical sealed profile** |
| `pack/` | regenerated with Strata `terminal/tools/iq_pack.py --compat-bf16` into `/home/ndn/ndnsf-qwen4-local/spec285-profile/pack`; `dense.bin`, `index.txt`, `conversions.json`, `native_experts.txt` and every tokenizer file match the sealed profile digests. `compat-bf16.json` differs only in its recorded `source` path (32,402 vs 32,417 bytes) |
| `expert-profile.bin` | reused from `t010-residency.mSs9NTLb/strata-provider-profile-3y32FqQ3` (trunk digest identical) |
| PLE shard | the downloaded second shard replaces the deleted `model-cache/b190eb8b…` copy |

Toolchain notes: `iq_pack.py` needs `regex` (installed for the system interpreter) and
`strata_tokenizer.py` needs Python ≥ 3.10 for `Path.write_text(newline=…)`, so the
tokenizer step was completed from the historical profile after the identical files were
verified; `native_experts.txt` was taken from the same sealed profile and verified.

## Wiring self-check

`./build/exact-tensor-transport --run_test='Spec282SparseExpertTransport/*'` — 5 cases,
`*** No errors detected`. The binary predates the `spec285` branch creation but matches
`Experimental@e7e97749a`; a rebuild is required before T02 records it as candidate evidence.

## GPU smoke (2026-12-13)

`build-sm75/strata --pack … --native trunk.gguf --native-dense-gguf trunk.gguf --ple-gguf <shard 2>
--expert-profile … --expert-cache 3200 --adapt-every 2 --pcie-frac 1 --deterministic
--vram-reserve-mib 1024 --max-context 2048 --gpu 0 --kv fp16 --prefill 512 --spec 2
--lookup-max-t 0 --suffix-draft 0 --tokens "1,2,3"`

Exit 0; prompt `1 2 3`, 16 output tokens, decode 36.99 tok/s, time to first token 580.2 ms.
This proves the candidate starts and generates on the local GPU. It is not a benchmark and
not an EP measurement.

## Open items

- Disk: about 42 GB free after weights, trunk and pack; further derived material must be budgeted.
- The tracked EP harness (`run-real-ep.py`, `benchmark.py`, `check-relay.py`) still lives in the
  developer prototype directory and must move into `Experiments/qwen4-ep/` before T02.
