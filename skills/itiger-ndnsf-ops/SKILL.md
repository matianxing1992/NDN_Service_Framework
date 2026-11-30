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

Never use `/var/tmp` on TigerCluster. It is a login/compute-shared system
temporary directory whose cross-job retention and cleanup are outside this
repository's control, so writing there is visible to other nodes and jobs and
can be swept or collide with someone else's data.

- Use `/tmp` for node-local, disposable build scratch, transfer intermediates
  and container temp; treat it as lost when the job ends.
- Use an owned directory under `/home` or `/project` for anything that must
  survive the allocation: `$HOME/ndnsf-di/...`, `/project/$USER/ndnsf-di/...`.
- `/var/tmp` is a read-only diagnostic target only (inspect and record, never
  build, cache, transfer or host a workspace there). Do not blanket-delete,
  migrate or re-permission it either.
- If a container or tool defaults to `/var/tmp`, redirect it with `TMPDIR` or an
  explicit job-local bind-mounted path before running it.
- Record the actual directory and filesystem (`findmnt -T`, `df -B1`) in the
  run receipt rather than inferring sharing or capacity from a directory name.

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
| Choosing the smallest check after a failure | [Retry checks](references/pre-tiger-no-repeat-checklist.md) |

Use the installed owner and the application's maintained Waf packer. Inspect
the actual CLI/schema and the failing caller or consumer before choosing options.
The support scripts in this package provide bounded discovery and artifact checks.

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
- Probe node-local storage per node before writing: `findmnt -T /tmp` and
  `findmnt -T /var/tmp` plus `df`. The same directory name is a different medium
  on different nodes. Run outputs, traces, logs and clips go to the job-private
  `/tmp` (NVMe bind, deleted with the job); copy the evidence to `/project`
  before the owner exits. Keep `/var/tmp` for small cross-job staged artifacts
  only. On itiger01 `/var/tmp` is a ~28-32 GB tmpfs that also holds
  `SlurmdSpoolDir`; on itiger11 it is the 250 GB node rootfs. Multi-GB outputs
  there can drain the node (`SlurmdSpoolDir is full`), and a drained node blocks
  ssh (`pam_slurm_adopt`) and new jobs, so recovery needs the admins
  (`hpc-admins@memphis.edu` or <https://umhelpdesk.memphis.edu>). Disable
  `--capture-fixture-trace` in diagnostics unless the trace is the measurement.
  The runtime container itself binds the release/model/artifact/identity/
  evidence mounts, the `output_directory` parent and `storage.actor_log_root`
  into the container. The real constraint is that Tiger's `/tmp` is isolated per
  Slurm job: `cluster up` runs as the owner job while its allocation is a separate
  child job, so anything the child writes into its own `/tmp` disappears with it
  and the owner sees an empty `/tmp`. Put small cross-job or cross-node products
  (`output_directory`, `actor_log_root`, and the multi-node `--control-python`
  venv) under disjoint `/project` directories; keep multi-GB scratch buffers and
  per-node Unix sockets in the job-private `/tmp` for a single node, or in a
  pre-created same-named `/var/tmp` directory on every node for a multi-node job.
  Do not copy run outputs into `/var/tmp` just because one earlier run worked
  there, and never clean `/var/tmp`/`/tmp` without first excluding the paths of
  active jobs from `squeue -u $USER`.
  Measure role budgets instead of trusting whole-component sizes: 320p PP one
  step peaked at 12.7-15.8 GiB per RTX 5000 Ada card, and rebinding the hybrid
  DiT roles to 10 GiB of weights (22 GiB per role, above the measured peak with
  margin) let three 32 GiB cards complete both hybrid directions in one step and
  match the 3xH100 and pure-PP clips at max_abs=1. Declare budgets from measured
  peaks with at least a 4 GiB margin, never below the peak.
