---
name: itiger-ndnsf-ops
description: Prepare NDNSF SIF delivery and installed deployment, diagnose Tiger SSH, quota, GPU and lifecycle failures, and operate authorized Slurm experiments through maintained tooling.
---

# iTiger NDNSF Operations

## SSH account for this environment

Use `tma1@itiger` for this user's TigerCluster unless the user specifies another
account. Pass the account explicitly; plain `ssh itiger` inherits the local
username `ndn` here and can fail even when the correct account works.
For a bounded read-only check, use:

```bash
ssh -o BatchMode=yes -o ConnectTimeout=12 -o StrictHostKeyChecking=yes \
  tma1@itiger 'id -un; hostname'
```

Before diagnosing missing keys or cluster access failure, verify the effective
SSH user. Rejection of `ndn@itiger` does not establish failure of `tma1@itiger`.
The bundled SSH helpers use the same default. Set `ITIGER_SSH_USER` to change
the account for a bare host alias, or supply an explicit `USER@ALIAS` target.
Keep credentials out of this skill and evidence.

## Workspace and scratch directories on Tiger

Inside each Tiger Slurm allocation, `/tmp` on each node is a bind to that job's
`/scratch/$SLURM_JOB_ID` on roughly 15 TB of NVMe. Before pulling, building or
running an image, set `APPTAINER_CACHEDIR` and `APPTAINER_TMPDIR` to `/tmp` or
private directories below it. Put build trees, SIF staging, application spool,
assembly cache, sockets and bulk outputs on that job-local disk. Bind the
application's own scratch explicitly where a container masks the host mount.
Confirm the mount and free bytes with `findmnt -T /tmp` and `df -B1 /tmp` in the
actual job step on every affected node. Use `/var/tmp` for read-only diagnosis.

The owner job and its child allocation have separate `/tmp` mounts. Archive
retained outputs on the node and in the allocation that produced them, before
it exits. Check the destination quota separately from `df`, then read back
required byte counts and digests. Retain shared controls, logs and artifacts in
owned HOME or project paths with room for terminal receipts. Report `EDQUOT`
separately from job-local `ENOSPC` and preserve the first failure.

## Locate the task and its owner

Identify the target checkout, authorized workload, current deployment owner and
applicable project rules. Use the task's own inputs to establish model, runtime,
configuration and acceptance identity. The operational guidance below travels
with this skill package.

Respect the current request: documentation or source delivery does not authorize
builds, SSH polling or experiments. Reuse existing authorization for actual runs.
Do not launch historical jobs merely because a guide records them.

## Read the maintained guide for the operation

| Operation | Bundled guidance |
| --- | --- |
| Resource choice, native physical NFD deployment and closeout | [Portable deployment](references/portable-deployment.md) |
| SIF construction, staged publication and storage failures | [SIF build and delivery](references/rootless-container-build.md) |
| Qwen cold/warm, strict CPU oracle and failure lessons | [Qwen experiments](references/qwen-scale-experiments.md) |
| Local CPU UMT5 + one Tiger CUDA GPU (split Wan) | [Split Wan](references/split-wan-cpu-tiger.md) |
| Choosing the smallest check after a failure | [Retry checks](references/pre-tiger-no-repeat-checklist.md) |

Use the installed owner and the application's maintained Waf packer. Inspect
the actual CLI/schema and the failing caller or consumer before choosing options.
The support scripts in this package provide bounded discovery and artifact checks.

### Split Wan prerequisite

For a local CPU UMT5 + Tiger CUDA Wan run, apply the bundled
[Split Wan](references/split-wan-cpu-tiger.md) note directly. In particular:

- confirm the workstation has roughly 60 GiB free host memory for CPU UMT5
  before submitting; Tiger host memory does not hold UMT5 in this mode;
- keep durable caches under `/project` and transient spool under the allocation
  `/tmp`; never write task data to `/var/tmp` on Tiger;
- verify the local NFD socket path in the workstation config equals the socket
  the runner actually starts. A mismatch stalls `nfdc status show` until
  `DEPLOYMENT_TIMEOUT:STARTING`;
- use request timeout >= 3,600 s and a service window/cap large enough for
  50-step layouts (tested: 20 h service, 30 h wall, 24 h cluster-up timeout,
  service strictly below cluster-up timeout);
- generate the independent reference on the same GPU type when possible;
- a single-card Hybrid is not a multi-GPU TP run; do not change only the GPU
  node without re-planning provider placement.

## Apply the operational boundaries

- Login nodes handle light editing, control-input transfer, submission and status.
  Builds, model processing, bulk hashing and inference run through Slurm.
- Before every allocation, inspect global nodes, reservations and own jobs.
  Choose any eligible node; CPU work does not wait for free GPUs. Poll within the
  authorized window, normally every 600 seconds, under one operation owner.
- Runtime applications, diagnostics and acceptance probes inside containers are
  C++ only. Python stays on the host for orchestration or offline preparation.
- Reuse the model, complete persistent security state and an unchanged qualified
  SIF. Configuration changes alone do not require a rebuild. Check actual
  container mounts and quota; df and application cache limits are not quota.
- SIF builds use Apptainer 1.5.3 and `--expected-apptainer 1.5.3`; do not weaken
  that check. Build and inspect the actual candidate's native SDK/ELF closure.
- Shared changes pass applicable focused native and CPU cold/warm gates. If the
  task selects physical Tiger only, run those checks on Tiger. Connect the two
  managed NFD instances directly and verify their face, routes and forwarding.
  Before 27B GPU, pass same-candidate Tiger 0.6B GPU cold/warm with independent
  output/state checks, actual CUDA evidence and normal cleanup.
- Separate build, PREPARED, inference, oracle and cleanup results. Keep the first
  failure; repair its smallest owning boundary. Never infer PASS from logs alone.
- Archive bounded reports/statistics and the required audit data. Reclaim only
  explicit idle paths after checking active jobs, mounts and references; preserve
  models, original Repo Data and private state needed for reuse or recovery.
- Enable verbose fixture traces only for runs that consume the trace.
  Measure role budgets instead of trusting whole-component sizes: 320p PP one
  step peaked at 12.7-15.8 GiB per RTX 5000 Ada card, and rebinding the hybrid
  DiT roles to 10 GiB of weights (22 GiB per role, above the measured peak with
  margin) let three 32 GiB cards complete both hybrid directions in one step and
  match the 3xH100 and pure-PP clips at max_abs=1. Declare budgets from measured
  peaks with at least a 4 GiB margin, never below the peak.
