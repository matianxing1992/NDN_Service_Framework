"""Offline checks of the Spec 285 host launchers and preparation receipts."""

import hashlib
import io
import json
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tarfile

import pytest


EXPERIMENTS = Path(__file__).resolve().parents[2] / "Experiments"
EP = EXPERIMENTS / "qwen4-ep"


def test_shard_cache_verification_and_failure(tmp_path, monkeypatch):
    recipe = tmp_path / "recipe.json"
    model = tmp_path / "part.gguf"
    model.write_bytes(b"abc")
    marker = tmp_path / "READY.json"
    script = EXPERIMENTS / "prepare-qwen4-35b-a3b-gguf.py"
    monkeypatch.setattr(sys, "argv", [str(script), "--recipe", str(recipe),
                                      "--destination", str(tmp_path)])
    monkeypatch.setattr(shutil, "disk_usage", lambda path: type("Disk", (), {"free": 0}))
    shard = dict(file=model.name, bytes=3, digest="sha256:" + hashlib.sha256(b"abc").hexdigest())

    def prepare(shards):
        recipe.write_text(json.dumps(dict(schema="ndnsf-di-gguf-folder-v1", shards=shards)))
        runpy.run_path(str(script), run_name="__main__")

    prepare([shard])
    assert json.loads(marker.read_text())["shards"][0]["file"] == model.name
    model.write_bytes(b"bad")
    for shards in ([shard], [], [shard, shard], [dict(shard, file="../bad.gguf")],
                   [dict(shard, digest="md5:0")], [dict(shard, file="missing.gguf")]):
        with pytest.raises(SystemExit):
            prepare(shards)
        assert not marker.exists()


def test_cuda_staging_and_digest_failure(tmp_path, monkeypatch):
    script = EXPERIMENTS / "prepare-cuda-toolkit.py"
    tool = runpy.run_path(str(script))
    prefix = tmp_path / "cuda"
    unrelated = tmp_path / "cuda-staging"
    unrelated.mkdir()
    archives = tmp_path / "cuda-archives"
    archives.mkdir()
    package = archives / "nvcc.tar"
    with tarfile.open(package, "w") as archive:
        for name in ("root/bin/nvcc", "root/lib/file"):
            archive.addfile(tarfile.TarInfo(name), io.BytesIO())
    entry = dict(relative_path=package.name, sha256=hashlib.sha256(package.read_bytes()).hexdigest())
    metadata = archives / Path(tool["REDIST"]).name
    metadata.write_text(json.dumps({"cuda_nvcc": {"linux-x86_64": entry, "version": "12.8"}}))
    monkeypatch.setattr(sys, "argv", [str(script), "--prefix", str(prefix)])
    monkeypatch.setitem(tool["main"].__globals__, "COMPONENTS", ("cuda_nvcc",))
    tool["main"]()
    assert (prefix / "READY.json").is_file()
    assert unrelated.is_dir()
    package.write_bytes(b"wrong")
    with pytest.raises(SystemExit, match="digest mismatch"):
        tool["main"]()
    assert not (prefix / "READY.json").exists()


def test_paired_boot_arguments_and_receipts(tmp_path):
    # Isolate the shell orchestration. Native EP coverage is checked by C++ tests.
    launcher = shutil.copy(EP / "run-paired-boots.sh", tmp_path)
    ref = EP / "reference-4096-512-sm86-main-e21146d34.json"
    config = tmp_path / "config.json"
    shutil.copy(EP / "benchmark.py", tmp_path)
    child = tmp_path / "local.py"
    child.write_text("""
import json, os, sys
assert sys.argv[2:] == ['--max-context', '6144', '--ple-io', 'direct']
assert os.environ['STRATA_WINDOW_WARM'] == os.environ['STRATA_ROUTE_TAIL_SKIP'] == '0'
oracle = json.load(open(sys.argv[1]))
print('READY 6144', flush=True)
for request in sys.stdin:
    assert request.strip() == 'GEN 512 ' + ','.join(map(str, oracle['promptTokenIds']))
    for token in oracle['tokenIds']:
        print('T', token)
    print('DONE 512 4096', flush=True)
""")
    argv = [sys.executable, str(child), str(ref), "--max-context", "6144"]
    config.write_text(json.dumps(dict(reference=str(ref), arguments=argv, environment={},
                                      referenceSha256=hashlib.sha256(ref.read_bytes()).hexdigest())))
    (tmp_path / "run-expert-stream.py").write_text("""
import hashlib, json, os, pathlib, sys
config = json.loads(pathlib.Path(sys.argv[1]).read_text())
out = pathlib.Path(sys.argv[2])
out.mkdir()
assert sys.argv[3:5] == ['--rounds', '2']
assert sys.argv[5:] == ['--edge-mac', '--exact-decode-returns', '--exact-decode-dispatches',
                        '--direction-mac']
requests = [dict(phase=p, ttftToProviderMs=1500, decodeTokensPerSecond=3, requestSeconds=4)
            for p in ('cold', 'warm')]
(out / 'result.json').write_text(json.dumps(dict(
    requests=requests, success=True, forced=[], remainingGroups=[], exits={'main': 0},
    promptMatch=True, coverageMatch=not (out.parent / 'fail').exists(),
    referenceSha256=config['referenceSha256'])))
""")
    result = tmp_path / "results"
    command = ["bash", launcher, "--work", tmp_path, "--config", config,
               "--pairs", "2", "--results", result]
    subprocess.run(command, check=True)
    rows = [json.loads(line) for line in result.read_text().splitlines()]
    assert [row["run"] for row in rows] == ["local"] * 2 + ["ep"] * 4 + ["local"] * 2
    assert rows[2]["ttft_s"] == 1.5
    assert len({row["reference_tokens_sha256"] for row in rows}) == 1
    assert subprocess.run(command).returncode != 0
    assert len(result.read_text().splitlines()) == 8
    bad = tmp_path / "bad"
    bad.mkdir()
    (bad / "fail").touch()
    assert subprocess.run(command + ["--work", bad, "--results", bad / "results"]).returncode != 0
    assert len((bad / "results").read_text().splitlines()) == 2
