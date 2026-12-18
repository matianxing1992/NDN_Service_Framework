#!/usr/bin/env bash
# Run the pinned llama.cpp b11870 CPU reference for the 1214 Q1_M PP-2 oracle.
# Usage: run-deepseek-v41-flash-1214-q1m-reference.sh MODEL_FIRST_SHARD MODEL_DIGEST SOURCE_REVISION OUTPUT_DIR
set -euo pipefail
MODEL=${1:?usage: $0 FIRST_SHARD MODEL_DIGEST SOURCE_REVISION OUTPUT_DIR}
DIGEST=${2:?usage: missing model digest}
REVISION=${3:?usage: missing source revision}
OUT=${4:?usage: missing output directory}
RUNNER=${NDNSF_GGUF_RUNNER:-/home/tma1/NDN/models/deepseek-v41-flash-1214-q1m/reference/llama-b11870/ndnsf-di-gguf-runner}
LIBDIR=$(dirname "$RUNNER")
LD_LIBRARY_PATH="$LIBDIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
  "$RUNNER" -m "$MODEL" --tokens 19923 -n 3 -ngl 0 -t 6 -c 64 \
  --oracle-directory "$OUT" --oracle-cut 20 \
  --oracle-model-digest "$DIGEST" --oracle-source-revision "$REVISION"
