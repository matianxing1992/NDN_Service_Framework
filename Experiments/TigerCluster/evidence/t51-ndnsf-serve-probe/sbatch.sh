#!/bin/bash
#SBATCH -p bigTiger
#SBATCH -J ndnsf-gguf-probe
#SBATCH --cpus-per-task=16
#SBATCH --mem=140G
#SBATCH --time=00:30:00
#SBATCH -o /project/tma1/ndnsf-di/ndnsf-gguf-probe-%j.log
set -euo pipefail
SIF=/project/tma1/ndnsf-di/sif/candidate-spec272-76dac743-seal92a80508.sif
ROOT=/project/tma1/ndnsf-di
BIN=$ROOT/third_party/llama.cpp-b11870/build-cpu/bin
MODEL=$ROOT/models/deepseek-v41-flash-1017-gsq-rco-65d53bc8/source/DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00001-of-00006.gguf
export LD_LIBRARY_PATH=$ROOT/ndnsf-probe:$BIN
apptainer exec --env LD_LIBRARY_PATH="$LD_LIBRARY_PATH" --bind "$ROOT:$ROOT" "$SIF" bash -c "
set -euo pipefail
$ROOT/ndnsf-probe/gguf-serve-probe $BIN/ndnsf-di-gguf-runner $MODEL
"
