# SIF build and verification

The current delivery is a qualified dependency base SIF plus one complete NDNSF
application SIF. Use
`Experiments/TigerCluster/adapters/slurm-apptainer/scripts/build-local-sif.sh`.
The external APP packager is a historical compatibility path, not an additional
step for a complete application SIF. Models and supported deployment parameters
are external inputs; changing them alone does not require rebuilding the image.

## Apptainer version policy

Use Apptainer **1.5.3** for base and application builds, including checkpoint
repacking. Record the actual executable, version and digest on the build node.
Do not change `--expected-apptainer 1.5.3` to bypass a mismatch. On Tiger, builds,
full-file hashing and all inference run inside a Slurm compute allocation.

## Before building

- Pin the source seal, definition, base SIF digest and dependency manifest.
  Pending source changes must be included in the seal; HEAD alone is insufficient.
- Inspect the actual consumed headers, libraries, compiler and Waf configuration.
  Build application outputs inside the sealed container boundary. Do not copy
  host-built libraries or extensions into the image.
- Check the actual filesystems and writable capacity for build temporary files,
  candidate output and persistent caches. `df` does not prove user quota headroom;
  quota remains unknown if the service provides no limit. A directory named
  `/var/tmp` is not evidence of disk capacity or cross-node persistence.
  On Tiger, Slurm binds `/tmp` to the compute node's job-specific
  `/scratch/$SLURM_JOB_ID` NVMe directory. Use a private subdirectory for
  `TMPDIR`, `APPTAINER_TMPDIR`, disposable build caches and contained temporary
  mounts. Keep reusable caches within the owned project quota and disable
  Apptainer caching when executing an existing local SIF. Check the mount and
  available bytes in the actual build or inspection step. Keep sealed bases, final
  SIFs and retained records in the owned project directory. Treat the host's
  `/var/tmp` as a read-only diagnostic location. For a manual contained run,
  pass `--workdir` pointing to a private directory under the allocation's `/tmp`
  so the image's `/tmp` and `/var/tmp` share that disk. [Apptainer 1.5 build environment](https://apptainer.org/docs/user/1.5/build_env.html) [Apptainer exec](https://apptainer.org/docs/user/1.5/cli/apptainer_exec.html)
- Reuse a validated base and the existing locked workspace. If compilation
  completed and final packing alone failed, inspect the maintained
  `--builder-checkpoint` contract before recompiling. A checkpoint needs its
  retention receipt, SDK digest, original definition and completed build evidence.

Run the maintained script without arguments to inspect its required options.
It rejects missing inputs, an existing output, and an incorrect Apptainer
version. `--build-only` explicitly creates **BUILT_UNQUALIFIED**, not release PASS.

## Candidate checks and their limits

The final packaging stage seals the installed files and ELF dependency inventory.
For the installed layout, the host compares the packed files with the sealed
receipts and starts the native Requester and Artifact Authority in the exact SIF
with a clean, contained environment. The release path additionally invokes its
image preflight before emitting the build record. Preserve the record and final
SIF digest. Inspect the native output inventory, resolved libraries and runtime
paths. ABI and inference compatibility require the checks below.

The installed GGUF tool is recorded with its executable digest and ELF
closure. The packer uses it in the final image to index a small GGUF file
and reopen that index from a second process. Managed Slurm GGUF deployments
require this capability in the image's build record. Run full-file sealing
and role staging as separate preparation steps inside the allocation.
[GGUF material recipe](../../recipes/deepseek-v41-flash-1017-gguf.md#provider-pipeline-material-configuration)

For a GGUF CUDA candidate, extend the clean dependency base with
`build-base-sif.py --complete-ggml-cuda BUNDLE`. The bundle's
`ggml-cuda.lock.json` uses schema `ndnsf-ggml-cuda-sdk-v1` and binds the
parent SIF and SDK manifest SHA-256 values, llama.cpp revision
`74bca3950054eed1795f525cb9cf06bfe796492d`, and the candidate's explicit
`cudaArchitectures` list. The `source` and `cudaToolkit` entries each carry
`filename`, `bytes`, and `sha256`. Use the pinned source archive with a
single root containing `ggml/` and `LICENSE`. The toolkit archive has one root
containing `bin/nvcc`, compiler and CUDA headers, the CUDA linker inputs
under `lib64`, license notices in `LICENSE`, and CMake 3.31.6 at
`cmake/bin/cmake`. When assembling the NVIDIA redistributable archives into
`lib`, add the internal `lib64` symlink to `lib` for the compiler's search path.
For CUDA 12.8.1, verify the Linux x86-64 `cuda_nvcc`, `cuda_cccl`,
`cuda_cudart` and `libcublas` archives against NVIDIA's release manifest before
assembling the toolkit. [CUDA 12.8.1 archive manifest](https://developer.download.nvidia.com/compute/cuda/redist/redistrib_12.8.1.json)

The base builds GGML with CPU and CUDA backends linked into one registry.
The parent SDK must seal `libcudart`. Set `sealCublas` in the bundle lock to
add the toolkit's missing `libcublas` and `libcublasLt` to that base. This action
requires an exact match between the toolkit and parent `libcudart` digests.
An existing cuBLAS pair must match the toolkit and is reused in place. The
GGML backend resolves these sealed libraries at runtime. CUDA Graph capture, NCCL,
CUDA FlashAttention, and virtual memory management. Build tools stay in job scratch.
The app template enables Waf's GGML integration when the sealed base declares
`ggmlCuda`. The installed payload must resolve `libggml-cuda` from the base
and pass the native expert probe's `--cuda-link-check` in the packed image.
The resulting `ggufCudaSdk` capability admits Slurm GGUF CUDA configurations.
GPU kernel and model execution require a separate device run.

These checks are necessary but do not establish CUDA model execution. Verify
the following in order, retaining their separate results:

1. Relevant native tests and a small installed MiniNDN CPU cold/warm run for
   changes shared by CPU and CUDA.
2. Admission of the exact candidate and real CUDA initialization/session
   lifecycle in a GPU allocation, including device/EP identity and no fallback.
3. Qwen 0.6B cold/warm inference with independent output/state checks and normal
   cleanup, before the expensive 27B workload.
4. The feature's required model matrix using the same final source/release/SIF.

An SDK probe, image build, model preparation and complete inference are different
results. A failure at any one boundary does not qualify subsequent boundaries.
Use native C++ runtime applications; host Python orchestration or offline model
preparation does not justify Python inference inside the runtime container.

## Retrying a failure

Use the first failed boundary to select the repair and the next check:

| First boundary | Required check before retry | Rebuild scope |
| --- | --- | --- |
| Missing SDK header/library or wrong ABI | Compile/link/run the actual consumer inside the sealed base; inspect resolved libraries | Base only when its declared dependency closure is incomplete; then application |
| Waf compile/link failure | Inspect target inputs, flags and object output names; reproduce the affected target before full packaging | Affected application targets |
| Final SIF packing or output capacity | Verify retained builder checkpoint, SDK identity, free disk and available quota | Repack the verified checkpoint; preserve completed compilation |
| Final image import, loader or native verifier | Run the exact failing consumer in the candidate's clean default environment; inspect hashes, RPATH and dependencies | Application, or base only if the failure is in its closure |
| Mount, path, credentials or host launcher | Verify effective configuration and the actual file/permission/readiness boundary | Configuration or host tool; reuse the unchanged image |
| CUDA/model session or inference | Test the exact candidate on a GPU, then 0.6B cold/warm before 27B | Only the component identified by the first failure |

Treat the SIF and its matching validated build record as one delivery. The
current local packer can create the final SIF pathname before runtime preflight
and record publication complete. If a later step fails, keep the first error and
inspect both files before reuse. Use a distinct output path for a retry and retain
only verified checkpoints. Concurrent builders need separate output paths.

Every retry must retain the previous failure and show which input or check has
changed. An unchanged retry is appropriate only for an identified transient
failure, with bounded backoff. Do not repeat a full build to discover the same
unrepaired deterministic error. A prior image's PASS does not qualify a changed
source seal, dependency base or candidate digest.

Retain the first failing command, exit status, source/configuration identity and
timing in the active feature evidence. Diagnose that boundary before repeating
the operation, and update its affected check. Do not rebuild for a corrected
mount, storage path, supported model parameter or host-only control change.
Source/runtime changes require a new application candidate; dependency changes
require the applicable approval and base validation. Repacking a checked native
checkpoint does not itself establish runtime qualification.
