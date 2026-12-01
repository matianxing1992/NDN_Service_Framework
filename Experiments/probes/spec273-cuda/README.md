# Spec 273 CUDA probe

`engram_gather_probe.cu` is the self-contained C13 experiment probe: it gathers
24 Engram rows per token from an E4M3/UE8M0 encoded table and emits bf16 values,
comparing the CUDA result against a host reference.

## Reproduction

On TigerCluster (login node for build, GPU node for execution):

```bash
# CUDA devel toolkit (already pulled; retained for the CUDA kernel experiments)
SIF=/project/tma1/ndnsf-di/cuda/cuda-devel-12.4.1.sif
sha256sum "$SIF"   # fe642231...6f1755 (cuda-devel-12.4.1, nvcc 12.4.131)

# Build on the login node
cd /project/tma1/ndnsf-di/cuda
cp /path/to/engram_gather_probe.cu .
apptainer exec "$SIF" nvcc -arch=sm_89 -O2 -o engram-gather-probe engram_gather_probe.cu

# Run on one GPU node
srun -p bigTiger --gres=gpu:1 -N1 -n1 --time=00:03:00 \
  apptainer exec --nv "$SIF" ./engram-gather-probe
```

The observed run (itiger11, RTX 5000 Ada, driver 560.28.03) printed
`ENGRAM_GATHER_PROBE tokens=32 values=196608 mismatches=0 rows=8`.

`quant_gemm_probe.cu` is the C15 FP8/FP4 GEMM probe (FP8 weight scale shared by
the 32x32 K/N tile, FP4 weight scale 1x32 per column). Build and run the same
way:

```bash
apptainer exec "$SIF" nvcc -arch=sm_89 -O2 -o quant-gemm-probe quant_gemm_probe.cu
srun -p bigTiger --gres=gpu:1 -N1 -n1 --time=00:03:00 \
  apptainer exec --nv "$SIF" ./quant-gemm-probe
```

Observed on itiger10 (RTX 5000 Ada, driver 560.28.03):
`QUANT_GEMM_PROBE m=4 n=64 k=64 fp8_mismatch=0 fp4_mismatch=0`.

`kernels_link_probe.cu` links the product kernel source
(`NDNSF-DistributedInference/cpp/adapters/deepseek/cuda/deepseek-v41-cuda-kernels.cu`)
and exercises its exported C ABI:

```bash
apptainer exec "$SIF" nvcc -arch=sm_89 -O2 -o kernels-link-probe \
  kernels_link_probe.cu deepseek-v41-cuda-kernels.cu
srun -p bigTiger --gres=gpu:1 -N1 -n1 --time=00:03:00 \
  apptainer exec --nv "$SIF" ./kernels-link-probe
```

Observed: `KERNELS_LINK_PROBE gather_mismatch=0 fp8_mismatch=0 fp4_mismatch=0`.

This probe is an experiment boundary, not the product custom operator: it does
not load through ORT, does not use the 203 GB table and does not cover the FP8
or FP4 GEMM kernels.

## Two-rank column split (C12)

`tp_column_split_probe.cu` runs the product FP8 GEMM kernel as two ranks, each
owning half of the output columns and its own 32x32 B-scale columns, then compares
the combined partial outputs with the single-device full GEMM:

```bash
nvcc -arch=sm_89 -O2 -o tp-column-split-probe \
  tp_column_split_probe.cu deepseek-v41-cuda-kernels.cu
srun -p bigTiger --gres=gpu:1 -N1 -n1 --time=00:03:00 \
  apptainer exec --nv "$CANDIDATE_SIF" ./tp-column-split-probe
```

Observed: `TP_COLUMN_SPLIT_PROBE ranks=2 m=4 n=64 k=64 elements=256 mismatches=0`.

## Two-rank row split (C12)

`tp_row_parallel_probe.cu` shards the K dimension (A columns, A-scale blocks,
B rows and B-scale blocks) across two ranks, runs the product FP8 GEMM per shard
and sums the partial outputs against the full-K single-device GEMM.

Observed: `TP_ROW_PARALLEL_PROBE ranks=2 m=4 n=64 k=64 elements=256 mismatches=0`.

## BF16 rank reduction (C12)

`bf16_reduce_probe.cu` checks `ndnsf_deepseek_bf16_rank_sum_cuda`: four bf16 rank
partials of 6144 elements are summed on the GPU and compared with a host
reference (no host floating-point sum in the kernel path).

Observed: `BF16_RANK_SUM_PROBE ranks=4 elements=6144 mismatches=0`.

## Indexer reduce + top-k (C12)

`index_reduce_probe.cu` checks `ndnsf_deepseek_index_reduce_topk_cuda`: two rank
float score partials are reduced per element and the per-token top-k (k=6) is
selected with lower-index tie-breaking.

Observed: `INDEX_REDUCE_TOPK_PROBE tokens=8 candidates=64 k=6 ranks=2
value_mismatches=0 index_mismatches=0`.

## Expert-parallel partial sum (C12.4)

`moe_partial_sum_probe.cu` splits four synthetic experts over two ranks, computes
each rank's FP8 GEMM partial output, reduces the bf16 partials on the GPU and
checks both the reduction and the expert-partition decomposition.

Observed: `MOE_EP_PARTIAL_PROBE experts=4 ranks=2 tokens=8 ffn=32 elements=256
reduction_mismatches=0 decomposition_mismatches=0`.

## Kernel timing

`kernels_bench.cu` records component latency of the product kernels (200
iterations each): EngramGather 32 tokens x 24 rows, FP8 GEMM M=4 N=64 K=64, BF16
reduction of 4 rank partials x 6144 elements. Observed on an idle-clocked
RTX 5000 Ada: `engram_gather_ms=0.034043 fp8_gemm_ms=0.018279
bf16_reduce_ms=0.001971`. These are component measurements, not model-level
throughput.
