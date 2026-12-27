#!/usr/bin/env python3
"""Render a local MiniNDN profile for the frozen 1214 Q1_M CPU PP-2 candidate."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess


def sha(path):
    return "sha256:" + hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--requester", type=Path,
                   help="optional requester config; otherwise use explicit material paths")
    p.add_argument("--material-index", type=Path)
    p.add_argument("--role-index", type=Path)
    p.add_argument("--metadata", type=Path)
    p.add_argument("--source-manifest", type=Path, required=True)
    p.add_argument("--tokenizer", type=Path, required=True)
    p.add_argument("--input", type=Path, required=True)
    p.add_argument("--prompt-tokens", type=int, required=True)
    p.add_argument("--prompt-token-ids", type=int, nargs="+",
                   help="frozen prompt token IDs; length must match --prompt-tokens")
    p.add_argument("--block-position-policy-digest",
                   help="opt into blocks-v1 capture with this frozen position policy digest")
    p.add_argument("--topology", type=Path,
                   default=Path("tests/minindn/fixtures/spec291-deepseek-q1m.conf"))
    p.add_argument("--prefix", type=Path, default=Path("/usr/local"))
    p.add_argument("--release-manifest", type=Path,
                   default=Path("/usr/local/share/ndnsf/stack-install-manifest.json"))
    p.add_argument("--index-tool", type=Path, default=Path("/usr/local/bin/ndnsf-di-gguf-index"))
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--stage-root", type=Path,
                   help="prepared role directory root (default: requester parent)")
    p.add_argument("--model-name", default="/Model/DeepSeekV41Flash1214")
    p.add_argument("--source-revision", default="d84dcdef7b153330554f89c54070152486b12b8f")
    p.add_argument("--quantization", default="iq1-m-iq4-nl")
    p.add_argument("--cut", type=int, default=20)
    p.add_argument("--context-tokens", type=int, default=64)
    p.add_argument("--layer-count", type=int, default=40)
    p.add_argument("--metadata-budget-bytes", type=int, default=256 * 1024**3)
    p.add_argument("--storage-budget-bytes", type=int, default=600 * 1024**3)
    p.add_argument("--request-timeout-ms", type=int, default=3600000)
    p.add_argument("--no-progress-ms", type=int, default=900000)
    args = p.parse_args()
    if (args.block_position_policy_digest is None) != (args.prompt_token_ids is None):
        raise SystemExit("--prompt-token-ids and --block-position-policy-digest "
                         "are required together")
    if (args.prompt_token_ids is not None and
            len(args.prompt_token_ids) != args.prompt_tokens):
        raise SystemExit("--prompt-token-ids length must match --prompt-tokens")
    if (args.block_position_policy_digest is not None and
            not re.fullmatch(r"sha256:[0-9a-f]{64}", args.block_position_policy_digest)):
        raise SystemExit("--block-position-policy-digest must be sha256:<64 lowercase hex>")
    prompt_token_ids = args.prompt_token_ids
    if prompt_token_ids is None:
        if args.prompt_tokens != 1:
            raise SystemExit("--prompt-token-ids is required when --prompt-tokens != 1")
        prompt_token_ids = [19923]
    if args.requester:
        requester = json.loads(args.requester.read_bytes())
        source = requester["catalog"]["source"]
        stage_root = (args.stage_root or args.requester.parent).resolve()
        plan = json.loads(subprocess.run(
            [str(args.index_tool), "--pipeline-material", str(args.requester)],
            check=True, capture_output=True, text=True).stdout)
        roles = {row["role"]: row for row in plan["roles"]}
    else:
        if not (args.material_index and args.role_index and args.metadata):
            raise SystemExit("provide --requester or --material-index/--role-index/--metadata")
        material_index = args.material_index.resolve(strict=True)
        role_index = args.role_index.resolve(strict=True)
        role_document = json.loads(role_index.read_bytes())
        pin = role_document.get("materialIndexDigest")
        if not isinstance(pin, str) or not pin.startswith("sha256:"):
            raise SystemExit("role index has no materialIndexDigest")
        source = {"gguf_material_index": str(material_index),
                  "gguf_role_index": str(role_index),
                  "gguf_metadata_directory": str(args.metadata.resolve(strict=True)),
                  "digest": pin}
        inferred = material_index.parent
        if args.stage_root:
            stage_root = args.stage_root.resolve()
        elif inferred.name == "prepared":
            stage_root = inferred.parent
        else:
            stage_root = inferred
        total_bytes = sum(int(row.get("bytes", 0))
                          for row in json.loads(material_index.read_bytes()).get("shards", []))
        roles = {"Stage0": {"role": "Stage0", "sourceBytes": total_bytes},
                 "Stage1": {"role": "Stage1", "sourceBytes": total_bytes}}
    if set(roles) != {"Stage0", "Stage1"}:
        raise SystemExit("pipeline material must contain Stage0 and Stage1")
    if args.cut < 0 or args.cut >= args.layer_count:
        raise SystemExit("cut must be inside the 40-layer decoder")
    nodes = [
        {"id": "requester", "host": "requester", "cpus": 4,
         "nfd": {"mode": "managed", "address": "127.0.0.1", "port": 6363}},
        {"id": "provider0", "host": "provider0", "cpus": 7,
         "nfd": {"mode": "managed", "address": "127.0.0.1", "port": 6364}},
        {"id": "provider1", "host": "provider1", "cpus": 7,
         "nfd": {"mode": "managed", "address": "127.0.0.1", "port": 6365}},
        {"id": "router", "host": "router", "cpus": 1,
         "nfd": {"mode": "managed", "address": "127.0.0.1", "port": 6366}},
    ]
    limits = {
        "context_tokens": args.context_tokens, "threads": 6, "state_bytes": 4 * 1024**3,
        "host_expert_cache_bytes": 4 * 1024**3, "expert_workspace_bytes": 2 * 1024**3,
        "layer_workspace_bytes": 2 * 1024**3, "attention_workspace_bytes": 1024**3,
        "index_workspace_bytes": 1024**3, "compressor_workspace_bytes": 1024**3,
        "edge_workspace_bytes": 1024**3, "expert_tier": "nvme",
    }
    stages = []
    for role, node in (("Stage0", "provider0"), ("Stage1", "provider1")):
        row = roles[role]
        budget = {"weight_bytes": row["sourceBytes"], "workspace_bytes": 0, "kv_bytes": 0,
                  "activation_bytes": 0, "transient_bytes": 0, "safety_margin": 1.0}
        stages.append({"role": role, "node": node, "budget": budget,
                       "cpu_limits": dict(limits)})
    profile = {
        "schema": "ndnsf-experiment-gguf-profile-v1",
        "id": "deepseek-v41-flash-1214-q1m-cpu-pp2",
        "model_name": args.model_name,
        "source_revision": args.source_revision,
        "quantization": args.quantization,
        "cut": args.cut,
        "layer_count": args.layer_count,
        "request_timeout_ms": args.request_timeout_ms,
        "no_progress_ms": args.no_progress_ms,
        "storage_budget_bytes": args.storage_budget_bytes,
        "platform": {"kind": "minindn", "topology": str(args.topology.resolve(strict=True)),
                     "topology_sha256": sha(args.topology)},
        "release": {"prefix": str(args.prefix.resolve(strict=True)),
                    "manifest": str(args.release_manifest.resolve(strict=True))},
        "nodes": nodes,
        "stages": stages,
        "stageDirectories": {"Stage0": str(stage_root / "Stage0"),
                             "Stage1": str(stage_root / "Stage1")},
        "material": {
            "index": source["gguf_material_index"],
            "inventory": source["gguf_role_index"],
            "metadata": source["gguf_metadata_directory"],
            "pin": source["digest"],
            "manifest": str(args.source_manifest.resolve(strict=True)),
            "manifest_digest": sha(args.source_manifest),
            "metadata_budget_bytes": args.metadata_budget_bytes,
        },
        "workload": {"tokenizer": str(args.tokenizer.resolve(strict=True)),
                     "tokenizer_digest": sha(args.tokenizer),
                     "input": str(args.input.resolve(strict=True)),
                     "input_digest": sha(args.input),
                     "prompt_tokens": args.prompt_tokens,
                     "prompt_token_ids": prompt_token_ids},
        "oracle": {
            "vocabularySize": 129280, "hiddenSize": 5120,
            "layerOracle": {
                "expertCount": 384, "topK": 6, "engramLayers": [1, 14],
                "engramHeads": 24, "engramHeadWidth": 256, "engramRowCount": 768022850,
                "routeWeightAbsoluteTolerance": 1e-4, "sharedExpertAbsoluteTolerance": 1e-4,
                "engramRowsAbsoluteTolerance": 1e-4, "engramOutputAbsoluteTolerance": 1e-4,
            },
            "logitsAbsoluteTolerance": 1e-3, "stateAbsoluteTolerance": 1e-3,
        },
    }
    if args.block_position_policy_digest is not None:
        profile["oracle"].update(captureFormat="blocks-v1",
                                 positionPolicyDigest=args.block_position_policy_digest)
    args.output.write_text(json.dumps(profile, indent=2, sort_keys=True) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
