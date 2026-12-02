# Native Tiger deployment

## Select a physical allocation

Use the explicit SSH account in the skill and collect a current scheduler snapshot before submitting.

```bash
sinfo -N -o '%N %t %c %m %G'
scontrol show node
scontrol show reservation
squeue -u "$(id -un)"
```

- Estimate schedulable memory from `RealMemory - AllocMem - MemSpecLimit`. Slurm
  `FreeMem` reports OS observations. Use unallocated GRES to identify eligible
  nodes. Inside the allocation, bind the actual GPU UUID and check current signed
  free memory and runtime capability.
- Treat `Resources` and `Priority` as scheduler boundaries. `squeue --start`
  and `sbatch --test-only` are estimates. Keep the existing owner and job
  reference during a wait. Use CPU allocations for independent CPU reference,
  preparation or authorized CPU inference while GPUs are scarce. A physical-only
  task keeps its models, builds and tests on Tiger.
- On node failure, verify current state and all eligible pairs. Retarget only
  never-allocated duplicates after checking their exact IDs, owner and state.
  Preserve completed results. For performance comparisons, use matched hardware,
  resource limits, image and workload. Keep samples from materially different
  pairs in their own series.

## Launch and close one owned deployment

Freeze source including relevant dirty changes, native SDK and application SIF,
host control package, model weights and tokenizer, role mapping, configuration and
oracle. Inspect the installed CLI and schema for the exact candidate. For a
normalized Slurm deployment, the maintained operations are:

```bash
ndnsf-di cluster check --config "$deployment"
ndnsf-di cluster up --config "$deployment" --timeout "$run_budget" --timing
ndnsf-di cluster status --config "$deployment" --timeout "$status_budget"
```

Use `cluster prepare` only for the preparation workflow your configuration
declares. Use `cluster down` for required closeout of that same deployment.
One owner controls the allocation and its writers. If submit or status loses
its response, reconcile the original job, boot and config digest before retrying.
When queue estimates exceed the attached owner's budget and the installed CLI
advertises `--submit-only`, add that flag to the Slurm `cluster up` command.
Keep its project-backed submission receipt. `SUBMITTED` confirms scheduler
admission. Use `cluster status` to verify actual execution and node cleanup.
Bind independent acceptance to `afterok:<job-id>` and verify the returned job,
boot, configuration digest and native closeout before opening runtime evidence.

For an attached owner running as a Slurm job, size its own `--time` to cover
its CLI wait and closeout. Check both jobs' actual time limits after submission.
The queue delay counts against the running owner's wall time. Its SIGTERM
handler can cancel the child when the owner expires. A normal account may be
unable to extend an already running owner. If replacement is necessary, verify
that the original deployment never acquired nodes before releasing a successor,
and repoint the acceptance dependencies to the new verified receipt chain.
For a pending independent CPU reference, compare `squeue --start` with the
runtime measured for the same candidate and host. An explicit `TimeMin` can
let Slurm use a shorter backfill gap while retaining the requested `TimeLimit`.
Use a minimum that covers the measured workload with margin, then record the
limit Slurm actually assigned. A timed-out reference remains incomplete.
After cancelling a held job, use the verified numeric ID for accounting if the
name/time query returns no rows. Match its owner, boot-qualified job name and
submission time. Confirm from duplicate-aware accounting that it never started
or received nodes before recording pre-allocation cleanup.
When Slurm has evicted an old completed prerequisite, verify its exact
`sacct` status, exit code and artifact identity before submitting. Use scheduler
dependencies for still-active jobs and check the completed receipts again in
the consuming job.

For a physical two-node PP run, each node runs one owned NFD and one Provider.
Configure each actor's local Unix socket, bidirectional TCP faces, exact
producer/service prefixes and the intended forwarding strategy. Verify effective
FIB/strategy and a cross-node Interest followed by admitted producer-signed Data.
Preserve identities, authorization, content names and state lineage through the
ordinary native entry points. Run C++ applications and probes in the container.
Host Python can prepare inputs and orchestrate the installed native runtime.

`source-cache` verifies and consumes sealed source files. Record this scope
separately from publishing to and retrieving exact Data from a Repo. For
`stored`, verify actual committed root/object readback with the original
identity and the production read path. Keep frozen inputs read-only and writable
state/cache/scratch distinct. Verify actual host/container mounts, particularly
the container's `/scratch`.

Keep the normalized deployment's persistent `storage.repo_root` and
`storage.cache_root` under the account-owned `/project/$USER/ndnsf-di/` tree.
Keep `storage.scratch_root` on the executing job's private `/tmp` bind for
regenerable spool and temporary files. Keep model source identities and
cross-job evidence on the project filesystem. Use separate deployment paths
for Repo objects and reusable Provider cache entries.

Before qualifying, require terminal Slurm success, independently verified
results and the original nodes' nonforced host audits for owned processes and
cgroups. Keep the evidence and mark pending closeout if either original audit
is unavailable. Review cleanup for both terminal jobs and still-pending
consumers before retiring any shared path. Retire only explicitly identified,
rebuildable caches after checking current references, ownership, mount and
open-file state. Preserve Repo Data, model assets and qualification evidence.
