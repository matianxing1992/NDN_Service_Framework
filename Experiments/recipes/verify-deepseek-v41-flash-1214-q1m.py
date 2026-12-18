#!/usr/bin/env python3
"""Compare the two MiniNDN turns with the pinned llama.cpp reference tokens."""
import argparse
import hashlib
import json
from pathlib import Path


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--deployment", required=True, type=Path)
    p.add_argument("--oracle", required=True, type=Path)
    p.add_argument("--output", required=True, type=Path)
    args = p.parse_args()
    reference = json.loads((args.oracle / "complete.json").read_bytes())
    expected = reference["generatedTokens"]
    rows = []
    for name in ("first", "repeat"):
        path = args.deployment / "output" / (name + ".json")
        document = json.loads(path.read_bytes())
        actual = document.get("tokenIds")
        rows.append({"turn": name, "path": str(path), "sha256": sha(path),
                     "tokenIds": actual, "matched": actual == expected})
    report = {
        "schema": "ndnsf-spec291-token-comparison-v1",
        "reference": {"path": str(args.oracle / "complete.json"),
                      "sha256": sha(args.oracle / "complete.json"),
                      "generatedTokens": expected},
        "turns": rows,
        "allMatched": all(row["matched"] for row in rows),
    }
    args.output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n",
                           encoding="utf-8")
    if not report["allMatched"]:
        raise SystemExit(1)
    print(json.dumps({"allMatched": True, "tokens": expected}, sort_keys=True))


if __name__ == "__main__":
    main()
