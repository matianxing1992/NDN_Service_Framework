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

Tiger administrators confirmed that `/tmp` inside a compute allocation is
bound to `/scratch/$SLURM_JOB_ID` on the node's NVMe disk (roughly 15 TB).
On the affected nodes, `/var/tmp` uses about 250 GB of node system storage.
Use the host's `/var/tmp` only for read-only diagnosis.

- Create private directories within the executing job's `/tmp` on every
  participating node. Put Apptainer pull/build intermediates, SIF staging,
  large temporary files, per-node spool and sockets there.
- Set `TMPDIR`, `APPTAINER_TMPDIR`, contained `--workdir` and disposable build
  caches to private directories on the executing job's disk. Put reusable
  caches under the owned `/project` quota and cap the combined cache usage at
  1 TB or the lower available quota. Disable Apptainer caching when executing
  an existing local SIF. Verify the contained temporary directories resolve to
  the job-owned backing store.
- Verify the `/tmp` mount with `findmnt`, check available bytes with `df -B1`,
  and perform a bounded write on each participating node in the allocation.
  The GPU probe also checks both contained temporary mounts against its
  job-local workdir before running the NVIDIA diagnostics. Retain the receipt.
- Keep sealed inputs, retained outputs and cross-job control in the owned
  project directory. Verify quota for the destination and read back the archive
  before the producing child exits. Keep credentials in private owner paths
  outside socket directories and shared writable mounts.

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

The bundled references in the table are optional summaries. This `SKILL.md`
contains the required operational rules; do not make a run depend on reading a
repository document outside the skill package. Use the installed owner and the
application's maintained Waf packer. Inspect the actual CLI/schema and the
failing caller or consumer before choosing options. The support scripts in this
package provide bounded discovery and artifact checks.

### NFD and workstation services

Use the installed control owner. Verify each actual child host has free TCP and
UDP listener ports and a short, separate socket in its private job directory.
Point `NDN_CLIENT_TRANSPORT` at that socket for `nfdc status show`. Read back the
group strategy and exact prefix nexthops before treating the network as ready.
For external workstation roles, verify the live workstation socket, bind the
private TCP tunnel and numeric face IDs to the current child job, boot,
configuration and release, and check bidirectional Named Data before inference.
Keep the tunnel through the service window. Check external roles with the
workstation owner during closeout.

### Split Wan prerequisite

For a local CPU UMT5 + Tiger CUDA Wan run, apply the bundled
[Split Wan](references/split-wan-cpu-tiger.md) note directly. In particular:

- budget CPU UMT5, Requester, model material and spool on the workstation.
  A historical 360p case required roughly 60 GiB of free workstation RAM.
- set request and service budgets from the selected layout's short run.
  Account for setup and normal drain inside the allocation wall time.
- generate the independent reference on the same GPU type when possible.
- record whether a hybrid layout runs on one GPU or uses multiple GPUs and
  update role placement when moving the workload.

## Apply the operational boundaries

- Login nodes handle light editing, control-input transfer, submission and status.
  Builds, model processing, bulk hashing and inference run through Slurm.
- Before submitting any TigerCluster experiment or starting a separate one in
  an existing allocation, review the exact source, effective configurations
  and launcher scripts together. This applies to CPU and GPU runs, probes,
  smoke tests and retries. Trace the selected entry point through rendered
  defaults and overrides, owner and child steps, mounts and runtime entry
  points, NFD and actor startup, the actual native operation, its result
  checks and cleanup. Trace both sides of a workstation/cluster run. Fix and
  re-review confirmed issues before launch. Missing required inputs, unchecked
  links in the call chain and unresolved findings block the experiment. Keep
  the candidate, checks and findings in its existing result record. Reconfirm
  an unchanged earlier review against the selected inputs and re-review any
  affected path after a change. Use bounded readiness probes for facts only
  observable in the allocation before starting the workload.
- Before every allocation, inspect global nodes, reservations and own jobs.
  Choose any eligible node. Run CPU-only work independently of GPU availability.
  Check the measured host RAM, CPU and per-role GPU budget before binding slots.
  Count owner and child jobs against the association limit. Poll within the
  authorized window, normally every 600 seconds, under one operation owner.
  Change a queued plan after closing its superseded allocation and freezing the
  replacement placement. Keep scheduler status, native output and node cleanup
  as distinct evidence.
- Runtime applications, diagnostics and acceptance probes inside containers are
  C++ only. Python stays on the host for orchestration or offline preparation.
- Reuse the model, complete persistent security state and an unchanged qualified
  SIF. Configuration changes alone do not require a rebuild. Check actual
  container mounts and quota; df and application cache limits are not quota.
- SIF builds use Apptainer 1.5.3 and `--expected-apptainer 1.5.3`; do not weaken
  that check. Build and inspect the actual candidate's native SDK/ELF closure.
- Apply the project's focused native and installed CPU cold/warm gates to shared
  code before GPU deployment. For a physical multi-node run, verify the forwarder
  face, route and forwarding behavior on the allocated nodes.
  Before 27B GPU, pass same-candidate Tiger 0.6B GPU cold/warm with independent
  output/state checks, actual CUDA evidence and normal cleanup.
- Separate build, PREPARED, inference, oracle and cleanup results. Keep the first
  failure; repair its smallest owning boundary. Never infer PASS from logs alone.
- Archive bounded reports/statistics and the required audit data. Reclaim only
  explicit idle paths after checking active jobs, mounts and references; preserve
  models, original Repo Data and private state needed for reuse or recovery.
- Enable `--capture-fixture-trace` for the run that needs trace evidence and
  budget its output separately. Measure peak memory under the intended layout
  and add headroom for the target workload before revising role budgets.

## Choose local vs Tiger by measured capacity

- Decide the execution site from actual RAM, disk and device capacity before
  choosing an experiment shape. A model path on `/project` does not make the
  local host able to run the full model.
- Use the local host for toy/small-model checks, metadata, rendering and
  deterministic CPU logic when the measured working set fits. Move full staging,
  CUDA numerical checks and cross-node PP to Tiger.
- For the 1017 T52 case, the six files total 248,834,257,920 B; the CPU reference
  observed about 135 GiB peak RSS, and per-node staging was 189.9 GiB and
  138.2 GiB. A two-node GPU layout needs two non-DRAIN nodes with the required
  free GPU and 64 GiB host memory each.
- Treat local render/small-model success and Tiger full-model success as
  separate facts. Do not infer one from the other.

## Failure-boundary rules learned from T52

- `ReqNodeNotAvail`/`UnavailableNodes` means check `sinfo`, `scontrol show node`
  and DRAIN state; do not resubmit identical pending resources.
- Large SIFs (about 4.7 GB here) can exceed the historical 30–60 s exec budget.
  Use bounded but larger timeouts for image-manifest, `ndnsec` and qualification
  commands; do not globally disable timeouts.
- Preserve symlink-target duplicate paths in sealed source archives (for example
  `packaging/ndnsf-di-container/jobs/...` and
  `Experiments/TigerCluster/jobs/...`). A plain `git archive` can be rejected.
- The GGML CUDA base record lives under
  `.../retry-ownership/base/build-record.json`; the recovery base record is not a
  substitute.
- Close an active/unknown deployment with `cluster down` and verify its terminal
  state before `cluster up` for a new boot.
- A `sacct` persistent-connection timeout is a monitoring failure, not proof of
  inference failure. Check the actual Slurm job and node audit, preserve the first
  real boundary, and do not count the scheduler error as the numerical result.
- Overlay libraries, hot-swapped libraries and wrapper launchers are diagnostic
  only and must not enter T52 candidate evidence. Use a source-sealed SIF, newly
  generated installed input and a new render.
- The first full-model oracle rejection was layer-0 routed weights at about
  3.2e-4; a router-precision fix requires a new SIF and a new full run.

## Self-contained command spine

Use the commands actually installed for the current owner; do not infer them
from a historical document.

```bash
# SSH and resource snapshot
ssh tma1@itiger 'id -un; hostname'
ssh tma1@itiger 'sinfo -N -o "%N %t %c %m %G"; scontrol show node; squeue -u "$USER"'

# Installed lifecycle
/opt/ndnsf-di/current/bin/ndnsf-di cluster check --config deployment.json
/opt/ndnsf-di/current/bin/ndnsf-di cluster up --config deployment.json --timeout 21600
/opt/ndnsf-di/current/bin/ndnsf-di cluster status --config deployment.json
/opt/ndnsf-di/current/bin/ndnsf-di cluster down --config deployment.json --timeout 600
```

For a source-sealed SIF rebuild, the exact inputs are: a file-only
`workspace.tar`, its `source-seal.json`, `app-tooling.tar`, a base SIF plus
`base/build-record.json` and `base/dependency-sdk.json`. The build record must
have `status=PASS` and `scope=BASE_GGML_CUDA_COMPLETION`; the recovery base
record is not a substitute. Preserve symlink-target duplicate paths in the
workspace archive. Build with Apptainer 1.5.3 and `--expected-apptainer 1.5.3`.

Before a deployment, verify the exact SIF hash, installed input bundle and
render; close any active/unknown deployment before `cluster up`. Large SIFs
need a bounded image-manifest/credential timeout above the historical 60 s.
A `sacct` connection timeout is a monitoring boundary, not numerical evidence.
