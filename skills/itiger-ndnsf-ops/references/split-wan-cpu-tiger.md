# Split Wan: local CPU UMT5 + one Tiger CUDA GPU

This is the self-contained operating note for a Wan 5B run where the native
Requester and the CPU UMT5 Provider run on the workstation and TigerCluster
provides only the CUDA DiT/VAE Provider on one physical GPU. The skill must not
need any project document outside this package to apply these rules.

## Gate before submitting anything

- Check the local workstation's CPU memory first. A real 360p CPU UMT5 role has
  measured about 54.7 GiB MaxRSS; reserve headroom for requester, sidecars and
  the OS. Do not start the Tiger allocation when the workstation cannot hold
  roughly 60 GiB plus its normal load. Tiger host memory is not the CPU UMT5
  budget in this split mode.
- Check local disk: the current split Wan profile uses a 112 GiB workstation
  storage budget. UMT5 material, material spool and the published sidecar can
  coexist; measured runs used about 90 GiB. Require the configured budget check
  to pass before launch, not merely global free space.
- Inspect the eligible GPU types, nodes, reservations and own jobs before
  allocating. Use the measured role and per-node budgets to choose a placement.
  Treat `--start` as a scheduler estimate and check the actual child assignment.
- Never put task data under `/var/tmp` on Tiger. Keep durable caches, Repo and
  model material under `/project/$USER/...`; use the job's private `/tmp`
  (`/scratch/$SLURM_JOB_ID`) for spool, SIF staging, sockets and transient
  outputs. `/var/tmp` is read-only historical diagnosis.

## Topology and NFD edge

- In the one-GPU layout, Tiger uses one managed NFD and one CUDA Provider in the
  SIF. The workstation runs its own NFD, Requester and CPU Provider. A
  multi-Provider layout needs a corresponding role/slot map and managed
  internal NFD routes as well as the same cross-site edge.
- Connect the two NFD instances with a private TCP face (historical runs used
  an SSH `-L` forward such as `127.0.0.1:<local> -> <node-ip>:<nfd-port>`).
  Verify the face, `/spec271/wan22/group` and both directions before treating
  the service window as ready.
- The workstation config's `nodes[].nfd.mode` is `external`; its `socket` must be
  exactly the socket path the local runner starts. A mismatch leaves
  `_start_forwarder` calling `nfdc status show` against the stale path until
  `DEPLOYMENT_TIMEOUT:STARTING`, with no Requester process and no error in the
  job log. Validate with `nfdc status show` and the actual socket path before
  the full run.
- Run `/tmp` mount and free-space checks in the child allocation
  (`findmnt -T /tmp`, `df -B1 /tmp`) and confirm the provider sees the job-local
  NVMe/XFS mount.

## Timings observed for 360p 5B

These are planning numbers, not guarantees:

| Phase | Observed |
| --- | --- |
| UMT5 local material preparation | 225-248 s |
| DiT local material preparation | 207-211 s |
| VAE local material preparation | 24-25 s |
| Requester start to first request | about 950-990 s |
| First DiT assembly/validation | 1,250-2,200 s |
| Warm DiT per branch | about 8-15 s |
| 50-step PP Requester wall | about 4,640 s |

Consequences:

- The 360p cold DiT exceeded 900 s and 1,800 s request budgets. The measured run
  used 3,600 s per request. Adjust the budget from the selected layout's cold
  short run and retain its failure or completion evidence.
- The tested 50-step window used a 20 h service window, 30 h Slurm wall time
  and 24 h owner timeout. Size each window from the actual cold work, remaining
  requests and drain. The service window must fit the remaining owner budget
  after startup, and the child wall time must cover its full lifecycle.
  Check the installed CLI and schema caps for both the overall and per-request
  timeouts before submitting.

## Material spool and sidecars

- Container Provider material spool is on the job-local `/tmp` when
  `NDNSF_DI_MATERIAL_SCRATCH_DIR=/tmp`; the published sidecar remains in the
  `/project` cache on the same filesystem so the final rename stays local.
- A PP role can need about 20 GB of spool and about 20 GB of sidecar at the same
  time. A TP/Hybrid role can exceed that. Check free space before the allocation;
  a full-material sidecar read-back over NFS is expensive and can consume the
  request budget.
- Keep Apptainer image caching disabled for an existing local SIF; stage the SIF
  into the child's job-private `/tmp` (`platform.sif_source=job-tmp`) and verify
  its size and SHA-256 before execution.

## Independent reference

- Generate the independent reference on a GPU of the same type as the native
  run when possible. In a real check, an H100 reference against an RTX 6000 Ada
  native run produced 2 conditioned trajectory failures, while the same-type
  RTX reference produced zero. Record `native_slurm_gpu_type`, the reference
  device name and whether they match.
- The reference inside a container needs:
  - the SIF supplied on stdin;
  - a writable container HOME (`--home "$run:/home/tma1"`, not
    `--env HOME` which Apptainer rejects);
  - read-only binds for the project/seed/build-record directory and the
    evidence directory.
- `missing-round-file` after the SIF check usually means a missing read-only
  bind (for example the release/build-record directory), not a missing
  reference tensor.

## GPU model and layout constraints

- Measured peaks differ from declared budgets: a 360p TP one-step peaked around
  18.6 GiB on H100; a 360p PP formal run peaked around 38.2 GiB. Do not assume a
  70 GiB declaration means a 48 GiB RTX cannot execute; measure first.
- A single-card Hybrid config is not a multi-GPU TP run. Its placement in the
  tested profile was UMT5 on the external CPU provider (`provider-0`) and
  DiT/VAE on the Tiger CUDA provider (`provider-1`). Moving only the node/GPU
  type to RTX is invalid: the Requester rejects it with
  `NATIVE_REQUESTER_FAILED: Wan component placements must share the same
  Provider identities`. Re-plan placement before changing hardware.
- The single-card `single_gpu_layout` path (local PP/TP/Hybrid entries) is
  separate from true multi-Provider TP; keep both acceptance scopes distinct.
- A zero-cost "one-step" test is still a real two-site run: keep the same
  workload, SIF, config, tolerance and cleanup checks when moving to 50 steps.

## Acceptance and closeout

- Formal numerical criterion is the conditioned trajectory (153 checkpoints for
  50 steps), tolerance `abs(obs-ref) <= 2e-4 + 2e-4*abs(ref)`. Keep the closed
  trajectory failure record separately; do not call it a pass.
- Require same job/boot binding for allocation, provider/requester receipts,
  reference evidence and cleanup. Both sites must show non-forced `ZERO`
  cleanup.
- On failure, record the first boundary (socket, service window, material
  assembly, request timeout, provider identity, numerical stage) and retain the
  receipts before retrying.
