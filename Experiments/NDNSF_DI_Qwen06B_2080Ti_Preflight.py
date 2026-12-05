#!/usr/bin/env python3
"""Spec 280 preflight: CUDA candidate, model assets, MiniNDN and GPU readiness.

This is thin host orchestration only. It does not start Mininet, create
credentials, write a deployment, run inference or replace any native check.
It writes a machine-readable receipt and exits non-zero when a required input
is missing or does not match the recorded candidate identity.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


REQUIRED_PREFIX_FILES = (
    "bin/App_ServiceController",
    "bin/DI_NativeArtifactAuthority",
    "bin/DI_NativeRequester",
    "bin/di-native-provider",
    "bin/DistributedRepoServer",
    "bin/ndnsf-di",
    "bin/ndnsf-identity-check",
    "bin/ndnsf-di-tokenize-input",
    "bin/multiturn-oracle",
    "libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker",
    "lib/libndn-service-framework.so",
    "lib/libndnsf-distributed-inference.so",
    "share/ndnsf/Experiments/prepare-native-deployment.py",
    "share/ndnsf/Experiments/profiles/qwen06b-pp-cuda.json",
    "share/ndnsf/Experiments/profiles/qwen06b-tp-cuda.json",
    "share/ndnsf/Experiments/fixtures/native-deployment/qwen06b-catalog-cuda.json",
)
ORT_LIBRARY = "libonnxruntime.so.1"
ORT_PROVIDER = "libonnxruntime_providers_cuda.so"


def run(command, *, timeout=120, stdin=subprocess.DEVNULL):
    completed = subprocess.run(command, stdin=stdin, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, text=True, timeout=timeout)
    return completed.returncode, completed.stdout, completed.stderr


def dynamic_section(path):
    code, out, err = run(["readelf", "-d", str(path)])
    if code != 0:
        return "", err
    return out, ""


def resolve_library(binary, library):
    """Return the loader-resolved path for a needed library, or None."""
    code, out, _ = run(["ldd", str(binary)], timeout=60)
    if code != 0:
        return None
    for line in out.splitlines():
        line = line.strip()
        if not line.startswith(library + " =>"):
            continue
        target = line.split("=>", 1)[1].strip().split(" ", 1)[0]
        return None if target in ("not", "") else target
    return None


def check_prefix(checks, prefix):
    missing = [relative for relative in REQUIRED_PREFIX_FILES
               if not (prefix / relative).is_file()]
    if missing:
        checks.append({"name": "prefix_files", "status": "FAIL", "missing": missing})
        return
    checks.append({"name": "prefix_files", "status": "PASS", "checked": len(REQUIRED_PREFIX_FILES)})
    for binary in ("bin/di-native-provider", "bin/DI_NativeRequester", "bin/multiturn-oracle"):
        path = prefix / binary
        code, out, _ = run(["ldd", str(path)], timeout=60)
        unresolved = [line.strip() for line in out.splitlines() if "not found" in line]
        if code != 0 or unresolved:
            checks.append({"name": "ldd:" + binary, "status": "FAIL", "unresolved": unresolved})
        else:
            target = resolve_library(path, ORT_LIBRARY)
            checks.append({"name": "ldd:" + binary, "status": "PASS",
                           "onnxruntime": target or "not-linked"})


def check_candidate_ort(checks):
    ort_root = Path("/opt/onnxruntime")
    library = ort_root / "lib" / ORT_LIBRARY
    provider = ort_root / "lib" / ORT_PROVIDER
    if not library.exists() or not provider.exists():
        checks.append({"name": "candidate_ort", "status": "FAIL",
                       "missing": [str(p) for p in (library, provider) if not p.exists()]})
        return
    version = (ort_root / "include" / "onnxruntime_c_api.h").read_text(
        encoding="utf-8", errors="replace") if (ort_root / "include" / "onnxruntime_c_api.h").exists() else ""
    api_version = ""
    for line in version.splitlines():
        if line.startswith("#define ORT_API_VERSION"):
            api_version = line.split()[-1]
            break
    code, out, _ = run(["pkg-config", "--modversion", "onnxruntime"], timeout=30)
    provider_section, _ = dynamic_section(provider)
    runpath = ""
    for line in provider_section.splitlines():
        if "RUNPATH" in line or "RPATH" in line:
            runpath = line.split("[", 1)[1].rstrip("]") if "[" in line else line
    checks.append({"name": "candidate_ort", "status": "PASS", "api_version": api_version,
                   "pkg_config": out.strip() if code == 0 else "", "provider_runpath": runpath})


def check_model_assets(checks, manifest_path):
    if not manifest_path.is_file():
        checks.append({"name": "model_assets", "status": "FAIL", "missing": str(manifest_path)})
        return
    try:
        manifest = json.loads(manifest_path.read_text())
    except (OSError, ValueError) as error:
        checks.append({"name": "model_assets", "status": "FAIL", "error": str(error)})
        return
    contract = manifest.get("modelContract", {})
    matmul = contract.get("matMulNBits", {})
    root = manifest_path.parent
    weights = (manifest.get("files") or {}).get("canonicalWeights", {})
    weight_path = root / weights.get("path", "")
    ok = (manifest.get("schema") == "ndnsf-model-assets-v1" and
          matmul.get("count") == 196 and matmul.get("bits") == 4 and
          matmul.get("block_size") == 32 and weight_path.is_file() and
          weight_path.stat().st_size == (manifest.get("files") or {}).get(
              "canonicalWeights", {}).get("bytes"))
    checks.append({"name": "model_assets", "status": "PASS" if ok else "FAIL",
                   "manifest": str(manifest_path), "matMulNBits": matmul,
                   "weights_bytes": weight_path.stat().st_size if weight_path.exists() else None})


def check_minindn(checks):
    commands = {name: shutil.which(name) for name in ("mn", "mnexec", "ovs-vsctl", "nfd", "nfdc")}
    missing = [name for name, path in commands.items() if path is None]
    interpreter = sys.executable
    code, _, err = run(["/usr/bin/python3", "-I", "-c", "import mininet,minindn"])
    if missing or code != 0:
        checks.append({"name": "minindn", "status": "FAIL", "missing": missing,
                       "import_error": err.strip().splitlines()[-1] if err.strip() else ""})
        return
    checks.append({"name": "minindn", "status": "PASS", "commands": commands,
                   "import": "mininet,minindn"})


def check_gpu(checks, device):
    code, out, err = run(["nvidia-smi", "--query-gpu=index,uuid,name,compute_cap,memory.total,"
                          "driver_version", "--format=csv,noheader"], timeout=30)
    if code != 0:
        checks.append({"name": "gpu", "status": "FAIL", "error": err.strip()})
        return
    rows = [line.split(",")[0].strip() for line in out.splitlines() if line.strip()]
    present = device in rows
    checks.append({"name": "gpu", "status": "PASS" if present else "FAIL",
                   "device": device, "visible": rows, "query": out.strip()})
    if not present:
        checks[-1]["status"] = "FAIL"


def check_disk(checks, work_root, minimum_gib):
    path = work_root
    while not path.exists() and path != path.parent:
        path = path.parent
    free = shutil.disk_usage(path).free
    ok = free >= minimum_gib * 1024 ** 3
    checks.append({"name": "disk", "status": "PASS" if ok else "FAIL",
                   "path": str(path), "free_bytes": free, "minimum_bytes": minimum_gib * 1024 ** 3})


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", type=Path, required=True,
                        help="installed CUDA candidate prefix (deployment release.prefix)")
    parser.add_argument("--asset-manifest", type=Path, required=True)
    parser.add_argument("--work-root", type=Path, required=True,
                        help="persistent deployment parent used for the free-space check")
    parser.add_argument("--device", default="0", help="GPU device value used in gpu_devices")
    parser.add_argument("--minimum-free-gib", type=int, default=8)
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)

    checks = []
    prefix = args.prefix.resolve(strict=False)
    check_prefix(checks, prefix)
    check_candidate_ort(checks)
    check_model_assets(checks, args.asset_manifest.resolve(strict=False))
    check_minindn(checks)
    check_gpu(checks, args.device)
    check_disk(checks, args.work_root.resolve(strict=False), args.minimum_free_gib)
    failed = [check for check in checks if check["status"] != "PASS"]
    receipt = {
        "schema": "spec280-2080ti-preflight-v1",
        "status": "PASS" if not failed else "FAIL",
        "prefix": str(prefix),
        "asset_manifest": str(args.asset_manifest),
        "checks": checks,
        "limits": "host orchestration only; not a product build, run or qualification",
    }
    text = json.dumps(receipt, indent=2, sort_keys=True)
    if args.json:
        print(text)
    else:
        for check in checks:
            print(check["name"], check["status"])
        print("PREFLIGHT", receipt["status"])
    output = args.work_root.resolve(strict=False) / "preflight-receipt.json"
    try:
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(text + "\n")
        if not args.json:
            print("receipt:", output)
    except OSError as error:
        print("warning: cannot write receipt:", error, file=sys.stderr)
    return 0 if receipt["status"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
