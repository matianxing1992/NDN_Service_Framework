#!/usr/bin/env python3
"""Stage the frozen T52 weights and capture the independent native CPU reference."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import shutil
import subprocess
import tempfile
import time


def read_json(path):
    return json.loads(path.read_bytes())


def source_files(model, policy):
    manifest_path = model / "source-manifest.json"
    manifest_bytes = manifest_path.read_bytes()
    manifest = json.loads(manifest_bytes)
    if ("sha256:" + hashlib.sha256(manifest_bytes).hexdigest() != policy["modelDigest"] or
            manifest["revision"] != policy["sourceRevision"]):
        raise ValueError("GGUF source manifest differs from the oracle policy")
    rows = manifest["files"]
    stem = "DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS"
    names = [f"{stem}-{part:05d}-of-00006.gguf" for part in range(1, 6)]
    names.append("DeepSeek-V4.1-Flash-Engram-IQ4_NL.gguf")
    if len(rows) != len(names) or set(row["path"] for row in rows) != set(names):
        raise ValueError("GGUF manifest does not contain the six frozen source files")
    if sum(row["bytes"] for row in rows) != manifest["totalBytes"]:
        raise ValueError("GGUF source manifest byte count differs")
    for row in rows:
        path = model / "source" / row["path"]
        if (path.is_symlink() or not path.is_file() or path.stat().st_size != row["bytes"] or
                not re.fullmatch(r"[0-9a-f]{64}", row["sha256"])):
            raise ValueError(f"invalid GGUF source file identity: {path}")
    return rows, names[0], f"{stem}-00006-of-00006.gguf", names[-1], manifest["totalBytes"]


def stage_model(model, staged, rows, last_shard, engram):
    staged.mkdir()
    for row in rows:
        name = row["path"]
        digest = hashlib.sha256()
        size = 0
        with (model / "source" / name).open("rb") as source, (staged / name).open("xb") as target:
            for chunk in iter(lambda: source.read(8 * 1024 * 1024), b""):
                size += len(chunk)
                if size > row["bytes"]:
                    raise ValueError(f"GGUF source grew during staging: {name}")
                digest.update(chunk)
                target.write(chunk)
        if size != row["bytes"] or digest.hexdigest() != row["sha256"]:
            raise ValueError(f"GGUF digest mismatch during reference staging: {name}")
    (staged / last_shard).symlink_to(engram)


def reference_paths(receipt):
    dependencies = receipt / "dependencies.sha256"
    entries = [line.split(maxsplit=1) for line in dependencies.read_text().splitlines()]
    images = [(digest, Path(path)) for digest, path in entries if path.endswith(".sif")]
    libraries = [Path(path) for _, path in entries if path.endswith(".so")]
    if (len(images) != 1 or len(libraries) != 4 or
            {path.name for path in libraries} != {"libllama.so", "libggml.so", "libggml-base.so",
                                                   "libggml-cpu.so"} or
            len({path.parent for path in libraries}) != 1 or
            len(entries) != len(images) + len(libraries) or
            any(not Path(path).is_absolute() for _, path in entries)):
        raise ValueError("unexpected upstream reference dependencies")
    runner = (receipt / "ndnsf-di-gguf-runner").resolve(strict=True)
    runner_manifest = receipt / "runner.sha256"
    runner_digest, path = runner_manifest.read_text().strip().split(maxsplit=1)
    if Path(path) != runner:
        raise ValueError("reference executable path differs from the build receipt")
    subprocess.run(["sha256sum", "--check", "--strict", runner_manifest, dependencies],
                   check=True, timeout=600)
    image_digest, image = images[0]
    return runner, runner_digest, image, image_digest, libraries[0].parent


def run(args):
    policy_bytes = args.policy.read_bytes()
    policy = json.loads(policy_bytes)
    if (policy["schema"] != "ndnsf-di-gguf-pp-oracle-v1" or policy["layerCount"] != 40 or
            policy["cut"] != 20 or policy["context"] != 64 or policy["eosToken"] != 1 or
            policy["minNewTokens"] != 3 or policy["maxNewTokens"] != 3 or
            policy["promptTokens"] != [671, 6102, 294, 8760, 344]):
        raise ValueError("reference requires the frozen 1017 cut-20 workload")
    rows, first, last, engram, total = source_files(args.model, policy)
    job = os.environ["SLURM_JOB_ID"]
    threads = int(os.environ["SLURM_CPUS_PER_TASK"])
    mounts = json.loads(subprocess.check_output(
        ["findmnt", "--json", "--mountpoint", "/tmp", "--output", "SOURCE,FSROOT"], timeout=5))
    mount, = mounts["filesystems"]
    if not mount["source"].startswith("/dev/") or job not in Path(mount["fsroot"]).parts:
        raise ValueError("reference requires the allocation's private /tmp mount")
    if shutil.disk_usage("/tmp").free < total + (2 << 30):
        raise ValueError("insufficient job-local space for the complete reference model")
    runner, runner_digest, image, image_digest, libraries = reference_paths(args.reference_build)
    args.output.mkdir(mode=0o700)
    with tempfile.TemporaryDirectory(prefix=f"ndnsf-reference-{job}.", dir="/tmp") as scratch:
        root = Path(scratch)
        for name in ("home", "work", "tmp", "cache"):
            (root / name).mkdir(mode=0o700)
        env = dict(os.environ, TMPDIR=str(root / "tmp"), APPTAINER_TMPDIR=str(root / "tmp"),
                   APPTAINER_CACHEDIR=str(root / "cache"))
        staged = root / "weights"
        begin = time.monotonic()
        stage_model(args.model, staged, rows, last, engram)
        staged_seconds = time.monotonic() - begin
        capture = root / "oracle"
        tokens = ",".join(map(str, policy["promptTokens"]))
        command = [args.apptainer, "exec", "--cleanenv", "--containall", "--no-mount",
                   "cwd,hostfs,bind-paths", "--pwd", "/", "--workdir", root / "work",
                   "--home", f"{root / 'home'}:/home/ndnsf-smoke", "--bind", f"{root}:{root}:rw",
                   "--bind", f"{staged}:{staged}:ro"]
        for directory in (runner.parent, libraries):
            command.extend(("--bind", f"{directory}:{directory}:ro"))
        command.extend((image, "env", f"LD_LIBRARY_PATH={libraries}", runner,
                        "-m", staged / first, "--tokens", tokens, "-n", "3", "-c", "64",
                        "-t", str(threads), "--oracle-directory", capture, "--oracle-cut", "20",
                        "--oracle-model-digest", policy["modelDigest"],
                        "--oracle-source-revision", policy["sourceRevision"]))
        begin = time.monotonic()
        try:
            with (args.output / "runner.log").open("x") as log:
                subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT,
                               timeout=1800, check=True)
        finally:
            if capture.is_dir():
                shutil.copytree(capture, args.output / "oracle")
        inference_seconds = time.monotonic() - begin
        complete = read_json(capture / "complete.json")
        if (any(complete[key] != policy[key] for key in
                ("promptTokens", "cut", "context", "eosToken", "maxNewTokens")) or
                len(complete["generatedTokens"]) != policy["minNewTokens"] or
                any(not (folder / f"epoch-{i}.json").is_file()
                    for folder in (capture, capture / "layers") for i in range(3))):
            raise ValueError("native reference did not capture the three frozen epochs")
        receipt = dict(job=job, modelDigest=policy["modelDigest"], sourceRevision=policy["sourceRevision"],
                       policySha256="sha256:" + hashlib.sha256(policy_bytes).hexdigest(),
                       runner=str(runner), runnerSha256="sha256:" + runner_digest,
                       image=str(image), imageSha256="sha256:" + image_digest,
                       threads=threads, stagedBytes=total,
                       stagingSeconds=staged_seconds, inferenceSeconds=inference_seconds,
                       childMaxRssKiB=resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss,
                       generatedTokens=complete["generatedTokens"])
    with (args.output / "reference.json").open("x") as stream:
        json.dump(dict(receipt, scratchReleased=not root.exists()), stream, sort_keys=True, indent=2)
        stream.write("\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--policy", required=True, type=Path)
    parser.add_argument("--model", required=True, type=Path)
    parser.add_argument("--reference-build", required=True, type=Path)
    parser.add_argument("--apptainer", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    os.umask(0o077)
    run(parser.parse_args())
