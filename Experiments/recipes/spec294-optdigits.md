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

## Installed run

```sh
sudo -n python3 -u Experiments/NDNSF_DI_InstalledTraining_Minindn.py \
  --prefix /tmp/ndnsf-spec294-t007-prefix \
  --work-root /var/lib/ndnsf-experiments/spec294-t007-digits-<name>-<n> \
  --providers 2 --mode sync-dp --steps 30 --dataset digits \
  --data-dir /home/tma1/NDN/ndnsf-cache/spec294-digits \
  --keep-work-root --actor-log '*=INFO'
```

For the federated row use `--mode fedavg --rounds 3` with `--providers 2`.
`--dataset digits` is additive: the default `synthetic` path keeps the
existing fixture material, references and check counts byte-for-byte.

## Pre-install rehearsal harness

`Experiments/recipes/rehearse-optdigits-training.cpp` is the offline
pre-install rehearsal for the same task. It drives the production local chain
(`TrainingProgram`, `TrainingShardReader`, `TrainingLocalExecutor` and real
ONNX Runtime runners over the two digit graphs) step by step against the
independent FP64 reference in `tests/fixtures/spec294/digits-task.hpp`:

- DP-2: all 30 steps, role 0 `[24*step, +24)` and role 1 `[56*group + {0,19,38},
  +{19,19,18})`, one division by the step's actual total, parameters/logits
  compared under `(5e-5, 5e-4)`; records the first B update (step 1), the first
  A update (step 2), the first divergence (none) and the wrong-variant counts.
- FedAvg-2: all 3 rounds, per-role local epochs with batch cap 32, the
  720:560 float-delta merge, parameter/logit/mask checks and the five
  wrong-variant counts.
- Final holdout prediction over the validation and test rows through the
  prediction graph (zero adapter reproduces the frozen base) with CE, accuracy
  and per-class correct/wrong counts against the FP64 reference.

It is a pre-install rehearsal, not an installed-API check; the installed run is
`tests/installed-api/installed-training-probe.cpp verify --dataset digits`.
Build and run it from the checkout root against the maintained build tree:

```sh
g++ -std=c++17 -O1 -g0 -DONNX_ML=1 -DONNX_NAMESPACE=onnx \
  -DNDNSF_DI_ENABLE_ONNXRUNTIME_CPP -I. -Indn-service-framework \
  -I/opt/onnx-1.17.0/include -I/opt/onnxruntime-1.26.0/include -I/usr/local/include \
  Experiments/recipes/rehearse-optdigits-training.cpp -o /tmp/rehearse-optdigits \
  -Lbuild -Wl,-rpath,"$PWD/build" -lndnsf-distributed-inference -lndn-service-framework \
  -L/opt/onnxruntime-1.26.0/lib -lonnxruntime -L/opt/onnx-1.17.0/lib -lonnx -lonnx_proto \
  -lprotobuf -lcrypto -lssl -lz -ldl -lpthread -lsqlite3 -lboost_filesystem
/tmp/rehearse-optdigits --data-dir /home/tma1/NDN/ndnsf-cache/spec294-digits
```

The harness prints `RESULT PASS` or `RESULT FAILED` and exits non-zero on any
mismatch; the recorded run is in `results/spec294/T007-digits.md`.
