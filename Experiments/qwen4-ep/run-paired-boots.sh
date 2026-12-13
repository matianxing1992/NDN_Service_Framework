#!/usr/bin/env bash
# Run alternating all-local / EP-2 boots on one candidate and append one row per boot.
#
# Each boot runs the frozen 4096/512 workload twice.  The order alternates per pair so a
# slow first boot cannot bias the comparison.  Rows are appended to the results file as
# JSON lines: {"pair", "order", "run", "round", "ttft_s", "decode_tok_s", "total_s",
# "token_match", "tokens_sha256"}.
set -euo pipefail

repo=$(cd "$(dirname "$0")/../.." && pwd)
config=""
results=""
pairs=1
work=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --config) config="$2"; shift 2 ;;
    --results) results="$2"; shift 2 ;;
    --pairs) pairs="$2"; shift 2 ;;
    --work) work="$2"; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$config" || -z "$results" ]]; then
  echo "usage: run-paired-boots.sh --config CONFIG --results FILE [--pairs N] [--work DIR]" >&2
  exit 2
fi
work="${work:-$(mktemp -d /tmp/spec285-pairs-XXXXXX)}"
mkdir -p "$work"
: > "$results"

append_rows() {
  python3 - "$1" "$2" "$3" "$4" <<'PY'
import json, pathlib, sys
pair, order, run, path = sys.argv[1:5]
summary = pathlib.Path(path)
if not summary.exists():
    raise SystemExit(f"missing summary for {run}: {summary}")
for line in summary.read_text().splitlines():
    row = json.loads(line)
    print(json.dumps({
        "pair": int(pair), "order": order, "run": run, "round": row["round"],
        "ttft_s": row["ttft_s"], "decode_tok_s": row["decode_tok_s"],
        "total_s": row["total_s"], "token_match": row["token_match"],
        "tokens_sha256": row["tokens_sha256"],
    }))
PY
}

run_local() {
  local out="$1"
  rm -rf "$out"
  python3 "$repo/Experiments/qwen4-ep/benchmark.py" "$config" "$out" --rounds 2
}

run_ep() {
  local out="$1"
  rm -rf "$out"
  sudo -n env PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    /usr/bin/python3 "$repo/Experiments/qwen4-ep/run-real-ep.py" "$out" \
      --mtu 1500 --bounded --rows 1 --rounds 1 \
      --probe "$repo/build/exact-tensor-transport" \
      --benchmark "$repo/Experiments/qwen4-ep/benchmark.py" \
      --config "$config" --expert-layer 18 --remote-slots 64 --benchmark-rounds 2 \
      --library-dir "$repo/build" \
      --library-dir /usr/local/lib/ndnsf/llama-v1.1.1-cuda/lib \
      --library-dir /home/ndn/cuda-12.8/lib \
      --library-dir /opt/onnxruntime/lib \
      --library-dir /usr/lib/wsl/lib
}

for pair in $(seq 1 "$pairs"); do
  if (( pair % 2 == 1 )); then order="local,ep"; else order="ep,local"; fi
  for run in ${order//,/ }; do
    out="$work/pair${pair}-${run}"
    if [[ "$run" == "local" ]]; then
      run_local "$out"
      summary="$out/summary.jsonl"
    else
      run_ep "$out"
      summary="$out/benchmark/summary.jsonl"
    fi
    append_rows "$pair" "$order" "$run" "$summary" >> "$results"
  done
done

echo "results: $results"
