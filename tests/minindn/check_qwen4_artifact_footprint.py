#!/usr/bin/env python3
"""Account for the assembled files admitted by Qwen4 Providers in a local run."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import stat

from ndnsf_distributed_inference.ops.deployment_config import load_deployment, provider_cache_path

from check_qwen4_local_transfers import ROLES, requests


def regular_file(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_size == 0:
        raise ValueError(f"expected a nonempty assembled file: {path}")
    return info


def graph_bytes(path, digest):
    info = regular_file(path)
    actual = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            actual.update(chunk)
    if "sha256:" + actual.hexdigest() != digest:
        raise ValueError(f"assembled graph digest differs: {path.name}")
    return info.st_size


def check_artifact(cache, identity, rows):
    if len(rows) != 2:
        raise ValueError(f"expected two Provider requests for {identity}")
    role, artifact, model = (rows[0][key] for key in ("role", "admittedArtifactDigest",
                                                     "admittedModelDigest"))
    expected_entries = rows[0]["sealedComputeEntries"]
    if not artifact or not model or not expected_entries:
        raise ValueError(f"missing admitted artifact identity for {role}")
    for row in rows:
        evidence = row["finalExecutionEvidence"]
        if (row["role"] != role or row["admittedArtifactDigest"] != artifact or
                row["admittedModelDigest"] != model or row["sealedComputeEntries"] != expected_entries or
                row["provider"] != identity or not row["completionAdmitted"] or
                evidence["artifactDigests"].get(role) != artifact or evidence["modelDigest"] != model or
                not evidence["loadCompleted"] or not evidence["realCompute"] or
                evidence["runnerKind"] != "onnxruntime-cpu" or evidence["device"]["kind"] != "cpu"):
            raise ValueError(f"artifact was not admitted and executed by the same CPU role: {role}")
    matches = []
    for path in cache.glob("assembled/*/*/manifest.json"):
        regular_file(path)
        manifest = json.loads(path.read_text(encoding="utf-8"))
        if (manifest.get("signer"), manifest.get("role"), manifest.get("artifactDigest"),
                manifest.get("modelManifestDigest")) == (identity, role, artifact, model):
            matches.append((path.parent, manifest))
    if len(matches) != 1:
        raise ValueError(f"expected one assembled artifact bound to native admission for {role}")
    directory, manifest = matches[0]
    if (manifest["schema"] != "ndnsf-di-assembled-onnx-v2" or
            manifest["backendAbi"] != "qwen4-onnxruntime-cpu-v1"):
        raise ValueError(f"expected the Qwen4 external-weight file set for {role}")
    graph = graph_bytes(directory / "model.onnx", manifest["assembledModelDigest"])
    weight = regular_file(directory / "model.onnx.data")
    if graph != manifest["assembledModelBytes"] or weight.st_size != manifest["externalInitializerBytes"]:
        raise ValueError(f"assembled file sizes differ for {role}")
    entries = {}
    for path in sorted(directory.glob("entry-*.onnx")):
        match = re.fullmatch(r"entry-([0-9a-f]{64})\.onnx", path.name)
        if not match:
            raise ValueError(f"invalid assembled entry filename: {path.name}")
        digest = "sha256:" + match[1]
        entries[digest] = graph_bytes(path, digest)
    if len(entries) != len(expected_entries):
        raise ValueError(f"assembled graph entry count differs for {role}")
    fragment_bytes = sum(regular_file(path).st_size
                         for path in (cache / "material" / "sha256").glob("*/*"))
    return dict(role=role, provider=identity, artifactDigest=artifact, modelManifestDigest=model,
                fileSetDigest=manifest["assembledFileSetDigest"], roleGraphBytes=graph,
                initializerBytes=weight.st_size, initializerAllocatedBytes=weight.st_blocks * 512,
                initializerDigest=manifest["externalInitializerDigest"],
                entryGraphBytes=sum(entries.values()), entryGraphs=entries,
                materialFragmentBytes=fragment_bytes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("layout", choices=ROLES)
    parser.add_argument("config", type=Path)
    parser.add_argument("summaries", type=Path)
    args = parser.parse_args()
    try:
        config = load_deployment(args.config)
        reports = []
        for actor in config["actors"]:
            if actor["kind"] != "provider" or actor["external"]:
                continue
            identity = actor["identity"]
            cache = actor["parameters"].get("artifact-cache-dir") or provider_cache_path(
                config["storage"]["cache_root"], identity)
            reports.append(check_artifact(Path(cache), identity, requests(
                args.summaries / f"{actor['id']}-statistics.jsonl")))
        if sorted(row["role"] for row in reports) != sorted(ROLES[args.layout]):
            raise ValueError("Provider artifact roles differ from the planned layout")
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(dict(layout=args.layout, scope="admitted-onnx-cache-files", providers=reports),
                     indent=2))


if __name__ == "__main__":
    main()
