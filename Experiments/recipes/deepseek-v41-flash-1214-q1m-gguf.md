# DeepSeek V4.1 Flash 1214 Q1_M GGUF (text-only) source recipe

Frozen source for the Q1_M CPU PP-2 local prepared-cache path. The source is
text-only: five `UD-IQ1_M` shards (the fifth is the Engram IQ4_NL table) plus
the official tokenizer/config. Vision `mmproj` and DSpark files are intentionally
excluded.

| field | value |
| --- | --- |
| Hugging Face model | `unsloth/DeepSeek-V4.1-Flash-1214-GGUF` |
| frozen revision | `d84dcdef7b153330554f89c54070152486b12b8f` |
| official tokenizer/config | `deepseek-ai/DeepSeek-V4.1-Flash-1214` revision `1589ebaad349c28fa53ee02584ff0b48c1728522` |
| files | 5 GGUF shards + `tokenizer.json` + `tokenizer_config.json` + `config.json` |
| GGUF payload | 250,404,355,421 B (250.4 GB) |
| local target | `<TARGET>/source` |
| extraction | `Experiments/recipes/download-deepseek-v41-flash-1214-q1m-gguf.sh <TARGET>` |

## File identities

| file | bytes | SHA-256 |
| --- | ---: | --- |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00001-of-00005.gguf` | 5,782,365 | `0043c09c0d63783321477d5fafd0193f005630fb1c57e949b491e33548cbb183` |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00002-of-00005.gguf` | 49,707,334,240 | `36bc7270971093bad1e2300ef99302121973e85c5b124c96bbc5608fa4f406eb` |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00003-of-00005.gguf` | 49,292,779,104 | `630f1151db692d98b0f40d3c24c780233f741e5de2be0379454b51c57e3e3dc4` |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00004-of-00005.gguf` | 40,803,169,120 | `0d67a5048cb6c18923149553d6690c5baf0b7fa4870aaf356b88d43ffd06e751` |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00005-of-00005.gguf` (Engram IQ4_NL, to be confirmed by metadata census) | 110,595,290,592 | `64315411878314acf0910127e2c8693ad854d37517953218bf9570ac8bff5371` |
| `tokenizer.json` | 6,367,257 | `c90dfa01249db1be4245780a052ede752e1361c612ac6d08e2bdada7d599476b` |
| `tokenizer_config.json` | 801 | `6ac8c8dc065ed118161d02dd532749ae3f52c243deac27872134fae2f50d8547` |
| `config.json` | 3,311 | `8be45ce0476004a3f529fd896115a4a2e800a129ad2d3ec05b16050f52e21879` |

The downloader resumes `.part` files, checks byte size and SHA-256 before
renaming each shard into `source/`, and writes `source-manifest.json` plus
`READY`. Missing, truncated, wrong-hash, or mismatched revision inputs fail
without `READY`.

## Local prepared cache

Set `REQUESTER` to the requester JSON file, `SOURCE` to the verified shard
directory and `STAGE0` and `STAGE1` to the two destination directories.
The indexer plans the roles, stages their shards and reopens each stage
in a fresh process. The source and staged files may coexist.

```bash
set -eu
ndnsf-di-gguf-index --pipeline-material "$REQUESTER"
ndnsf-di-gguf-index --stage-pipeline-material "$REQUESTER" Stage0 "$SOURCE" "$STAGE0"
ndnsf-di-gguf-index --stage-pipeline-material "$REQUESTER" Stage1 "$SOURCE" "$STAGE1"
ndnsf-di-gguf-index --pipeline-material "$REQUESTER" Stage0 "$STAGE0"
ndnsf-di-gguf-index --pipeline-material "$REQUESTER" Stage1 "$STAGE1"
```

With just the requester file, `--pipeline-material` plans both roles. It
checks the material index against its pinned digest, verifies the role index
and reads the metadata shard in `gguf_metadata_directory`. It needs no stage
directories and reports `stagedMaterialVerified: false`. Append
`ROLE STAGED_SHARD_DIRECTORY` to check the planned artifact digest, the
headers of that role's shards and the layer dependencies within its range.
Success reports `stagedMaterialVerified: true`. Verify the full shard hashes
separately against the source table above.

The Provider's offline `--check-only` path attempts to create runners from
the local manifest. To check how a Provider prepares the assigned GGUF
material, run `--serve` and follow a request through an accepted Selection.

Keep the sealed indexes, metadata, stage directories, tokenizer, configuration,
source manifest and preparation receipt. Retain access to a complete set of
all five original shards in a single directory until the independent reference
runs are complete. The two prepared stage directories each hold only a subset.

## Requirements and limits

- 5 GGUF shards total 250,404,355,421 B; Q1_M Engram table is expected to be
  IQ4_NL (110.6 GB), but the actual tensor types must be checked by T02 census.
- The eight files listed in the source manifest total 250,410,726,790 B.
  The 16 prepared files total 349,440,568,125 B because some shards appear
  in both stage directories. Allow 599,851,294,915 B for independent copies
  of the source and cache. Shared disk blocks can reduce physical usage.
- Each stage also needs free space for `NDNSF_DISK_RESERVE_BYTES` (default
  2 GiB) beyond its remaining payload. The indexer renames the temporary
  directory into place on success and attempts cleanup on error.
- Local CPU path uses the native `deepseek-v41-gguf-cpu` stage runner. The
  expert matrix mapping supports `IQ1_M`; non-expert tensor types and Engram
  projection types must pass T02 before claiming support.
- The Q1_S quant preset is not a supported fallback for this path. UD-IQ1_M tensors do include `IQ1_S`/`IQ2_S` block types, and the native CPU expert path maps them (see `evidence/q1m-tensor-census.json`). Q2/Q4 are not success or fallback paths for Spec 291.
- The workload is a functional MiniNDN CPU PP-2 check, not a production
  quality/throughput benchmark. Use the official tokenizer identity above.

## Comparing saved predictions

Run `ndnsf-di-gguf-compare POLICY REFERENCE_DIR INGRESS_DIR TERMINAL_DIR REQUESTER_FINAL REQUEST_ID`.
Keep one capture directory per stage. Create the parent of each reference
directory. The runner creates the directory passed to `--oracle-directory`
and rejects any existing target, including an empty directory.
The comparator counts all files in a stage directory against its 256 MiB limit
before filtering on request ID.

The original one-token profile (`19923`) uses JSON and requests an initial answer and
a repeat. The reference runner accepts up to 32 prompt tokens in this mode.
For a fresh reference at prediction `i`, put only `complete.json`, `epoch-0.json`
and `layers/epoch-0.json` under `REFERENCE_DIR/prefix-i/`.

### Crossing the 128-position window

Use the following raw completion prompt for the 1214 comparison. Set
`PREFIX` to the installation root and `TOKENIZER` to the verified tokenizer
file. Run in a fresh directory. The text ends in `to` with no newline.

```bash
set -eu
printf '%s' \
  'Hello from the field station. Two drones have returned from a survey of the' \
  ' river. The first drone flew along the north bank and photographed the' \
  ' bridge. The second followed the south bank and stopped near the old mill.' \
  ' Both sent a list of image names to the station before landing. A research' \
  ' team wants to count the boats that passed under the bridge during the' \
  ' survey. Some images show the same boat from different angles. Others arrived' \
  ' out of order when the radio link went down. The clocks were five seconds' \
  ' apart. Before we start counting, we need to match the images to the time and' \
  ' place of each observation. The first step is to' > prompt.txt
"$PREFIX/bin/ndnsf-di-tokenize-input" --text-file prompt.txt --no-special-tokens \
  --tokenizer "$TOKENIZER" \
  --tokenizer-digest sha256:c90dfa01249db1be4245780a052ede752e1361c612ac6d08e2bdada7d599476b \
  > tokens.json
python3 - <<'PY'
import hashlib, json, pathlib
p = pathlib.Path
data = json.loads(p("tokens.json").read_bytes())
bundle = bytes.fromhex(data["tensorBundleHex"])
ids = ",".join(map(str, data["tokenIds"]))
if (len(data["tokenIds"]) != 127 or data["decodedText"].encode() != p("prompt.txt").read_bytes()
        or hashlib.sha256(ids.encode()).hexdigest() !=
        "307bc53202cab72c8158e7175b0ba7ac69a37857d95a1c3eece0968d9d1d971d"
        or hashlib.sha256(bundle).hexdigest() !=
        "ccf26a98a22cc6f1e4b433fc2ea7ccdd1a91ea16830aef24fa53796604ec36e6"):
    raise SystemExit("1214 input mismatch")
p("input.bundle").write_bytes(bundle)
p("ids.csv").write_text(ids)
PY
TOKEN_IDS=$(cat ids.csv)
```

Pass `input.bundle` to `--input`. Supply the IDs as separate integers to
the profile renderer and as the comma-separated `TOKEN_IDS` to the reference
runner. Keep the prompt fixed even if the model stops early.

For the lookup check alone, append the two fixed IDs 4085 and 270
(` check the`). On the metadata index, run `ndnsf-di-gguf-index --engram-row-ids
INDEX DIGEST LAYER [HISTORY_TOKEN ...] -- TOKEN...` for layers 1 and 14.
Compare all 24 indices per layer at each append with the corresponding row
from one pass over the full input. Retain the last three IDs, oldest first.
For the inference comparison, append only the actual greedy choices.

Use `render-deepseek-v41-flash-1214-q1m-profile.py` with `--requester`,
`--prompt-tokens 127`, `--prompt-token-ids` followed by the 127 integer IDs,
`--context-tokens 256`, and `--block-position-policy-digest` followed by the
independently pinned `sha256:` digest for the plan. Freeze this value before
collecting results.
Start with the ASCII text `NDNSF-DI-POSITION-POLICY-V1`. Append three fields
in order, the canonical adapter descriptor digest, `input_ids`, and the graph
digest. Prefix each field with a newline, its decimal byte length and a colon.
Include the `sha256:` prefixes of both digests. Hash these bytes with SHA-256
without a final newline. The result uses the same `sha256:` prefix. Use the
planned model descriptor for these inputs, independently of the captured output.
The renderer checks the format. The native comparator checks each position.
Build both the GGML CPU stage and the matching reference runner. Check the
actual Provider binary for block support before preparing a long request.

Set `--stage-root` to the cache containing `Stage0` and `Stage1` when the
requester file lives elsewhere. The default is the requester's parent.
For a private installation set `--prefix`, `--index-tool` and
`--release-manifest` together. The latter two default to paths under
`/usr/local` even when the prefix changes.

The renderer uses `--pipeline-material` on the input requester to obtain
each stage's `sourceBytes` budget. The alternative `--material-index`,
`--role-index`, `--metadata` form assigns the total shard size to each stage.
Changing the budgets or raising both context limits from 64 to 256 changes
`artifact_profile_digest`, the catalog recipe and both role artifact digests.
Preserve the original index bytes, including the paths recorded in the index.
Check the new requester's recipe and profile digest against independently
computed values. Set `REQUESTER` to the new file and run
`ndnsf-di-gguf-index --pipeline-material "$REQUESTER"`. Check both
returned role digests before staging.

Use the same IDs in the input bundle. The pipeline preparation script checks
the encoded input, enables `capture-gguf-blocks` on both providers and assigns
a 256 MiB capture budget to each. This profile issues just the first request.
Start a fresh deployment for a repeat.

The short reference shell recipe fixes its input to one token. For each
long reference run, set `FIRST_SHARD` to the original first shard,
`TOKEN_IDS` to the current comma-separated prefix and `OUT` to a fresh path.
Read `MODEL_DIGEST` from `modelDigest` and `REVISION` from `sourceRevision`
in the comparison policy. The material index has a separate digest.
Set `COUNT` to 3 or 1 as described below.

Use six CPU threads on each stage and in the reference runner. Preserve
the runner log for each prefix, including the backend and the outcome of
automatic flash attention selection. Leave `LLAMA_DSV41_SPARSE` unset for
the default b11870 layout. With flash attention and half-precision masks,
one sequence of 127 queries shares its keys and values. A single appended
query gathers selected rows and retains the original window slots. Moving
a visible row across a thread boundary can change rounding even when both
runs use the same input tokens. Record any change to these settings before
interpreting a difference in the scores.

```bash
unset LLAMA_DSV41_SPARSE
ndnsf-di-gguf-runner -m "$FIRST_SHARD" --tokens "$TOKEN_IDS" -n "$COUNT" -ngl 0 -t 6 -c 256 \
  --oracle-blocks --oracle-directory "$OUT" --oracle-cut 20 \
  --oracle-model-digest "$MODEL_DIGEST" --oracle-source-revision "$REVISION"
```

1. For the incremental reference, use `-n 3`. Compare against the emitted
   `oracle-policy.json` with `captureFormat` set to `blocks-v1`.
2. For the fresh references, start a new process for each prediction, using
   `-n 1`. Extend the initial prompt with the preceding reference choices.
   Each `prefix-i` directory, starting at zero, contains `complete.json` and
   `epoch-0.ggcap`. A block capture accepts up to 129 input positions.
   Compare the same stage files and requester result with a copy of the
   policy that adds `"referenceMode": "full-prefix"`.
3. Compare the two references directly. Use the original `blocks-v1` policy
   without `referenceMode`. Set `INCREMENTAL_DIR` to the directory containing
   the incremental run's `complete.json` and `epoch-i.ggcap` files. Set
   `FULL_PREFIX_DIR` to the parent of the `prefix-i` directories.

   ```bash
   ndnsf-di-gguf-compare --references oracle-policy.json "$INCREMENTAL_DIR" "$FULL_PREFIX_DIR"
   ```

   The result labeled `"comparison": "references"` checks the two unsplit
   runs. It uses no Provider or Requester records. Check that the runner
   reports the same `llamaContext` in every completion. This allocation may
   exceed the requested `context`. The comparator accepts older fixtures
   that omit the allocation everywhere. Those fixtures establish only the
   requested length. Use numeric tolerances in the policy.
   Keep all three results. A score can fall within the limit of both reference
   scores even when they differ from one another by more than that limit.
   Retain the first differing choice and stop comparing downstream positions
   once their inputs differ.

The comparator permits up to 32 predictions. The prompt length plus the
prediction limit minus one must fit the context, which is at most 512.
The 1214 profile requires all three decisions. Retain early stops and
incomplete captures separately. With complete inputs, `matchedEpochs` counts
the decisions that matched before the first discrepancy. Check the stop
reason as well as the token IDs.
