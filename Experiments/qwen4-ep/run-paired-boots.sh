#!/usr/bin/env bash
# Compare Strata's local process with two installed EP actors using one sealed reference.
# TTFT ends at the client for local runs and at the main Provider for EP.
set -euo pipefail
umask 077
here=$(cd "$(dirname "$0")" && pwd)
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
[[ "$pairs" =~ ^[1-9][0-9]*$ ]] || { echo "--pairs must be positive" >&2; exit 2; }
work="${work:-$(mktemp -d /tmp/spec285-pairs-XXXXXX)}"
mkdir -p "$work"
config_hash=$(sha256sum -- "$config")
set -C
exec 3>"$results"

append_rows() {
  python3 - "$config" "$pair" "$order" "$run" "$out" >&3 <<'END'
import hashlib
import json
from pathlib import Path
import sys

_, config, pair, order, run, out = sys.argv
settings = json.loads(Path(config).read_text())
reference = Path(settings["reference"]).read_bytes()
digest = hashlib.sha256(reference).hexdigest()
oracle = json.loads(reference)
if (digest != settings["referenceSha256"] or len(oracle["promptTokenIds"]) != 4096 or
        len(oracle["tokenIds"]) != 512 or oracle["maxNewTokens"] != 512):
    raise SystemExit("wrong sealed reference")
tokens = hashlib.sha256(json.dumps(oracle["tokenIds"]).encode()).hexdigest()
out = Path(out)
if run == "local":
    rows = [json.loads(line) for line in (out / "summary.jsonl").read_text().splitlines()]
    if ([row["round"] for row in rows] != [1, 2] or
            not all(row["token_match"] and row["tokens_sha256"] == tokens for row in rows)):
        raise SystemExit("local reference mismatch")
else:
    result = json.loads((out / "result.json").read_text())
    if (not result["success"] or result["forced"] or result["remainingGroups"] or
            any(result["exits"].values()) or not result["coverageMatch"] or
            not result["promptMatch"] or result["referenceSha256"] != digest or
            [r["phase"] for r in result["requests"]] != ["cold", "warm"]):
        raise SystemExit("EP coverage, reference or cleanup failed")
    # A successful receipt requires native EP_MATCH for both complete token streams.
    rows = [dict(round=i, ttft_s=r["ttftToProviderMs"] / 1000,
                 decode_tok_s=r["decodeTokensPerSecond"], total_s=r["requestSeconds"])
            for i, r in enumerate(result["requests"], 1)]
for row in rows:
    metrics = {key: row[key] for key in ("round", "ttft_s", "decode_tok_s", "total_s")}
    print(json.dumps(dict(metrics, pair=int(pair), order=order, run=run,
                          ttft_end="client" if run == "local" else "main-provider",
                          token_match=True, reference_tokens_sha256=tokens,
                          reference_sha256=digest), allow_nan=False))
END
}

for ((pair=1; pair<=pairs; pair++)); do
  if (( pair % 2 == 1 )); then order="local,ep"; else order="ep,local"; fi
  for run in ${order//,/ }; do
    out="$work/pair${pair}-$run"
    if [[ "$run" == "local" ]]; then
      python3 "$here/benchmark.py" "$config" "$out" --rounds 2
    else
      python3 "$here/run-expert-stream.py" "$config" "$out" --rounds 2 \
        --edge-mac --exact-decode-returns --exact-decode-dispatches --direction-mac
    fi
    if [[ $(sha256sum -- "$config") != "$config_hash" ]]; then
      echo "configuration changed during comparison" >&2
      exit 1
    fi
    append_rows
  done
done
echo "results: $results"
