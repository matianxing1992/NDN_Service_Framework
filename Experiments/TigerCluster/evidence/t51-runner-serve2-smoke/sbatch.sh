#!/bin/bash
#SBATCH -p bigTiger
#SBATCH -J ndnsf-gguf-serve2
#SBATCH --cpus-per-task=16
#SBATCH --mem=140G
#SBATCH --time=01:00:00
#SBATCH -o /project/tma1/ndnsf-di/ndnsf-gguf-serve2-%j.log
set -euo pipefail
SIF=/project/tma1/ndnsf-di/sif/candidate-spec272-76dac743-seal92a80508.sif
ROOT=/project/tma1/ndnsf-di
BIN=$ROOT/third_party/llama.cpp-b11870/build-cpu/bin
MODEL=$ROOT/models/deepseek-v41-flash-1017-gsq-rco-65d53bc8/source/DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00001-of-00006.gguf
apptainer exec --bind "$ROOT:$ROOT" "$SIF" bash -c "
set -euo pipefail
export LD_LIBRARY_PATH=$BIN
printf '1\n1,2\n' | $BIN/ndnsf-di-gguf-runner -m $MODEL --serve -ngl 0 -t 16 -c 128 > /tmp/serve2.bin 2>/tmp/serve2.err
echo 'output bytes:' \$(stat -c %s /tmp/serve2.bin)
echo 'count1:' \$(od -An -tu4 -N4 /tmp/serve2.bin)
echo 'count2:' \$(od -An -tu4 -j517124 -N4 /tmp/serve2.bin)
tail -3 /tmp/serve2.err
"
