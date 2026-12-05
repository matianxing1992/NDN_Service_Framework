#!/usr/bin/env python3
"""Project a sealed Qwen4 catalog and frozen token inputs onto the local MiniNDN profile."""

import argparse
import json
from pathlib import Path
import shutil

from model_assets import file_digest, read_json, recipe_identity


MIB = 1 << 20
MAX_CAPTURE_ELEMENTS = 4 * (1 << 20)
MAX_REQUEST_CAPTURE_BYTES = 2 * (1 << 30)
TOPOLOGY = Path(__file__).resolve().parent / "Topology/spec270-wired-star.conf"


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def commitment(path):
    return dict(path=path.name, bytes=path.stat().st_size, sha256=file_digest(path))


def prepare(assets, fixture_path, output, timeout, capture, preparation_timeout=None):
    recipe_path, catalog_path = assets / "asset-recipe.json", assets / "catalog.json"
    recipe, catalog = read_json(recipe_path), read_json(catalog_path)
    fixture = read_json(fixture_path)
    contract, model = recipe["modelContract"], catalog["model"]
    source, bounds = catalog["source"], catalog["recipe"]
    if (bounds["backend_abi"] != "qwen4-onnxruntime-cpu-v1" or
            source["model_manifest_digest"] != "sha256:" + file_digest(assets / "asset-manifest.json")):
        raise ValueError("QWEN4_PROFILE_SOURCE_IDENTITY")
    if fixture["tokenizerSha256"] != recipe["files"]["tokenizer"]["sha256"]:
        raise ValueError("QWEN4_PROFILE_TOKENIZER_IDENTITY")
    if fixture["eosTokenIds"] != contract["eosTokenIds"]:
        raise ValueError("QWEN4_PROFILE_STOP_TOKEN_IDENTITY")
    plan = catalog["splitter"]["step_template_v2"]
    stages = [stage["unit_role_ids"] for stage in plan["stage_layout"]]
    if tuple(map(len, stages)) not in ((1,), (1, 1), (2,)):
        raise ValueError("QWEN4_PROFILE_ROLE_LAYOUT")
    roles = [role for stage in stages for role in stage]
    if capture in ("partials", "sums") and len(stages[0]) != 2:
        raise ValueError("QWEN4_PROFILE_EXPERT_CAPTURE_REQUIRES_EP2")
    pairs = [(value[0], catalog["state_outputs"][role][key][0])
             for role in roles for key, value in sorted(catalog["state_inputs"][role].items())]
    max_new = fixture["maxNewTokens"]
    inputs = fixture["turns"]
    if (type(max_new) is not int or max_new <= 0 or not isinstance(inputs, list) or len(inputs) != 2 or
            any(not isinstance(turn, list) or not turn or any(
                type(token) is not int or not 0 <= token < contract["vocabularySize"]
                for token in turn) for turn in inputs) or sum(map(len, inputs)) + 2 * max_new > 256):
        raise ValueError("QWEN4_PROFILE_FROZEN_TOKENS")
    if not 60_000 <= timeout <= 3_300_000:
        raise ValueError("QWEN4_PROFILE_TIMEOUT")
    if preparation_timeout is not None and not 1 <= preparation_timeout <= 3_600_000:
        raise ValueError("QWEN4_PROFILE_PREPARATION_TIMEOUT")
    if capture and max(map(len, inputs)) * contract["vocabularySize"] > MAX_CAPTURE_ELEMENTS:
        raise ValueError("QWEN4_PROFILE_CAPTURE_LOGITS_EXTENT")
    options = dict(tokenInputName="input_ids", eosTokenIds=contract["eosTokenIds"],
        maxNewTokens=max_new, outputMode="TOKEN_STREAMING", useCache=True, stopStrings=[],
        sampling=dict(mode="Greedy", topK=1, topP=1.0, temperature=0.0, repetitionPenalty=1.0, seed=275),
        stateInputNames=[left for left, _ in pairs], stateOutputNames=[right for _, right in pairs],
        stateSuccessorMap=",".join(f"{left}={right}" for left, right in pairs))
    source_bytes, assembled_bytes = bounds["max_source_bytes"], bounds["max_assembled_bytes"]
    output.mkdir(mode=0o700)
    try:
        for path in (recipe_path, catalog_path, TOPOLOGY):
            shutil.copyfile(path, output / path.name)
        options_path = output / "generation-options.json"
        write_json(options_path, options)
        nodes = ["router", "requester", "provider0", "provider1"]
        profile = dict(schema="ndnsf-experiment-local-profile-v1", id=recipe["assetId"],
            assetRecipe=commitment(output / recipe_path.name),
            catalog=commitment(output / catalog_path.name), generationOptions=commitment(options_path),
            model=dict(name=recipe["assetId"], repository=model["model_name"], family="qwen",
                       revision=model["source_revision"], precision=model["precision"],
                       quantization=model.get("quantization_subtype", "none")),
            canonicalGraphIdentity=source["canonical_graph_digest"],
            requestIdentities={key: "sha256:" + recipe_identity([key, model["adapter"]])
                               for key in ("taskDescriptor", "adapterComposition", "inputLayout")},
            budgets=dict(maxPreparedBytes=2 * source_bytes + assembled_bytes + 16 * MIB,
                         artifactCacheMaxMiB=(source_bytes + assembled_bytes + 65536 + MIB - 1) // MIB,
                         storageBytes=source_bytes + len(roles) * assembled_bytes + 4 * 1024 * MIB,
                         requestTimeoutMs=timeout, conversationRetentionMs=timeout + 300_000,
                         noProgressMs=timeout // 2, permissionWaitMs=15_000, bootstrapMs=30_000,
                         publicationMarginBytes=MIB, largeDataImsLimit=64, journalBytes=8 * MIB),
            platform=dict(kind="minindn", topology=commitment(output / TOPOLOGY.name),
                          default_node="router", actor_nodes={"requester": "requester"}),
            providers=[dict(node=f"provider{index}", roles=[role]) for index, role in enumerate(roles)],
            nodes=[dict(id=node, host=node, cpus=2) for node in nodes],
            plannerKind="native-qwen4-expert" if len(stages[0]) == 2 else "native-qwen4-pipeline",
            fixture=dict(tensor_name="input_ids", turns=[dict(input_tokens=turn) for turn in inputs]))
        if preparation_timeout is not None:
            profile["budgets"]["preparationTimeoutMs"] = preparation_timeout
        if capture:
            egress = roles.index(stages[-1][0])
            profile["providerCapture"] = {
                f"provider-{index}": {"capture-complete-kv-state": True,
                                      "capture-max-request-bytes": MAX_REQUEST_CAPTURE_BYTES,
                                      "capture-max-tensor-elements": MAX_CAPTURE_ELEMENTS}
                for index in range(len(roles))
            }
            profile["providerCapture"][f"provider-{egress}"]["capture-logits-output"] = ["logits"]
            if len(stages) == 2:
                profile["providerCapture"]["provider-0"]["capture-logits-output"] = [
                    "layer19.hidden0", "ple_input_ids", "position_ids",
                ]
            if capture in ("partials", "sums"):
                kind = "partial" if capture == "partials" else "routed"
                for rank in range(len(roles)):
                    names = profile["providerCapture"][f"provider-{rank}"].setdefault("capture-logits-output", [])
                    names.extend(f"layer{layer}.{kind}{rank}" for layer in range(contract["layers"]))
        path = output / "profile.json"
        write_json(path, profile)
        return path
    except BaseException:
        shutil.rmtree(output)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assets", type=Path, required=True, help="sealed assets with native catalog.json")
    parser.add_argument("--fixture", type=Path, required=True, help="two frozen token turns and maxNewTokens")
    parser.add_argument("--output", type=Path, required=True, help="new directory for the local profile")
    parser.add_argument("--request-timeout-ms", type=int, required=True)
    parser.add_argument("--preparation-timeout-ms", type=int,
                        help="independent Requester model-preparation budget (1..3600000 ms)")
    parser.add_argument("--capture", nargs="?", const="state", choices=("state", "partials", "sums"),
                        help="capture state and logits, optionally with EP2 partials or sums")
    args = parser.parse_args()
    try:
        print(prepare(args.assets, args.fixture, args.output, args.request_timeout_ms, args.capture,
                      args.preparation_timeout_ms))
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
