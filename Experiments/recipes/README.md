# Offline model preparation

Ordinary installation does not download model assets. The explicit Qwen CPU recipe is
`qwen3-0.6b-int4.json`. It binds the public source revision, every downloaded file, the separate
base-model Apache license, conversion tool versions, intermediate output, canonical graph,
external weights and tokenizer files. `tokenizer.json` contains the vocabulary and merges;
the standalone `vocab.json` and `merges.txt` are not inputs to this recipe.

Prepare in a dedicated host Python environment, outside runtime containers. For the supported
Python 3.8 tool environment:

```sh
python3 -m venv /path/to/model-tools
/path/to/model-tools/bin/python -m pip install --only-binary=:all: -r Experiments/recipes/model-tools-py38.txt
/path/to/model-tools/bin/python Experiments/prepare-model-assets.py \
  --recipe qwen3-0.6b-int4 --asset-root /persistent/models/qwen3-0.6b-int4-v1 --allow-download
```

The parent of `--asset-root` must already exist. The preparer estimates disk space from the
recipe's staged file sizes and the larger of the intermediate and canonical outputs. The 0.6B
recipe retains roughly 1.8 GiB of immutable model inputs and outputs. The preparer
uses one exclusive purpose lock, rejects an existing incomplete directory, and removes its own
large partial output after failure or interruption. Choose persistent model storage outside the
checkout and temporary directories. Reusing a SEALED directory rechecks all committed files and
does not download or reconvert. Keep the same root across retries; do not allocate timestamped
model copies.

For an offline source mirror, use `--source-dir DIR --offline`. `DIR` must contain the exact
paths in `sourceFiles` and the base-model `LICENSE` at its root. No other files are copied.
`--offline --allow-download` is rejected. Missing files, LFS pointers, wrong revision, changed
weights, insufficient space or failed conversion cannot produce an admissible SEALED manifest.

`qwen3-4b-q4f16.json` pins a Qwen3-4B ONNX export with separate INT4 weight files
and FP16 attention state. The same preparer verifies the raw files, rebases their
external tensor ranges into one sidecar, and verifies the final graph and sidecar
before sealing the manifest. Use `--recipe qwen3-4b-q4f16` for this pin or
`--recipe-file` to supply an explicit recipe for an inline or external ONNX export.

```sh
/path/to/model-tools/bin/python Experiments/prepare-model-assets.py \
  --recipe-file Experiments/recipes/qwen3-4b-q4f16.json \
  --source-dir /persistent/models/qwen3-4b-source \
  --asset-root /persistent/models/qwen3-4b-q4f16-v1 --offline
```

Keep the prepared package and its source files immutable. For a mirror on
the same filesystem, the preparer links verified source files into the package
and allocates space for the canonical graph and sidecar. With a mirror on a
separate filesystem, it also budgets space for the source copies.

The 0.6B asset contains two representations of the same upstream model. Its `sourceModel`
is the original inline `onnx/model_q4.onnx` for automatic ONNX inspection. `canonicalGraph` and
`canonicalWeights` are the normalized external-data representation used by TP diagnostics.
Their identities must not be substituted for one another. Historical diagnostic token fixtures
live under `tests/fixtures/qwen-tp-history`; the fresh deployment workload has its own profile.

Run the declared model checks with the actual manifest file:

```sh
python3 tests/run-checks.py --profile model \
  --asset-manifest /persistent/models/qwen3-0.6b-int4-v1/asset-manifest.json
```

The runner validates the maintained recipe and all file commitments, then passes exact role
paths to the selected native checks. A directory containing a similarly named ONNX file is
insufficient. An invalid asset is a prerequisite failure, never a skipped PASS.

Preparation verifies identities, token/KV IO, external-data ranges and INT4 block attributes.
This upstream ORT export contains fused operators outside the generic ONNX checker registry,
including `SimplifiedLayerNormalization`. Native ORT CPU execution and independent numerical
oracles qualify inference separately; the preparation receipt does not claim those results.

## Qwen4-35B-A3B GGUF

Prepare these files on the experiment machine when running the Qwen4-35B-A3B performance
experiment. Ordinary installation and native check profiles use no 35B files.
The [Unsloth GGUF repository](https://huggingface.co/unsloth/Qwen4-35B-A3B-GGUF/tree/main/UD-IQ4_XS)
supplies both `UD-IQ4_XS` shards and the
[official Qwen repository](https://huggingface.co/Qwen/Qwen4-35B-A3B) supplies the compatible
tokenizer. The model is licensed under Apache 2.0. The two shards total 32,036,540,704 bytes
(29.84 GiB). Use persistent storage and keep the source and directory cache on the same
filesystem so the cache preparer can hard-link the verified shards.

Run these commands explicitly on the host using the Hugging Face `hf` CLI.

```sh
model_root=/persistent/models/qwen4-35b-a3b

hf download unsloth/Qwen4-35B-A3B-GGUF \
  UD-IQ4_XS/Qwen4-35B-A3B-UD-IQ4_XS-00001-of-00002.gguf \
  UD-IQ4_XS/Qwen4-35B-A3B-UD-IQ4_XS-00002-of-00002.gguf \
  --revision 252c8a4e6592fd0e6e9a603f0230eb55eddcbe5c --local-dir "$model_root"

hf download Qwen/Qwen4-35B-A3B tokenizer-compat/tokenizer.json LICENSE \
  --revision c93e56b88723044caa5fb44d752795e41f7a0cc8 --local-dir "$model_root"
```

If the pinned files are available offline, place them at the same relative paths.
With the installed DI tools, verify the tokenizer and prepare the local directory cache.
The tracked manifest carries the byte counts and SHA-256 digests for the two shards and the
tokenizer digest. The preparer verifies the shards before publishing the cache entry.

```sh
ndnsf_prefix=/usr/local
gguf_manifest="$ndnsf_prefix/share/ndnsf/Experiments/recipes/qwen4-35b-a3b-ud-iq4-xs.json"
printf '%s  %s\n' acfb8b5f1aefe5b6705cb33f4bd82e0525efcd6c26658f26a15397696983262e \
  "$model_root/tokenizer-compat/tokenizer.json" | sha256sum --check -

"$ndnsf_prefix/bin/di-prepare-model-cache" \
  --gguf-manifest "$gguf_manifest" --gguf-source-dir "$model_root/UD-IQ4_XS" \
  --cache-root "$model_root/cache"
```

Use the returned `directory` as the local Provider cache entry. The explicit
`tests/minindn/run-spec282-gguf-folder.py` launcher takes that directory via `--gguf-cache-dir`,
the compatible tokenizer via `--tokenizer`, and a frozen input/output reference via
`--reference`. The launcher reads the architecture and EOS from the prepared GGUF metadata.
Use `--architecture` or `--eos-token-id` to require a specific match. The llama.cpp runner uses
the optional llama.cpp v1.1.1 SDK
(`1579b02545274244eb159d204218d8dfab37baf0`). Pass `--llama-prefix=/path/to/llama-sdk` to Waf
or after `--` in `install_ndnsf_stack.sh` when installing the GGUF runner.

For independent greedy text requests on the qualified RTX 2080 Ti setup, prefer
Strata for Qwen4-35B-A3B OneProvider. Select the pinned Strata deployment with
`--strata-profile /path/to/profile.json --backend cuda --keep-model-resident`.
Prepare the runtime, converted trunk, expert pack and profile before launching
the experiment. The
`ndnsf-di-gguf-strata-profile-v1` document contains the original folder
`sourceDigest`, the complete `arguments` array, and `files` entries with
relative `path`, `bytes` and SHA-256 `digest`. Store the files beside the
profile and use `{root}` in their argument paths. Set the argument after
`--ple-gguf` to `{ple}` so the Provider resolves the already verified PLE
shard from the original model directory. The launcher binds the profile
digest to each selected role. Prepare an independent token
reference with the same Strata artifacts and arguments, and include the
installed tokenizer's input bundle for that prompt.

To build the pinned Strata engine on another host, use the same source and
build scripts as expert parallelism. This example targets an H100 with CUDA
12.8, GCC 12, CMake 3.24 or newer and Ninja. Set `--arch` for the target GPU.

```sh
bash Experiments/qwen4-ep/prepare-strata-source.sh --destination /path/to/Strata
bash Experiments/qwen4-ep/build-strata-ep.sh --source /path/to/Strata \
  --build /path/to/strata-build --cuda /usr/local/cuda-12.8 --arch 90-real
```

OneProvider uses ordinary `--serve`. For Strata PP-2, add `--cut 20` to
`tests/minindn/run-spec282-gguf-folder.py` for a 20/20 split. The Provider
supplies the layer range for each process. Include `--serve --spec 2
--prefill 512` in the profile and leave the range flags out. Both
hosts need the complete files. Each executes its assigned layers, and NDNSF
exchanges prefill activations, decode boundaries and selected tokens. Use
`--short-read 0` in the reference to match batched prefill on short prompts.

For a PP-2 MiniNDN transport comparison, use `--nfd-face-protocol tcp` and
`--nfd-face-protocol udp` with the same model, layer split, stage runtime, and
protection settings. TCP is the default. The option selects the transport
between the temporary forwarders. Record prefill and decode separately because
the workloads exercise different packet sizes and transfer patterns.

## Qwen3.6-27B prepared export

`qwen36-27b-fp16-text.json` binds the existing text-only FP16 export,
its external weights, tokenizer, upstream configuration, and license.
Use the matching pre-exported files when sealing this manifest on Tiger.
The recipe describes their exact identities and the text position transform.

For the CPU INT4 experiment, use the text weights of
[Qwen/Qwen3.6-27B](https://huggingface.co/Qwen/Qwen3.6-27B/tree/6a9e13bd6fc8f0983b9b99948120bc37f49c13e9)
(Apache-2.0). Keep the snapshot, its license and private outputs on the same filesystem.
Verify each shard against its upstream SHA-256. Use NumPy 1.24.4, ONNX 1.17 and the
installed ORT 1.26 CPU build. The export records source and output digests in
`recipe.json`. Set `prompt` to the JSON output of `ndnsf-di-tokenize-input`.

```sh
umask 077
tool=/usr/local/share/ndnsf/Experiments/prepare-qwen-hybrid-int4.py
revision=6a9e13bd6fc8f0983b9b99948120bc37f49c13e9
python3 "$tool" --checkpoint "$snapshot" --output "$work/int4"
tokens=$(python3 -c 'import sys,json; print(*json.load(open(sys.argv[1]))["tokenIds"])' "$prompt")
python3 "$tool" --profiles "$work/int4" --output "$work/qualification" \
  --repository Qwen/Qwen3.6-27B --revision "$revision" --tokenizer "$snapshot/tokenizer.json" \
  --memory-mib 98304 --disk-mib 90000 --qualification --new-tokens 32 --tokens $tokens
```

Use the generated local profile and sealed asset manifest with offline deployment
preparation. For qualification run one request with `cluster up --timing` and check
the deployment state with `di-two-provider-oracle --model-reference --require-multi-token`.
Repeat profile generation into a fresh directory without `--qualification` for four
independent requests with sample capture disabled.

## Wired Repo original-packet restart

Use the installed `ndnsf-repo-file-benchmark` target and Ops wheel. Prepare a private
`qwen06b-wired-star-tp-cpu` deployment with the installed preparation command. This provides
the Requester, Repo and control identities and `Experiments/Topology/spec270-wired-star.conf`
(1 Gbit/s and 0.25 ms per link). The Repo benchmark launches the preparation projection of the
deployment and performs file I/O. Generate the input in the private work root:

```sh
repo_file_bytes=${repo_file_bytes:-500000000}
input_sha256=$(python3 - "$work_root/repo-input.bin" "$repo_file_bytes" <<'PY'
import hashlib
import sys

total = int(sys.argv[2])
assert total in (500_000_000, 20_000_000_000)
block_size = 1 << 20
digest = hashlib.sha256()
with open(sys.argv[1], "xb") as file:
    for index, offset in enumerate(range(0, total, block_size)):
        block = hashlib.shake_256(b"NDNSF Spec 271 recovery fixture v1" +
                                  index.to_bytes(8, "big")).digest(min(block_size, total - offset))
        file.write(block)
        digest.update(block)
expected = {
    500_000_000: "78368e90250b5865c0e7ca1fa7d922bcea90ad0ae85a65f30d10610733abbb6d",
    20_000_000_000: "b50b9ef4fe6ae99494d4047405739a9e5df11eb5f1b3c199d52a8067c3c1c1db",
}
assert digest.hexdigest() == expected[total]
print(digest.hexdigest())
PY
)
```

Generate two configs with `ops.deployment_config.preparation_deployment`. Give them distinct
`deployment_id` values and keep the same `storage.repo_root`, topology and credentials.
Place the Repo on `provider1` so that its traffic to and from the Requester crosses the router.
The Requester fixture provisions an EC signing key and an RSA encryption key.
The default selects an available ECDSA signing certificate for the Producer's
manifest root, then RSA if no local EC signer is available. When choosing an explicit Producer
certificate, use the same `--signing-certificate` in both phases. Put the reference in
the private work root.

This file benchmark always requires a signed segment manifest. A failed signature or
authorization check ends the operation. For existing signed packet sets whose recovery
index requires the first original packet name, the Repo API retains per-packet verification.
DI stored-model handles use their own signed Producer proof and digest chain. Neither
compatibility path counts as a segment-manifest benchmark.

```sh
/usr/bin/python3 -I - "$work_root/deployment.json" <<'PY'
import json
from pathlib import Path
import sys

from ndnsf_di_launcher import _bind_package_root
_bind_package_root()
from ndnsf_distributed_inference.ops.deployment_config import preparation_deployment

source = Path(sys.argv[1]).resolve(strict=True)
for phase in ("write", "read"):
    config = preparation_deployment(json.loads(source.read_bytes()))
    config["deployment_id"] += "-" + phase
    repo = next(actor for actor in config["actors"] if actor["kind"] == "repo")
    repo["node"] = "provider1"
    repo["resources"]["cpus"] = 5
    with source.with_name("repo-" + phase + ".json").open("x") as output:
        json.dump(config, output, sort_keys=True)
PY
write_config="$work_root/repo-write.json"
read_config="$work_root/repo-read.json"
```

```sh
sudo -n /usr/local/bin/ndnsf-di cluster benchmark-repo --config "$write_config" \
  --phase write --file-bytes "$repo_file_bytes" \
  --reference "$work_root/reference.json" \
  --source "$work_root/repo-input.bin" --expected-sha256 "$input_sha256"
sudo -n /usr/local/bin/ndnsf-di cluster benchmark-repo --config "$read_config" \
  --phase read --file-bytes "$repo_file_bytes" \
  --reference "$work_root/reference.json" \
  --expected-sha256 "$input_sha256"
```

The write creates an exclusive reference. Before fetching groups, the independent reader
checks the group sizes and the SHA-256 of the ordered group digests. It compares each
group's original wire digest, wire length and payload length with the retrieved packets,
then verifies the reconstructed file against the supplied SHA-256. Keep the reference private.
Its internal checksum detects inconsistency and cannot authenticate a replacement reference.
Record the installed binary and wheel identities,
topology and config digests, both Repo PIDs, complete native records, and nonforced cleanup.
Use one write and read as a restart check. A throughput comparison additionally needs repeated
matched trials and bare NFD replay of the same original wire in each applicable direction.

For the default 500 MB throughput gate, use the same preparation projection with a fresh
Repo root and deployment ID. Omit `--phase`, `--reference`, `--signing-certificate` and all
tuning options so the benchmark runs both directions. Set `NDNSF_REPO_BENCHMARK_EVIDENCE`
to the resulting directory containing `configuration.json` and `repo-file-statistics.jsonl`.
Run `python -m pytest -q tests/minindn/test_repo_benchmark.py` from the checkout. The profile
check uses the fixture digest above, automatic signer selection and default manifest settings.
The two speed checks account for every group and require at least 400 Mbps each. Older
reports without the signer selection and INSERT mode cannot establish the default profile.

To apply the same thresholds across a Repo restart, set `NDNSF_REPO_BENCHMARK_EVIDENCE`
to the staged write directory and `NDNSF_REPO_BENCHMARK_READ_EVIDENCE` to the staged read
directory. Keep both `repo-file-process-statistics.jsonl` files. Use one MiniNDN host
and the same frozen deployment except for the deployment ID. The test checks that the
Repo PID changed and that both sequences of original packet digests match the writer's
reference record. A process restart can still benefit from the OS page cache.

For the local 20 GB test, set `repo_file_bytes=20000000000` before generating the input.
Reserve space for the dense input and its original-wire Repo store. Set
`storage.repo_root` in both configs to a new private directory for this trial.
Allow `--timeout 1800` for each phase. For the tuned long run, use the default segment size
with write windows `manifest-fetch-window=20` and `manifest-source-window=24`,
`request-timeout-ms=5000`, and `manifest-spool=bounded-memory`. Set read-side
`manifest-spool=file` and `cache-bytes=1`; the read opens the written store in a separate
Repo process. The 1-byte limit applies to the Repo's object cache. Record the Repo process's
`read_bytes` delta to show whether Linux charged storage reads to that process.
Use durable group completions and verified retrieval events to report throughput for each
cumulative 5 GB interval, measured from the native phase start. Keep the Repo RSS samples
for the same intervals when investigating a slowdown as the store grows.
After every trial, verify both deployments have stopped, retain the reports, and remove the
trial's private Repo store and generated source. A new write trial uses a fresh private store.

To isolate the effect of the host page cache, run two reads of the same private store with
distinct deployment IDs and Repo processes. After the writer exits, sync the trial's regular
Repo files, then advise `POSIX_FADV_DONTNEED` on those files. Verify page residency with
`mincore` before launching the first read and again before the second read. Capture Repo
`read_bytes` at `before-requester` and `after-requester` in the process statistics. The first
sample includes startup inventory verification, which can populate the page cache before
the Requester starts. Report startup and native read times separately. Keep the store only
until both reads finish, then apply the per-trial cleanup above.

The [Repo defaults](../../NDNSF-DistributedRepo/README.md#default-repo-concurrency-and-storage)
use five commit slots, compact INSERT, 7,000 B segments, 3,840 segments per group,
four reads sharing 64 Interests and targeted Owner claims. Reserve at least five CPUs
for the Repo actor to use all five default handlers. Leave the Repo actor's manifest
options unset. New writes accept only 7,000 B segments. To read an existing
8,400 B reference, pass `--manifest-segment-bytes 8400` on the independent read.

For the split-core comparison, pass
`--cpu-placement Experiments/profiles/repo-wired-star-split.json` to both Repo and NFD
commands. The launcher checks the actual native process affinities against this map.
The bare replay uses the first CPU of each endpoint's list for its corresponding thread.
To measure disk-only spooling, set the writer Repo actor's `manifest-spool` to `file`.
Run `--timing` separately from
the throughput samples to capture source fetch, spooling and durable confirmation events.

The native file benchmark uses signed manifest authentication on MiniNDN and
Tiger. A failed signature, authorization or manifest check terminates the operation.
For original packets that cannot use a manifest, the Repo API retains full
per-packet verification. The file benchmark does not switch to that path.
Use a signed-manifest reference for the independent read. On Tiger, set
`operation` to `repo-benchmark`. Put any client overrides in `repo_benchmark`. Use the CLI option names without the leading
`--` and string values. Keep the Repo server settings on its actor. The
allocation passes each option to its applicable native phase and permits a CLI option
only if it matches the frozen configuration. Set `bytes` to 500000000 or 20000000000
and `repetitions` to one or three. Each round restarts the Repo after the write and
performs two reads with fresh clients. Record per-phase goodput and
the host interface MTU alongside MiniNDN results.

For the Slurm benchmark, omit `storage.repo_root` to use
`/tmp/ndnsf-repo-<deployment_id>` on the Repo node. Tiger mounts the job's NVMe
there. The same allocation reopens this directory after the Repo restart.
Slurm reclaims the contents on exit. Explicit roots take precedence, including
a durable `/project` root when another job must read the packets. Keep
`storage.cache_root` and evidence under `/project`. Other deployments require
an explicit Repo root. To run the deterministic
fixture there, set `repo_benchmark.source_recipe` to `"shake256-v1"`, reserve
a fresh absolute `source` path under `/tmp`, and provide the expected size and
SHA-256 above. Run the frozen deployment with `ndnsf-di cluster up`. The
allocation prepares and checks the file on the Requester node before starting
the native roles. Use the same input digest when comparing throughput.

Build and install the Waf target `ndnsf-nfd-wire-benchmark` from the same candidate. After
stopping the Repo, replay a complete group from its filesystem store through the same topology.
Run once per direction with the same CPU placement as the Repo samples. The default uses the host's
unrestricted CPU placement, three 10 s steady samples and windows 16 and 32.

```sh
sudo -n /usr/bin/python3 -I Experiments/run-nfd-wire-benchmark.py \
  --config "$write_config" --reference "$work_root/reference.json" \
  --store "$repo_root/repo.sqlite.store" --direction write --output "$work_root/nfd-write"
sudo -n /usr/bin/python3 -I Experiments/run-nfd-wire-benchmark.py \
  --config "$read_config" --reference "$work_root/reference.json" \
  --store "$repo_root/repo.sqlite.store" --direction read --output "$work_root/nfd-read"
```

The digest and size in the write reference identify the original-wire file. Replay checks each
returned packet byte for byte with NFD caching disabled. The result includes all attempts and
only reports a sustained median for windows whose entire sample set completed without errors.
Add `--repo-forwarding-hint` to match the Repo transfer's Interest routing. Write replay
uses the Writer identity and read replay uses the Repo identity. The selected hint is
recorded in the result and verified at the replay sender.
Use `--samples 1 --seconds 1 --windows 16` for a connectivity check.
Use `--group N --groups 4` to replay four consecutive complete groups starting at group `N`.
The groups must share a publication prefix, and each original-wire file is checked against its
own reference. Keep the window, direction, placement and topology fixed when comparing the
single-group and four-group working sets.

## UAV multi-camera tracking assets

`uav-multicam-tracking.json` declares the detector checkpoint and three view clips that
`Experiments/UAV/run_multicamera_tracking_demo.py` consumes. It records both HuggingFace
revisions, every file's byte count and SHA-256 (taken from the repository's LFS object ids),
and the LICENSE role.

Download and verify them into one directory, then pass it explicitly:

```bash
python3 - <<'PY'
import json, urllib.request, hashlib, pathlib
recipe = json.load(open("Experiments/recipes/uav-multicam-tracking.json"))
root = pathlib.Path("/persistent/models/uav-multicam-tracking-v1"); root.mkdir(parents=True, exist_ok=True)
for source in recipe["sources"]:
    target = root / source["file"]
    if not target.is_file():
        urllib.request.urlretrieve(source["url"], target)
    digest = hashlib.sha256(target.read_bytes()).hexdigest()
    assert digest == source["sha256"], (source["file"], digest)
print("verified", len(recipe["sources"]), "files in", root)
PY

python3 Experiments/UAV/prepare_vehicle_detector.py \
  --checkpoint /persistent/models/uav-multicam-tracking-v1/3UAVs_YOLOv8n.pt \
  --checkpoint-sha256 c51091c489af103ab641c3db0580231b1ed622bfa1f95694ef0fa59607ff1117 \
  --output /persistent/models/uav-multicam-tracking-v1/3UAVs_YOLOv8n.onnx

python3 Experiments/UAV/run_multicamera_tracking_demo.py \
  --source /persistent/models/uav-multicam-tracking-v1 \
  --model /persistent/models/uav-multicam-tracking-v1/3UAVs_YOLOv8n.onnx \
  --license Apache-2.0 --output-dir "$RUN_DIR" --prepare --preflight --headless
```

The default model path is `3UAVs_YOLOv8n.onnx` under `NDNSF_SPEC191_ASSET_ROOT`.
Keep the checkpoint for reproducible preparation and the ONNX digest for deployment evidence.

These clips carry no synchronized GPS/IMU or camera calibration truth. A run over them keeps
`acquisitionKind=simulated` and `accuracyQualification=unvalidated`; it exercises the tracking
lifecycle, not detection or association accuracy.

## Wan2.1 prompt and tensor metadata

`wan2.1-t2v-14b-metadata.json` pins the Wan release's DiT shard index and two tokenizer
files. Resolve each listed file below
`https://huggingface.co/<repository>/resolve/<revision>/` into an explicit host asset
root and check the recorded size and SHA-256. The native Requester tokenizer uses
`tokenizer.json`. The independent oracle uses `spiece.model`. For the six
`safetensors_header_ranges`, request only each listed inclusive byte range. Require HTTP
206 and a matching `Content-Range` (including `full_bytes`) before consuming the response.
Verify the header SHA-256. The intervals end at the SafeTensors JSON header and exclude
tensor payloads. The same recipe pins UMT5 and VAE tensor descriptors. With the checkpoint
tool environment, run `tests/fixtures/wan-video/prepare-wan-pytorch-metadata.py --output
"$asset_root"` to recover them through bounded HTTP ranges and PyTorch meta tensors.
For the native metadata selector, copy the pinned recipe to `"$asset_root/recipe.json"` and
set `NDNSF_DI_WAN_CHECKPOINT_METADATA_ROOT="$asset_root"` before selecting
`WanSourceLayout/Wan21Umt5CheckpointBindsTwoLayersAndRunsSplitEntries`. This check runs numerical
inference on the tiny fixture and only plans the production shape.

For raw positive and negative prompt strings, install the pinned host tools from
`wan2.1-text-tools-py38.txt` in a dedicated Python 3.8 environment. Apply Wan's text
cleaning once, before submitting the prepared config to the native Requester. Keep
both configurations in the same directory so relative paths still resolve.

```sh
"$host_python" Experiments/prepare-wan-prompts.py --input raw.json --output prepared.json
"$host_python" tests/fixtures/wan-video/prepare-wan-token-reference.py \
  --asset-root "$asset_root" --output "$run_root/wan-tokens.json"
NDNSF_DI_WAN_TOKENIZER_FILE="$asset_root/google/umt5-xxl/tokenizer.json" \
NDNSF_DI_WAN_TOKEN_REFERENCE="$run_root/wan-tokens.json" \
  "$build_root/model-contracts" \
  --run_test=WanSourceLayout/WanTokenizerPadsBothPromptsAndKeepsEosWhenTruncating
```

The Wan UMT5 and VAE releases use PyTorch ZIP state dicts. On a Python 3.11 host, install
`wan2.1-checkpoint-tools-py311.txt` with the official PyTorch CPU wheel index. Pass
the SHA-256 of the input archive and a fresh output path. The converter maps the source
on CPU, validates the tensor descriptors, and writes FP32 in 1 MiB windows.

```sh
"$checkpoint_python" Experiments/prepare-wan-checkpoint.py \
  --input "$input_pth" --source-sha256 "$source_sha256" --output "$output_safetensors"
"$checkpoint_python" tests/fixtures/wan-video/prepare-wan-checkpoint-fixture.py \
  --output "$run_root/wan-conversion"
NDNSF_DI_WAN_CONVERTED_CHECKPOINT="$run_root/wan-conversion/fixture.safetensors" \
  "$build_root/model-contracts" --run_test=WanSourceLayout/SafeTensorsCheckpointBindsDisjointWanPatchRanks
```

Compile each FP32 checkpoint to a normal ONNX source catalog with the installed
native tool. Provide a fresh destination within an existing parent directory.

```sh
"$prefix/bin/di-prepare-wan-checkpoint" "$request_json" "$component_output"
```

The request uses schema `ndnsf-di-wan-checkpoint-preparation-v1` with these fields.

| Field | Contents |
| --- | --- |
| `component` | `umt5`, `dit`, or `vae` |
| `shards` | Map of archive labels to `{file, bytes, digest}`. Use `sha256:<hex>` and resolve file paths from the request directory. |
| `index` | The same file descriptor for the verified SafeTensors index. Required for multiple shards. Labels match the index's `weight_map`. |
| `stages` | Ordered `{id, roles}` entries. For a single Provider baseline give one stage with one role. For TP give one stage with two roles. For PP give two stages with one role each. DiT also accepts one serial and one two-role stage in either order. |
| `geometry` | UMT5 requires `text_tokens`, `score_bytes`, and `prefix_layers` for PP. DiT requires `grid` with `frames`, `height`, `width`, and `padded_tokens`, plus `heads`, `text_tokens`, `video_key_tile`, `text_key_tile`, `score_bytes`, `rotary_bytes`, and `prefix_blocks` for staged layouts. The grid counts patch positions. VAE requires latent `height`, `width`, `latent_frames`, `key_tile`, `score_bytes`, `latent_mean`, and `latent_inverse_std`. |
| `catalog` | The maintained ONNX source catalog template with model identity, source and publication names, recipe limits, input contract, and resource limits for the requested roles. |
| `max_exact_bundle_bytes`, `timeout_ms` | Exact activation tiling budget and the offline preparation deadline. |

Use the official DiT SafeTensors index and shards directly. Use the converted
FP32 SafeTensors file for UMT5 and VAE. The native command verifies the checkpoint
digests, compiles the selected layout, checks the catalog against the compiled
source, and atomically writes `catalog.json`, `model.onnx`, and the weight
sidecar. The normal StoredModel preparation path consumes that catalog.
The VAE binder reads the checkpoint output projection to select the three-channel
Wan2.1 decoder or the packed twelve-channel Wan2.2 decoder. The latter validates
its grouped upsample blocks and emits RGB through spatial unpatchify. Each
variant retains the same canonical catalog and external slice publication path.
For generation, set `wan_generation.vae_spatial_stride=16` for the Wan2.2
decoder and `frames_per_second=24` for the 5B profile. Existing generation
configurations default to stride 8. Output shape and Response byte admission
use the selected stride before submitting the first inference request.

## Wan2.2 TI2V 5B experiment inputs

`wan2.2-ti2v-5b-metadata.json` pins the original DiT shards, UMT5, VAE,
tokenizer, VAE normalization and independent VAE source revision. Download the
listed model files from its `repository` at its `revision`, verifying each length
and SHA-256. Convert the VAE with `prepare-wan-checkpoint.py` to the recipe's
`converted_vae.file`; convert UMT5 through the same host tool. Use original FP32
DiT shards directly. These are explicit experiment assets, outside ordinary tests.

Generate one request per component and layout, then invoke the existing native
preparer. The generator only writes configuration; C++ verifies weights, lowers
operators, creates the layout and admits the catalog. `single`, `tp`, `pp`,
`pp-tp` and `tp-pp` share model content identity; their immutable source identities
also bind the stage layout, Exact budget and implementation. Converted UMT5
uses the pinned `converted_umt5` file under the same asset root. Resource fields
are conservative declared ceilings, not measured usage or proof of deployment capacity.

The checkpoint recipe caps each inter-Provider tensor bundle at 28,672,000 B
including framing. This allows at most 4,096 source segments at the default
7,000 B payload size. The same bound fits the 7,600 B Tiger profile. The cap
contributes to the immutable source identity.

```sh
python3 Experiments/prepare-wan22-checkpoint-request.py \
  --asset-root "$asset_root" --component vae --layout single \
  --frames 25 --width 320 --height 320 \
  --requester-prefix /spec271/wan22/requester --service /spec271/wan22/infer \
  --output "$run_root/vae-request.json"
"$prefix/bin/di-prepare-wan-checkpoint" \
  "$run_root/vae-request.json" "$run_root/vae-single"
```

At 24 fps, these 25 frames play for about 1.04 seconds. For the original
15-second stress workload, prepare the DiT and VAE catalogs at 361 frames and
pass the same geometry to the workload generator. At 361 frames, 320×320 fits
the complete FP32 Response bound and 1280×704 exceeds it.

After a Tiger clip completes, use a Slurm GPU allocation to run the independent
PyTorch reference on the recorded stage inputs. Use the pinned Python 3.11
reference dependencies and the PyTorch 2.6.0 CUDA wheel in the host environment.
The output binds the clip manifest and the workload. The native oracle checks
all stages, actual role placement, NDN delivery, and the RGB24 file with the
same FP32 tolerance as the closed-loop comparison. Keep the closed-loop
reference and its original result using the existing `--reference` invocation.

```sh
"$checkpoint_python" Experiments/prepare-wan22-video-reference.py \
  --device cuda --asset-root "$asset_root" --workload "$run_root/workload.json" \
  --initial-latent "$run_root/initial.raw" --initial-receipt "$run_root/initial.json" \
  --native-clip "$clip_dir" --output "$run_root/same-input-reference"
"$prefix/bin/di-wan-video-oracle" --deployment-state "$operation_json" \
  --conditioned-reference "$run_root/same-input-reference/reference.json" \
  --workload "$run_root/workload.json" --initial-latent "$run_root/initial.raw"
```

The historical real-weight CPU VAE receipt used a separate nine-frame 32×32
source, prepared with `--frames 9 --width 32 --height 32`. To identify its inputs,
see `vae_reference.file` from its fixed source repository/revision at
`"$asset_root/vae2_2-reference.py"`. The host reference checks its identity,
strictly loads the original checkpoint, and writes deterministic nonzero input
and FP32 RGB. The installed native oracle executes the production CPU runner and
checks every output value, shape and reference digest. It fails on missing or
incomplete comparisons. The commands below document how the archived receipt
was produced. Use the tiny MiniNDN model for current CPU correctness checks.

```sh
"$checkpoint_python" Experiments/prepare-wan22-vae-reference.py \
  --asset-root "$asset_root" --model "$run_root/vae-nine/model.onnx" \
  --output "$run_root/vae-reference"
"$prefix/bin/di-wan-checkpoint-oracle" "$run_root/vae-reference/oracle.json"
```

The corresponding historical DiT and UMT5 receipts used the host environment from
`wan2.2-reference-tools-py311.txt`. Fetch each `network_reference.sources` file
from its fixed repository revision to its `local_file` beneath the asset root;
the driver verifies every source length and SHA before import. Prepare the DiT
catalog with nine frames at 32×32, and UMT5 with its normal 512 input slots.

```sh
"$reference_python" Experiments/prepare-wan22-network-reference.py \
  --component dit --asset-root "$asset_root" \
  --model "$run_root/dit-nine/model.onnx" --output "$run_root/dit-reference"
"$prefix/bin/di-wan-checkpoint-oracle" "$run_root/dit-reference/oracle.json"
```

Use `--component umt5` with the UMT5 catalog for the encoder check. This runs
the original encoder on controlled token IDs, independently of tokenization.
The DiT host reference replaces its CUDA-only attention call with FP32 PyTorch
SDPA MATH, preserving key lengths and masking. The unused CUDA wrapper class is
omitted when importing T5; encoder arithmetic remains unchanged. This qualifies
the declared CPU FP32 reference, not official BF16 CUDA equivalence.

The native oracle is an ordinary installed DI diagnostic from `examples/`,
available without enabling the test targets. Inputs support `float32`, `int64`
and `bool`; omitted dtype retains the earlier float32 format. Input and reference
sizes and digests are checked before creating a model session. Its
`factory_create_s` and `execute_s` fields separate factory creation from execution.
These commands describe archived CPU diagnostics. The current real-weight
qualification uses Tiger CUDA.

The historical real-weight MiniNDN recipe binds three prepared catalogs explicitly. Each
catalog must carry the native `preparation_facts` and match the requester
namespace. The host generator does not recompute plans or candidate identities.

```sh
python3 Experiments/prepare-wan22-video-workload.py \
  --asset-root "$asset_root" --umt5-catalog "$umt5_catalog" \
  --dit-catalog "$dit_catalog" --vae-catalog "$vae_catalog" \
  --frames 25 --width 320 --height 320 --steps 50 \
  --namespace /spec271/wan22 --mode single --output "$workload_json"
python3 tests/minindn/prepare-wan-video-run.py \
  --prefix "$prefix" --checkpoint-workload "$workload_json" \
  --namespace /spec271/wan22 --mode single --exact-packet-disk-mib 131072 \
  --tensor-segment-bytes 7600 --output "$run_root"
```

The Spec271 qualification workload runs on Tiger GPUs. It uses 25 frames at
24 fps, 320×320, 50 UniPC steps, shift/guidance 5 and seed 0. Its prompt is
`NDN distributed inference`. Prepare DiT and VAE with the matching
`--frames 25 --height 320 --width 320` options. The CLI's 361-frame default
remains available for long-sequence stress experiments. For CPU correctness
checks, use the generated tiny Wan fixture on MiniNDN. On Tiger, use the
full qualification geometry with `--steps 1` for the first GPU trial.
Prepare all components for the requested layout;
the native Requester validates geometry and placement before execution.
The launcher keeps shared graph/weight files read-only, writes secondary
configs under the run root and supports its existing `--warm-from` flow.
Distributed checkpoint configurations use the existing 16,384-segment
request limit to admit large VAE edges.

For Slurm deployments with node-local weights, set `platform.source_cache_payloads`
to the same absolute path on each participating node. Stage the graph and weight
files under its `sha256/<first-two-hex-digits>/<sha256>` directory. The launcher
binds that directory read-only to the existing source cache's `payloads` path
for the Requester and Providers. The deployment root still holds the shared
source identity and native artifact records. Put the clip output on the
Requester's local filesystem when the shared mount lacks atomic no-replace rename.

`runner-cache-entries` is a Provider parameter that bounds retained live
runners independently of `artifact-cache-entries`. The default is eight. A
sequence that loads UMT5, DiT and VAE on one GPU can use one runner slot to
release the previous component after the next runner is published. Budget each
role against measured device usage and verify repeat admission on the target GPU.
Large cache limits express accounting ceilings.
Use the installed `ndnsf-di cluster check/up/status/down` entry points and retain
the actual configuration, artifact ledger, outcomes and cleanup receipts.
Prepare and run the private work root as the same user; MiniNDN requires root
for network namespaces, and the launcher checks ownership of its operation files.

The archived multi-day MiniNDN CPU stress configuration used
`requester.wan_generation.timeout_ms=259200000` and `cluster up --timeout 259200`.
This was the total run deadline in seconds. Individual requests, grants and
assembly had independent limits.

After the installed C++ oracle verifies the completed clip, a host FFmpeg can
package its RGB24 frames as a playable MP4. Keep the raw frames and manifest as
the numerical authority: H.264 with YUV420 conversion is a presentation copy.
Run `python3 Experiments/export-wan-clip.py CLIP NEW_DIRECTORY` to package the
MP4, a frame contact sheet and the FFmpeg receipts together. Add `--verify-trace`
when the complete native trace is available. The presentation receipt records
the checked source digest and whether the trace files were verified.
Set `wan_width`, `wan_height` and `wan_frames` from the manifest's `width`,
`height` and `frames` fields. Calculate the shell variable
`wan_fps = time_base[1] / (time_base[0] * ticks_per_frame)`. Do not infer them
from the filename. The CPU application workload requires 320×320, 25 frames and 24 fps;
the tiny regression has its own geometry and rate.

```sh
"$wan_ffmpeg" -nostdin -hide_banner -n -f rawvideo -pixel_format rgb24 \
  -video_size "${wan_width}x${wan_height}" -framerate "$wan_fps" \
  -i "$wan_clip/frames.rgb24" -frames:v "$wan_frames" -an \
  -c:v libx264 -threads 2 -preset fast -crf 18 -pix_fmt yuv420p \
  -movflags +faststart "$wan_output.partial.mp4"
"$wan_ffprobe" -v error -count_frames -show_streams -show_frames \
  -select_streams v:0 -of json "$wan_output.partial.mp4"
```

Check the source length and SHA against the manifest before encoding. Require
H.264/YUV420, the declared dimensions, exactly `wan_frames` decoded frames,
`avg_frame_rate == wan_fps`, and
`stream.duration_ts * stream.time_base == wan_frames / wan_fps`. Use rational
arithmetic rather than the rounded decimal `duration` string. For every
display frame `i`, require `best_effort_timestamp * stream.time_base == i / wan_fps`
using rational arithmetic. Publish the final filename without replacing an
existing file only after these checks. Preserve the command, tool identity,
source/output hashes and probe result with the existing experiment receipt.

The presentation path was checked with Ubuntu `ffmpeg`, `libavdevice58` and
`libavresample4` version `7:4.2.7-0ubuntu0.1`, downloaded with `apt-get download`,
verified against the package index SHA-256 and extracted with `dpkg-deb -x` to an
isolated host tool directory. The other matching FFmpeg libraries were already
installed. No system libraries or inference dependencies were changed. If using
this isolated layout, set `LD_LIBRARY_PATH` to its `usr/lib/x86_64-linux-gnu` only
for the FFmpeg/ffprobe children. A successful tiny packaging check does not
qualify a real checkpoint run.

## DeepSeek V4.1 Flash 1214 Q1_M GGUF (Spec 291)

The explicit text-only 1214 source is
`deepseek-v41-flash-1214-q1m-gguf.md` with the resumable downloader
`download-deepseek-v41-flash-1214-q1m-gguf.sh`. It records the frozen Unsloth
revision, five `UD-IQ1_M` shards, the official tokenizer/config identities and
the local prepared-cache procedure. `prepare-deepseek-gguf-cache.py` stages both
roles from a requester catalog, verifies them from a fresh process, records a
receipt and only then optionally retires the source shards.
`render-deepseek-v41-flash-1214-q1m-profile.py` renders the local MiniNDN
profile either from that cache requester or directly from material index,
role index and metadata paths, plus source manifest, tokenizer and frozen input
bundle; the profile is consumed by `prepare-gguf-pipeline.py`.
`run-deepseek-v41-flash-1214-q1m-reference.sh` invokes the pinned llama.cpp
b11870 CPU runner for the independent prompt-token oracle.
`verify-deepseek-v41-flash-1214-q1m.py` compares the first/repeat MiniNDN
outputs with that reference and records the token-comparison receipt.
`report-deepseek-v41-flash-1214-q1m-retention.py` records retained cache
files, source retirement and filesystem free bytes for cleanup evidence. Q1_M is a mixed dynamic quantization; the
native CPU tensor-type census and mappings are part of Spec 291. It is not a
default install input; model acquisition and stage/qualification must select
this recipe explicitly.

## DeepSeek V4.1 Flash 1017 GGUF (Spec 273)

The explicit text-only source is
`deepseek-v41-flash-1017-gguf.md` with the resumable downloader
`download-deepseek-v41-flash-1017-gguf.sh`. It records the frozen HF revision,
six `IQ2_XXS`/Engram file identities and the Tiger target path. It is not a
default install input; full execution/staging must select this recipe explicitly.

<a id="qwen-routing"></a>
## Train and use the Qwen3-0.6B-INT4 routing adapter

This recipe learns a private codebook from Chinese service requests. A means translation,
B summarization, C text recognition and D object detection. The prompt lists the four
letters without their meanings. A prediction selects one service by comparing the next-token
scores for A through D. The test also measures the top token across the whole vocabulary.

Prepare the pinned Qwen asset with the model-tools environment above. Use a CPU Waf tree with
examples, tests, ONNX and ONNX Runtime enabled. Build the offline host tool and use the matching
installed DI library, applications and test probe for MiniNDN. Keep the work root outside the
source tree and the preparation directory. Use new paths for the preparation and export.

```sh
scripts/build-safe.sh build --targets=qwen-lora-forward
PY=/path/to/model-tools/bin/python
MODEL=/persistent/models/qwen3-0.6b-int4-v1
PREFIX=/path/to/installed/prefix
HOST=$(mktemp -d)
DATA="$HOST/prepared"
RUN=/var/lib/ndnsf-experiments/qwen-routing
ADAPTER="$HOST/routing"
umask 077
qwen_routing() {
  OPENBLAS_NUM_THREADS=1 LD_LIBRARY_PATH="$PWD/build" "$PY" -B Experiments/recipes/qwen-lora.py \
    --asset-root "$MODEL" --forward "$PWD/build/qwen-lora-forward" "$@"
}
qwen_routing prepare --data-dir "$DATA"
sudo python3 -B Experiments/NDNSF_DI_InstalledTraining_Minindn.py \
  --prefix "$PREFIX" --providers 2 --dataset qwen --data-dir "$DATA" \
  --actor-log '*=INFO' --check-progress --work-root "$RUN" --keep-work-root
```

After both verification and evaluation pass, copy just the manifest and the three result
files from the private run to the host. Export checks the training result against its
receipt and runs two fresh CPU processes on the original INT4 model, first with its original
weights and then with the saved adapter. To use an existing verified export, set
`ADAPTER` to its directory and run only the prediction command after defining the function.

```sh
mkdir -p "$HOST/probe/result"
for file in probe-manifest.json result/training-result.bin result/expected-digest.txt result/logits.json
do
  sudo cat "$RUN/probe/$file" > "$HOST/probe/$file"
done
qwen_routing export --data-dir "$DATA" --probe-root "$HOST/probe" --adapter "$ADAPTER"
qwen_routing predict --adapter "$ADAPTER" --text '请把这份日程翻译成英文。'
```

By default the trainable weights are FP32 LoRA factors for `model.layers.27.mlp.down_proj` with rank 2
and alpha 4. The offline tool extracts the two inputs to the last projection and residual
from the full model at the final prompt token. Each Provider runs the packed 4-bit projection,
LoRA, RMSNorm and four tied vocabulary rows. One synchronous request updates both factors.
All other weights stay frozen. The shared origin of the prefix activations makes this a
data-parallel experiment on prepared shards.

The fixed [corpus](qwen-lora-routing.json) has 128 training, 24 validation and 32 test
requests. With seed 294 the reference shuffles each class and splits it evenly into two
shards. Each step takes four examples from each shard, one per class. A starts uniform in
±1/√3072 and B starts at zero. Validation selects the lowest conditional cross-entropy from
the FP64 AdamW reference at 16, 32 or 48 steps and rates 0.001, 0.003, 0.01 or 0.03.
The independent reference uses the original quantized projection output. Only the
parameters read from the distributed result go into the PEFT files. Keep
`adapter_config.json`, `adapter_model.safetensors` and `routing.json` together. The export
also saves the exact program, result and expected digest under `native/` for SDK reload.
Archive statistics before retiring the run credentials, temporary shards and activation files.

### Compare training layouts and routing prompts

Reuse the prepared directory with `--providers 1`, `2` or `4` and fresh run, probe and
export paths for each layout. One Provider accumulates both four-row microbatches.
Two Providers each handle four rows. Four Providers each handle two consecutive rows
and mask the other two slots. Compare `phases.prepare.globalBatchDigests` across layouts.
Check each version, the final optimizer digest and the exported weights across repeats
of one layout. Changing the reduction order can affect floating-point results. Compare
parameters and logits with the FP64 reference and check predictions after full reload.

Use `--verify-repeat 4` for one cold request and three warm requests per deployment.
Compare the median warm `training_us` in the verify records. Each request starts with
fresh weights. Evaluation runs between requests and falls outside this interval.
Reserve `--check-progress` and detailed actor logging for separate diagnostic runs.

To trace gradient sharing, run the four-Provider launcher once per fresh work root
with `--verify-repeat 1 --actor-log '*=INFO' --check-progress --keep-work-root`.
Add `--gradient-trace on` for the first run and `--gradient-trace off` for the second.
Only the central NFD changes cache admission and serving. Both runs keep the leaf
caches enabled and record the actual settings before and after the workload.
Run `sudo python3 Experiments/check-minindn-star.py "$RUN/evidence" --trace` on
each root before removing it. The `gradients` section joins published names and
reader receipts to router faces. It counts manifest packets separately from Data
segments. A segment embedded in a manifest contributes no separate segment fetch.
Check `incomplete` before interpreting `pitSaved` and `csSaved`. These count extra
readers served by a pending Interest or by a later cache hit, respectively.
For complete names, `netSaved` subtracts all upstream Data arrivals from distinct
reader deliveries. This accounts for late returns even if NFD dropped them.
`retries` counts repeated Interests on the same reader face. `refetches` counts
subsequent upstream Data that served another pending group.

Run the following command on the two-Provider export. It starts a fresh full-model
process for each combination of weights and prompt. The mapped prompt adds the four
service definitions. The [32 paired scenes](qwen-lora-pairs.json) stay outside model
selection. The report counts correct A–D choices, correct first tokens across the
vocabulary, scenes with two correct choices and wins on the same requests. Confusion
matrices use actual services as rows and predictions as columns, both in A–D order.

```sh
qwen_routing benchmark --adapter "$ADAPTER" --output "$HOST/paired-results.json"
```

### Add matched training requests

Use `qwen_routing prepare --paired --data-dir "$DATA"` in a fresh directory. This recipe
uses the 128 original training examples and [64 new pairs](qwen-lora-pairs-train.json)
once each. It fixes the original update budget of 32 steps at learning rate 0.01 and
reports validation metrics for that single setting. Each pair asks for different
operations on the same material. Preparation checks for duplicate requests across
the original corpus and all four sets of pairs after Unicode normalization.

Run the same two-Provider launcher and export steps above with fresh paths. Keep the
original export as `PREVIOUS`. Set `ADAPTER` to the new export. The following commands
compare both adapters and the base model on [independent scenes](qwen-lora-pairs-test.json)
and run the original paired benchmark again.

```sh
qwen_routing benchmark --adapter "$ADAPTER" --baseline-adapter "$PREVIOUS" \
  --fresh --output "$HOST/fresh.json"
qwen_routing benchmark --adapter "$ADAPTER" --output "$HOST/regression.json"
```

The `--paired` control shuffles the four classes independently. To keep both requests
from each scene in one microbatch, use `--group-pairs` in a new preparation directory.
At each step one Provider processes a translation/summary pair and a recognition/detection
pair. The other takes one original example per class. They alternate every step.
The two schedules have the same 256 training examples and 32 updates.

Save the independently shuffled export as `SHUFFLED`. After training and exporting the
grouped recipe to `GROUPED`, compare the three adapters on the [audit scenes](qwen-lora-pairs-audit.json).
The report uses `previous` and `previous2` in the order of the baseline arguments.

```sh
qwen_routing prepare --group-pairs --data-dir "$HOST/grouped"
# Train with DATA="$HOST/grouped" and export to GROUPED using the commands above.
qwen_routing benchmark --audit --adapter "$GROUPED" \
  --baseline-adapter "$PREVIOUS" --baseline-adapter "$SHUFFLED" --output "$HOST/audit.json"
```

### Train both projections in the final MLP on CPU

Use `qwen_routing prepare --group-pairs --up-down --data-dir "$HOST/joint"`.
Repeat the training and export commands above with the new data directory, fresh output
paths and one or four Providers. The grouped order, 32 updates, eight examples per update,
learning rate and initial down-projection factors stay fixed. Both projections use
rank 2 and alpha 4. The four factors contain 16,384 FP32 values in one 64 KiB gradient bucket.

Each row holds the final token's normalized MLP input, activated gate and residual.
The Provider computes the adapted `up_proj`, multiplies by the gate and applies the
adapted `down_proj`. Its backward pass includes the frozen INT4 down projection and
the trained down branch when differentiating the up projection. These are two linear
layers in Transformer block 27. The other blocks remain frozen. Export runs both
projections at every position in the original 28-block model and checks the final
token against the installed prediction graph.

### Train down projections in Transformer blocks 26 and 27

Use `qwen_routing prepare --group-pairs --two-blocks --data-dir "$HOST/blocks"`.
Use this directory for training and export. The two adapters share the previous
recipe's rank, alpha and parameter count. By default each of 32 updates uses eight rows.
This recipe sets AdamW epsilon to 0.0001 to limit the effect of FP32 rounding
on near-zero gradients. Both single-block recipes retain 1e-8.
Preparation chooses the lowest validation cross-entropy among learning rates
0.001, 0.003 and 0.01 before scoring the held-out prompts.

Each training row contains the residual after block 26 attention at every token,
right-padded to 64 tokens, followed by the actual length. Longer prompts fail
preparation. The Provider recomputes block 26's MLP and block 27's last query
over every valid key and value. Both adapters receive gradients from the same
loss. The launcher sets a 180-second Provider lease for this recipe in all
layouts. The FP64 check measures the error caused by dropping gradients at earlier
positions. Export loads the two down projections into the full 28-block model
and checks the resulting logits for all 32 held-out prompts.

For a four-Provider scaling comparison, prepare a separate directory with
`qwen_routing prepare --group-pairs --two-blocks --global-batch 16 --data-dir "$HOST/b16"`.
This groups consecutive four-row microbatches into 16 updates in the original
256-row order. One Provider accumulates four microbatches per update. With four
Providers, each computes one full microbatch. Preparation repeats the validation
sweep and computes a new FP64 reference because the update schedule changed.

Use that same directory for both layouts. For a matched star run, pass
`--placement fixed --compact-shards --verify-repeat 4` to both launches. Use
`--providers 1` for the control and `--providers 4 --hierarchical --binary-optimizer-digest`
for the parallel run. Compare the first SDK training interval separately from
the median of the next three requests. Each request starts from the original factors.

To keep the original 32 updates, use
`qwen_routing prepare --group-pairs --two-blocks --trim-padding --data-dir "$HOST/trimmed"`.
Use the same prepared directory for the single- and four-Provider runs.
The training graph keeps the four-row interface and skips rows after the last
nonzero mask entry. A completely masked batch retains one zero-weight row.
At the default global batch of eight, each of four Providers computes two rows.
The prediction graph and the order of the training examples stay fixed.

For a single-Provider control use `--providers 1`. For both four-Provider runs
use `--providers 4 --sites constrained --placement fixed`. Add
`--hierarchical --binary-optimizer-digest` to the second four-Provider run.
Use separate work roots and adapter directories for all three runs.

For four-Provider FedAvg, generate a second directory with
`qwen_routing federate --source-dir "$HOST/trimmed" --data-dir "$HOST/fed"`.
The recipe keeps the same eight examples per input group and rotates pairs
between Providers. Each Provider processes 64 examples in 32 local SGD steps.
One round averages the four factor updates by sample count. The learning rate
comes from a synchronous SGD sweep on the validation split. Launch with
`--dataset qwen --data-dir "$HOST/fed" --compact-shards --placement fixed
--providers 4 --mode fedavg --rounds 1 --verify-repeat 2`.
Use the same directory for export. The stateless SGD result has no optimizer
digest. Report both routing scores even if the adapter loses accuracy.

To vary the synchronization interval, derive each new directory from the same
`--source-dir "$HOST/trimmed"`. Add `--reference-dir "$HOST/fed"` to reuse
the validation split and learning rate. Set `--local-steps K` for K in
1, 2, 4, 8, 16, 32. Pass `--mode fedavg --rounds "$((32 / K))"` when launching.
The plan binds a consecutive range per role and round. For K=4 the second
round uses rows [8, 16) of each shard. All 32 batches together still cover
256 examples. The synthetic FedAvg fixture continues to repeat the full shard
in each round. For the synchronous SGD control, prepare with `--sync-sgd`
and launch with `--mode sync-dp --steps 32` on the same four Providers.
Compare the 32-commit control with K=1 within floating-point tolerance.

To compare local AdamW with SGD, prepare a fresh directory using
`qwen_routing federate --source-dir "$HOST/trimmed" --data-dir "$HOST/local-adamw"
--local-steps 8 --local-adamw`. The recipe chooses the rate with the lowest
final validation cross-entropy from 0.001, 0.003 and 0.01. Launch the same
four-Provider command with this directory and `--rounds 4`. Use balanced
shards and flat aggregation without lookahead. Each Provider resets its
moments and step counter at the start of each round, applies eight mean-gradient
updates (β₁ = 0.9, β₂ = 0.999, ε = 0.0001, zero decay), and contributes its
parameter delta and sample count. The final adapter has no persistent optimizer
state. Compare against SGD at the same K and check the input-group digests.

For the interval sweep, run one cold and one warm request per directory
with fresh work roots. Keep the installed executables, CPU sets, topology,
optimizer and 32 input-group digests fixed. Check the numerical reference
and export each adapter before scoring it with `qwen_routing benchmark`.
Compare `selection.json` entries in `validation_curve` at equal cumulative
sample counts. These are offline FP64 estimates at commit boundaries.
The SDK clock covers a full training request, so it measures the cost of
the 256-example budget only. Report the validation loss, test confusion matrix
and paired-scene scores alongside the measured time. Sum router TX once per
interface in each verification window and report the per-role wait separately.

At K=32, use `federate --partition balanced`, `mild`, `severe` or `unequal`
to compare label and sample-count skew. Each group still contains the same
eight examples. Mild gives each Provider two classes and severe gives it one.
Unequal uses one, two, two and three rows per local update, preserving the
class proportions on each Provider. The sealed ranges and sample counts set
the aggregation weights to 1/8, 1/4, 1/4 and 3/8 in this case. Inspect
`selection.json` for per-role class counts and the offline comparison of
averaging A and B separately with averaging the resulting BA matrices.
Only the rank-two factor updates are exchanged and exported.

To compare local shard formats, run the same layout twice with fresh work roots
and `--verify-repeat 3`. Add `--compact-shards` to the second run. The launcher
defaults to JSON. The compact option applies only to this two-block recipe.
It writes two row-major FP32 matrices (features and labels) in a little-endian
NDITB001 bundle, with shard version `v2` by default. Each Provider checks its
grant and hashes the complete local file at every step. On the first load it
also checks the matrix names, dimensions and values before using any row.
Compare `training-shard-read` across all steps and sum `training-shard-parse`,
`training-shard-canonical` and `training-shard-rows` for first-load processing.
Each new request admits its own shards, even when the actors stay warm.

Use `summarize-spec294-accounting.py` to inspect synchronization. Each trainer's
`trainingWait.byKind` groups parked waits by the requested object or shard
admission. Check `coverageMatches` against the total wait count. A batch of
reads can wake a worker several times. The per-kind timers run just inside
`role-training-wait`. The decision log timer (`training-decision-record-ns`)
likewise runs inside `training-commit`. Compare `trainer0SpanMs` (first entry
through last exit, including suspension) with `outsideTrainer0Ms` (the rest of
the SDK training interval). Adding the waits to that span would count them twice.

### Measure communication between two emulated sites

Use the four-Provider command with the same joint recipe. Run once with `--sites fast`
and once with `--sites constrained`, using fresh work roots. Omit progress checks and
verbose logging for timing. The launcher pins trainers 0 and 1 to the first site's
Providers and trainers 2 and 3 to the second site's Providers. It uses the ordinary
selection and lease path. The Requester, Controller and Authority stay at the first
site. Both routers and all five leaves have separate NFD processes on one host.

All leaf links use 1000 Mbps and 0.05 ms one way. The inter-router link uses the same
settings in the fast profile and 100 Mbps and 2 ms in the constrained profile. Compare
these as two joint link conditions. In each verify record, sum the two directional
`siteBytes` TX values once. Peer RX is a separate observation. These counters include
model traffic, control, retries and link headers across the entire verify process.
They exclude the subsequent evaluation. Use a fresh diagnostic run with
`--gradient-trace on --actor-log '*=INFO' --check-progress` and the checker above
to compare named gradient Data on the inter-router face with logical reader counts.

### Compare flat and hierarchical reduction

For FedAvg, generate a balanced `--local-steps 8` directory and use
`--providers 4 --mode fedavg --rounds 4 --sites constrained --placement fixed
--dataset qwen --compact-shards --verify-repeat 2` with that directory.
Run a second deployment with `--hierarchical`. Roles 1 and 3 publish their
DELTA only to their respective leaders, 0 and 2. Role 2 sends a single
DELTA_GROUP to 0 with the sample-weighted sum for roles 2 and 3 and evidence
of both contributions. Role 0 divides the four-role sum by the total sample
count and publishes one CANDIDATE. The leaders are trusted to compute the sums.
The grant for role 3 must allow its local leader. Only the endpoints of each
delta transfer receive its edge key. Check the two directions of the inter-site
link, per-role object counts and the exported factors. The gradient trace
applies only to synchronous DP.

For the slow-member control, repeat the flat four-Provider Qwen FedAvg run
with `--slow-provider-index 3`. The zero-based index selects one Provider
under fixed placement. It keeps its first logical CPU and one ONNX thread.
Check the measured process affinities, the other three assignments and the
per-role compute and wait times against the unmodified run. Keep the recipe,
link profile, placement and number of commits identical.

To test one-version lookahead, prepare another directory using the same
`federate` command with `--local-steps 8 --lookahead-roles 1 2`. Run it with
the same flat topology and `--slow-provider-index 3`. The recipe seals an
ordered list of non-coordinator members. Each listed member can compute one
future slice after publishing its current delta. It can publish the next
delta only after admitting the matching START. The first update starts at
version zero for everyone. Thereafter the listed members use the previous
version and the other members use the current one. Each update subtracts
its own starting parameters before weighting by its sample count. Every
commit requires all members. Checkpoints and restore are disabled in this
mode.

Check the per-version `base_versions` in the FP64 validation curve against
the schedule. Each listed member should record three `training-lookahead-calls`
in four rounds. On a single MiniNDN host, intersect each first lookahead
span (`training-first-lookahead`) with the slow member's first computation
(`training-initial-local`) using the monotonic start and finish times.
Compare the two runs' wall times and reloaded model quality separately.

For synchronous DP, use the following procedure.
Run the constrained profile twice with fresh work roots and `--verify-repeat 4`.
For the second deployment also pass `--hierarchical`. This selects four synchronous
replicas with ordered pairs (0, 1) and (2, 3). Each member sends its gradient sum to
its leader. The leaders exchange pair sums, add them in the same order and send the
global sum to their local members. Each replica divides by the global valid sample
count and runs its own optimizer. The leaders perform trusted arithmetic. Per-edge
keys limit each gradient transfer to the two named roles.

Compare warm medians separately from the first request. For each profile also run
one diagnostic request as above. The first router can observe both directions of
the inter-site link. Local transfers at the second site have Provider receipts only.
Use the same export command for either strategy. For a short installed smoke test,
use `--dataset synthetic --providers 4 --steps 2 --hierarchical --verify-repeat 2`
on the default star.

### Measure the AdamW state check

Repeat the hierarchical Qwen deployment with `--binary-optimizer-digest`.
The launcher passes this option to verification. Both runs use the same
prepared data and weights. The default READY digest hashes the canonical JSON
state. The opt-in digest binds the step, length and separate hashes of both
ordered FP32 moment vectors in little-endian byte order. Every participant must
agree on the sealed plan. Public results and checkpoints keep their original
encoding.

For each trainer and request, compare `training-ready-optimizer-digest` with
`training-parameter-digest` and the single `training-result-optimizer-digest`.
The first two phases were previously combined under the parameter phase.
Use per-request observations for warm repeats and verify each committed
parameter version and the final optimizer digest before comparing costs.
