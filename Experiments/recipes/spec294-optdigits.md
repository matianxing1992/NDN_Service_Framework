# Spec 294 handwritten-digit cache (offline)

This recipe prepares the UCI Optical Recognition of Handwritten Digits tables
for the Spec 294 T007 "real handwritten digits" matrix row. It is the only
dataset input; ordinary unit tests and installation never download it.

## Source and integrity

- Dataset: [UCI Optical Recognition of Handwritten Digits](https://archive.ics.uci.edu/dataset/80/optical+recognition+of+handwritten+digits),
  DOI [10.24432/C50P49](https://doi.org/10.24432/C50P49), CC BY 4.0.
- Original archive: <https://archive.ics.uci.edu/static/public/80/optical+recognition+of+handwritten+digits.zip>.
- Raw tables, pinned by `specs/294-di-distributed-training/plan.md`:
  `optdigits.tra` (3823 rows, `e1b683cc211604fe8fd8c4417e6a69f31380e0c61d4af22e93cc21e9257ffedd`)
  and `optdigits.tes` (1797 rows, `6ebb3d2fee246a4e99363262ddf8a00a3c41bee6014c373ed9d9216ba7f651b8`).
  Each row is 64 inter-block pixel counts (0..16) followed by a class 0..9.

The maintained cache root is `/home/tma1/NDN/ndnsf-cache/spec294-digits` with
the two tables beside `download/optical+recognition+of+handwritten+digits.zip`
(archive SHA-256 `0d7b054fea010270e9b3f06411c654c5e59547732ad626381980baffe0a23fb0`).
No other files are needed; `optdigits.names`, `readme.txt` and the compressed
original-format members are optional provenance only.

## Offline preparation

The helper is offline and stdlib-only (`Experiments/recipes/prepare-spec294-optdigits.py`):

```sh
# Re-verify an existing cache and its archive copy.
python3 Experiments/recipes/prepare-spec294-optdigits.py \
  --cache-root /home/tma1/NDN/ndnsf-cache/spec294-digits \
  --verify-archive /home/tma1/NDN/ndnsf-cache/spec294-digits/download/optical+recognition+of+handwritten+digits.zip

# Or populate a fresh cache from an already-downloaded archive (no network).
python3 Experiments/recipes/prepare-spec294-optdigits.py \
  --cache-root /path/to/spec294-digits \
  --archive /path/to/optical+recognition+of+handwritten+digits.zip
```

The helper rejects a wrong archive/table digest, a wrong row count and any
malformed field. It never downloads; fetch the archive through the maintained
network path separately if the cache is empty.

## Probe consumption

The installed `di-training-probe prepare --dataset digits --data-dir DIR`
re-reads both raw files (never trusting side files), checks the two SHA-256
values above, rebuilds the split and writes every derived artifact under its
explicit work root. The full recipe (split, frozen base, LoRA, DP-2/FedAvg-2,
tolerances and acceptance) is fixed by
`specs/294-di-distributed-training/plan.md#digits`; the probe never downloads
and fails loudly if a table is missing or altered.

Sample identity is `sha256:<file-digest>:line:<1-based original line>`; the
split boundaries are recorded in the probe manifest and in the
`results/spec294/T007-digits.md` evidence.

## Pre-install rehearsal

With the repository's test and ONNX Runtime targets configured, run the
following from the checkout root.

```sh
scripts/build-safe.sh build --targets=rehearse-optdigits-training
build/rehearse-optdigits-training --data-dir /home/tma1/NDN/ndnsf-cache/spec294-digits
```

By default the executable creates and removes its private temporary directory.
To retain the two shards and the latest checkpoint for each strategy, pass
`--work-root` with a fresh directory path. The fixture prints `RESULT PASS` or
`RESULT FAILED` and exits nonzero on failure.

The two production `NativeTrainingSession` instances use the Provider directory
shard reader and ONNX Runtime. An in-memory test bus delivers their dependencies.
For local observation only, the coordinator saves each applied version after
both members have committed. The observer reads the complete checkpoint by
reference. The installed run below uses the normal training request and
compares the final result through the public API.

- DP-2 uses 30 steps. One role processes 24 samples at each step and the other
  processes 19, 19 and 18 samples in each group of three steps.
- FedAvg-2 uses three rounds with 23 and 18 local batches per round, including
  both 16-row tails. The reference weights the four factors by 720 and 560.
- At every version the fixture checks both roles' batch and sample counts,
  mean loss, 276 parameters and logits on the same 32 validation rows against
  the independent FP64 loops in `tests/fixtures/spec294/digits-task.hpp`.
  The absolute and relative tolerances are `(1e-5, 1e-4)` for the first
  version and `(5e-5, 5e-4)` thereafter. The fixture reports the first
  discrepancy and checks each layer's updates and the incorrect variants.
- Final evaluation reports cross-entropy, accuracy and per-class counts over
  the complete validation and test splits. An all-zero adapter reproduces
  the frozen base.

## Installed run

After the local checks, run the installed probe on a fresh star deployment
for each strategy. Supply the qualified installation tree in `PREFIX`.

```sh
for mode in sync-dp fedavg; do
  sudo -n python3 -u Experiments/NDNSF_DI_InstalledTraining_Minindn.py \
    --prefix "${PREFIX:?set the installation prefix}" \
    --work-root "/var/lib/ndnsf-experiments/spec294-t007-digits-${mode}-$(date +%s)" \
    --providers 2 --mode "$mode" --dataset digits \
    --data-dir /home/tma1/NDN/ndnsf-cache/spec294-digits \
    --keep-work-root --actor-log '*=INFO' || exit 1
done
```

The launcher selects 30 DP steps or three FedAvg rounds. The `verify` and
`evaluate` processes check the prepared holdout digest and ordered IDs without
reading the training tables. The new evaluation process loads the saved result,
submits ordinary prediction requests, and calculates metrics from the actual
FP32 logits. Each model uses 10 validation and 57 test batches. Only five rows
of the final test batch count. The independent FP64 logits and metrics provide
the comparison values. Record measurements in `results/spec294/T007-digits.md`.
