# NDNSF-DistributedInference Examples

Use the installed `ndnsf_distributed_inference.api` binding for inference.
Start the Controller and independent Providers with their own configuration.
The Requester prepares a model and calls `User.request` once per complete task.
The native runtime handles authorization, placement, dependency exchange and
result delivery.

## Install

From the repository root:

```bash
python3 -m pip install -e ./pythonWrapper
python3 -m pip install -e ./NDNSF-DistributedRepo/pythonWrapper
python3 -m pip install -e ./NDNSF-DistributedInference
```

For ONNX examples, install the model/runtime packages needed by the example
environment, such as `numpy`, `onnx`, and `onnxruntime`. The MiniNDN scripts
also assume the repository has been built and that the native NDNSF runtime can
be found by the Python wrapper.

## What Each Example Shows

```text
yolo_split/
  Two-stage ONNX Runtime inference.
  One provider runs Stage 0, another provider runs Stage 1.
  Stage 0 publishes an activation object; Stage 1 fetches it and finishes.

yolo_2x2/
  Layout-driven ONNX Runtime inference over a real YOLO model. This is a
  pipeline-sequential chunk regression by default, not a true NxM
  tensor-parallel sharding example. The same splitter also has an experimental
  YOLO Detect-scale DAG mode: one shared /Backbone role computes backbone/neck
  once, parallel /Head/Shard/* roles run detection-scale branches, and /Merge
  decodes final predictions. The example uses repo-backed dynamic provisioning:
  providers can start without local model/runtime files, then fetch the
  assigned role artifact.

pytorch_eager_2x2/
  A PyTorch-defined FC toy exported as one ONNX graph. Native deployment
  cuts the graph into four sequential roles and compares the output with
  an independent NumPy reference.
```

For a deployment-oriented ONNX path, use `yolo_split/` or `yolo_2x2/`.
Use `yolo_2x2/split_model.py --layout 3x2` when the experiment needs a custom
YOLO sequential chunk layout.
For a compact example of native sequential partitioning, use `pytorch_eager_2x2/`.

## Policy Files

The older Python deployment examples use a `*_policy.yaml`:

```text
runtime.user_identity       identity used by the client/user process
services[].users            exact users allowed to invoke each service
services[].providers        exact providers allowed to provide each service
services[].roles            model stages/shards that can be assigned
services[].dependencies     tensor/object edges between roles
services[].artifacts        model/runtime files or repo-backed artifacts
services[].input/output     request and response payload descriptions
```

Generated policies are split into:

```text
# editable deployment section
  Names, controller/group prefixes, runtime user, trust root, artifact policy.

# generated authorization summary
  Read-only summary of which users/providers can use/provide which services.

# generated model-plan section
  Services, roles, dependencies, artifacts, input/output contracts.
```

Real authorization comes from `services[].users` and `services[].providers`.
The summary is only a review aid.

Before running an example, inspect the policy:

```bash
PYTHONPATH="NDNSF-DistributedInference:$PYTHONPATH" \
python3 -m ndnsf_distributed_inference.policy \
  --config examples/python/NDNSF-DistributedInference/yolo_2x2/yolo_policy.yaml \
  --out-dir /tmp/ndnsf-di-policy-review \
  --print-summary
```

This prints user permissions, provider permissions, role coverage, artifact
coverage, and artifact-security status. `--explain` is an alias for
`--print-summary`.

## Optional GUI

Start the GUI from the repository root using the Python environment containing
the installed application and Ops packages.

```bash
"$ops_python" Experiments/NDNSF_DI_GUI.py
```

For a one-command GUI preflight and optional MiniNDN smoke:

```bash
"$ops_python" Experiments/NDNSF_DI_GUI_Minindn.py
"$ops_python" Experiments/NDNSF_DI_GUI_Minindn.py --run-minindn --case qwen06b-native --no-gui \
  --regression-arg=--deployment --regression-arg="$deployment"
```

The GUI has tabs for creating a service project, editing and validating a
policy, inspecting ONNX graph split candidates, selecting local `ndnsec`
identities, and launching example controller/provider/user processes. Its
Regression Runner can launch the installed native Qwen or YOLO regression.
Enter the frozen deployment or YOLO candidate arguments in the runner.
The direct `Controller`, `User`, and `Provider` tabs exercise Core requests
and collaboration independently of the model runtime. They
are separate because a real node may run one or more roles at the same time. It
uses the same policy format and validation logic as the command-line tools.
The role tabs also include the normal NDN certificate workflow: users and
providers generate their own key requests, the controller/root node signs those
requests, and the signed certificates are copied back and installed on the
requesting nodes.

## Submit a request

Run the [text example](spec116_user_api.py) with an installed host binding
and a native Requester configuration that declares the model key.

```bash
python3 examples/python/NDNSF-DistributedInference/spec116_user_api.py \
  --config /path/to/requester.json --model-key default
```

The example opens a `Runtime`, prepares the model with `user.prepare` and
submits a single `user.request(model, value, options=options)`. Use the returned
handle to read the result or cancel. Keep the runtime open until work drains.
For image inputs, see the [YOLO requester](yolo_2x2/user.py).

The installed `App_ServiceController` manages permissions. Each
`di-native-provider` advertises local capabilities and validates its assignment
before resolving model material from cache or Repo. See the native deployment
commands below for process ownership and cleanup.

## Running the MiniNDN Examples

Run these commands from the repository root.

For two-stage YOLO, use a frozen native MiniNDN deployment with two managed
Providers on distinct nodes. Supply the source graph from the fixture to an
`ONNX_SOURCE` component catalog and set `boundary_node` or `boundary_nodes`
to the chosen cut or the alternatives. Bind the exported input, options and
independent oracle to the Requester.

```bash
python3 examples/python/NDNSF-DistributedInference/yolo_split/split_model.py \
  --model "$weights" --input-size 32 --native-fixture --out-dir "$fixture"
sudo -E "$ops_python" Experiments/NDNSF_DI_YoloSplit_Minindn.py \
  --deployment "$deployment" --fixture "$fixture"
```

The success marker includes the application request ID and deployment receipt.

```text
YOLO_SPLIT_MININDN_OK request=... state=...
```

Four-role YOLO 2x2 with the installed requester and providers. Set `candidate`, `candidate_sha256`, and `model` to the frozen Spec 201 inputs.

```bash
sudo -E python3 Experiments/NDNSF_DI_Run_Minindn_Regressions.py \
  --case yolo-2x2 --spec201-candidate "$candidate" \
  --spec201-candidate-sha256 "$candidate_sha256" --model "$model"
```

```text
YOLO_2X2_NATIVE_REQUESTER_MININDN_OK ...
```

The PyTorch-defined FC toy uses one portable ONNX graph. Export the frozen
input and the independent NumPy reference with the graph.

```bash
python3 examples/python/NDNSF-DistributedInference/pytorch_eager_2x2/split_model.py \
  --out-dir "$fixture"
sudo -E "$ops_python" Experiments/NDNSF_DI_PyTorch2x2_Minindn.py \
  --deployment "$deployment" --fixture "$fixture"
```

Use a frozen native MiniNDN deployment with four managed Providers on distinct
nodes. The Requester catalog declares one component candidate with three
ordered `pipeline_boundaries`. Bind one turn to the exported `input.bin` and
`options.json`, and put the contents of `oracle.json` in `requester.oracle`.
The requester compares the complete output tensor. The experiment checks the
four role completions, the three dependencies and process cleanup.

```text
PYTORCH_2X2_MININDN_OK request=... state=...
```

The unified runner retains the native `yolo-2x2` candidate workflow and
`yolo-layout-local` offline export/policy checks. The Python-planned
`yolo-layout` network mode is retired:

```bash
sudo -E python3 Experiments/NDNSF_DI_Run_Minindn_Regressions.py --case all
python3 Experiments/NDNSF_DI_Run_Minindn_Regressions.py --case yolo-layout-local --layout 3x2
```

True NDNSF-DI `NxM` means `N` pipeline stages with `M` parallel shards inside
each stage. The current YOLO `--layout ROWSxCOLS` path is explicitly marked as
`pipeline-sequential-chunks` with `stage_shards_parallel=false`; it is
YOLO-specific but still uses the generic dependency executor once the policy
has been generated.

For a small fan-in correctness scaffold, the YOLO splitter can export an
experimental parallel-output prototype:

```bash
python3 examples/python/NDNSF-DistributedInference/yolo_2x2/split_model.py \
  --layout 2x2 \
  --parallel-output-shards \
  --out-dir /tmp/ndnsf-yolo-parallel-2x2
```

This produces parallel shard roles inside each stage plus a `/Merge` role.
It proves parallel activation exchange and fan-in merge correctness, but Stage0
currently duplicates YOLO backbone compute and should not be used as a
performance claim.

For the current more realistic YOLO parallel split, use the Detect-scale DAG:

```bash
python3 examples/python/NDNSF-DistributedInference/yolo_2x2/split_model.py \
  --layout 2x3 \
  --parallel-detect-scale-shards \
  --out-dir /tmp/ndnsf-yolo-detect-scale-2x3
```

For large inputs where Backbone-to-Head activation transfer dominates, use the
replicated-backbone Detect mode. It duplicates backbone/neck compute inside
each Head shard and sends only compact candidate tensors to `/Merge`:

```bash
python3 examples/python/NDNSF-DistributedInference/yolo_2x2/split_model.py \
  --layout 2x2 \
  --model yolo26n.pt \
  --input-size 640 \
  --parallel-detect-replicated-backbone-shards \
  --out-dir /tmp/ndnsf-yolo-detect-replicated-2x2
```

Or let the planner compare shared-backbone versus replicated-backbone and use
the lower estimated-latency candidate:

```bash
python3 examples/python/NDNSF-DistributedInference/yolo_2x2/split_model.py \
  --layout 2x2 \
  --model yolo26n.pt \
  --input-size 640 \
  --auto-parallel-detect-plan \
  --out-dir /tmp/ndnsf-yolo-detect-auto-2x2
```

## Native Deployment

The MiniNDN launchers use the installed Ops entry point to manage process ownership, routing and cleanup. Use the same deployment configuration to inspect the run with `ndnsf-di cluster status`.

## Dynamic Provisioning and Repo-Backed Artifacts

`yolo_2x2/` demonstrates dynamic provisioning. The controller-side deployer
publishes model shards and runtime bundles through the native `ArtifactRepositoryApi`,
then writes versioned `repoBinding` envelopes with opaque native handles and
the unchanged DI `ArtifactReference` projection. Pass that file with
`--artifact-references-file`. Providers resolve each Repo binding through
their authorized native Repo client, including when local DI cache bytes
already exist; DI cache entries are preparation files, not Repo receipts or
replicas. Inter-stage activations use NDNSF's request data path and are not
stored in Repo.

`yolo_2x2/repo_client.py --model PATH` is the direct native publish/fetch example.
Select the prepared YOLO weights explicitly. The
`plan_example.py` script only inspects the DI policy and does not create Python
Repo state or publish transient activations.

## Common Mistakes

Use `--print-summary` first if anything looks odd. Frequent mistakes are:

```text
runtime.user_identity is not listed in any service users list
provider identity is not listed in service providers
service role has no authorized provider
artifact path points to a missing file
Repo artifact binding is invalid or unauthorized for this requester
input shape or dtype disagrees with the prepared model schema
provider has can_provision=False but does not have local model shards
production trust.anchor_file is missing
```

If a MiniNDN run prints a teardown warning after an `ok=true` result, treat it
as a lifecycle cleanup warning rather than inference failure. The correctness
markers are the `... RESULT ... ok=true` lines.
