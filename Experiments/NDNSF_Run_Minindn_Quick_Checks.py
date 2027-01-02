#!/usr/bin/env python3
"""Run short health checks for current NDNSF MiniNDN experiment scripts."""

from __future__ import annotations

import argparse
import json
import os
import pwd
import site
import subprocess
import sys
import time
from dataclasses import dataclass, replace
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]


def python_path() -> str:
    entries = [
        str(REPO / "NDNSF-DistributedInference"),
        str(REPO / "pythonWrapper"),
        str(REPO / "Experiments"),
        site.getusersitepackages(),
    ]
    sudo_user = os.environ.get("SUDO_USER")
    if sudo_user:
        try:
            sudo_home = pwd.getpwnam(sudo_user).pw_dir
            version = f"python{sys.version_info.major}.{sys.version_info.minor}"
            entries.append(str(Path(sudo_home) / ".local/lib" / version / "site-packages"))
        except KeyError:
            pass
    if os.environ.get("PYTHONPATH"):
        entries.append(os.environ["PYTHONPATH"])
    deduped = []
    for entry in entries:
        if entry and entry not in deduped:
            deduped.append(entry)
    return ":".join(deduped)


@dataclass(frozen=True)
class QuickCheck:
    name: str
    command: tuple[str, ...]
    marker: str
    timeout_s: int
    description: str
    use_sudo: bool = False


def fidelity_declaration(check: QuickCheck) -> dict[str, object]:
    """Declare diagnostic fidelity without promoting a quick check to a gate."""
    if check.name == "script-sanity":
        tier = "STATIC"
        real = ["Python parser"]
        simulated = ["NDNSF runtime", "MiniNDN", "model execution"]
    elif check.name == "script-quick-smokes":
        tier = "FIXTURE"
        real = ["Python control flow"]
        simulated = ["MiniNDN", "NDN transport", "model execution"]
    elif check.name == "di-llama-server":
        tier = "HOST_PROCESS"
        real = ["installed native Requester and Provider", "MiniNDN/NFD", "persistent Repo storage"]
        simulated = ["toy GGUF materials and HTTP model backend"]
    elif check.name == "ndnsf-lp-hello":
        tier = "HOST_PROCESS"
        real = ["installed C++ HELLO", "standalone LP", "MiniNDN/NFD"]
        simulated = ["wired network topology"]
    elif check.name in {
        "ndnsf-python-hello",
        "di-minindn-native",
        "di-llama-server-minindn",
    }:
        # These launch real processes/MiniNDN, but they do not implement the
        # complete Spec 165 multi-prompt/token/lineage evidence contract.
        tier = "HOST_PROCESS"
        real = ["process runtime", "MiniNDN/NFD where selected"]
        simulated = ["Spec165 deployment evidence contract"]
    else:
        tier = "FIXTURE"
        real = ["implemented diagnostic code"]
        simulated = ["deployment environment or workload"]
    return {
        "schemaVersion": 1,
        "caseId": check.name,
        "fidelityTier": tier,
        "realComponents": real,
        "simulatedComponents": simulated,
        "deploymentAuthorizing": False,
    }


def checks() -> dict[str, QuickCheck]:
    return {
        "script-sanity": QuickCheck(
            name="script-sanity",
            command=(
                "bash", "-lc",
                "python3 -m py_compile "
                "Experiments/NDNSF_AI_Collaboration_Minindn.py "
                "Experiments/NDNSF_DI_PyTorch2x2_Minindn.py "
                "Experiments/NDNSF_DI_Yolo2x2_Minindn.py "
                "Experiments/NDNSF_DI_Yolo2x2_Repo_Minindn.py "
                "Experiments/NDNSF_DI_RuntimeCompatibility_Smoke.py "
                "Experiments/NDNSF_DI_LlmPipeline_Smoke.py "
                "Experiments/NDNSF_DI_TransformersPipeline_LocalSmoke.py "
                "Experiments/NDNSF_DI_QwenPipeline_LocalProof.py "
                "Experiments/NDNSF_DI_LlamaServer_Smoke.py "
                "Experiments/NDNSF_DI_LlamaServer_Minindn.py "
                "tests/minindn/run-spec236-llama-chat.py "
                "Experiments/NDNSF_DI_NativeTracer_Minindn.py "
                "tests/minindn/run-spec236-native-workload.py "
                "Experiments/NDNSF_Python_Hello_Minindn.py "
                "Experiments/NDNSF_Python_Minindn_Perf.py "
                "Experiments/NDNSF_TokenBootstrap_Minindn.py "
                "Experiments/lp_bootstrap.py "
                "Experiments/NDNSF_NetworkProbeCalibration_Minindn.py "
                "Experiments/NDNSF_TextToImage_Status_Minindn.py "
                "Experiments/NDNSF_UAV_GUI_Minindn.py "
                "Experiments/NDNSF_Run_Minindn_Quick_Checks.py && "
                "bash -n Experiments/run_deployment_lifecycle_experiment.sh && "
                "echo NDNSF_MININDN_SCRIPT_SANITY_OK",
            ),
            marker="NDNSF_MININDN_SCRIPT_SANITY_OK",
            timeout_s=60,
            description="Syntax/import sanity for updated NDNSF/Repo/DI/UAV MiniNDN scripts",
        ),
        "script-quick-smokes": QuickCheck(
            name="script-quick-smokes",
            command=(
                "bash", "-lc",
                "python3 Experiments/NDNSF_AI_Collaboration_Minindn.py --quick-smoke && "
                "python3 Experiments/NDNSF_DI_PyTorch2x2_Minindn.py --quick-smoke && "
                "python3 Experiments/NDNSF_DI_Yolo2x2_Repo_Minindn.py --quick-smoke && "
                "python3 Experiments/NDNSF_TextToImage_Status_Minindn.py --quick-smoke && "
                "echo NDNSF_MININDN_SCRIPT_QUICK_SMOKES_OK",
            ),
            marker="NDNSF_MININDN_SCRIPT_QUICK_SMOKES_OK",
            timeout_s=60,
            description="No-MiniNDN quick-smoke branches for longer NDNSF/Repo/DI experiment scripts",
        ),
        "ndnsf-python-hello": QuickCheck(
            name="ndnsf-python-hello",
            command=(
                "python3", "Experiments/NDNSF_Python_Hello_Minindn.py",
                "--startup-wait-s", "2",
                "--controller-wait-s", "2",
                "--ack-timeout-ms", "1000",
                "--timeout-ms", "5000",
                "--output-dir", "results/quick_checks/python_hello",
            ),
            marker="PYTHON_HELLO_MININDN_OK",
            timeout_s=180,
            description="NDNSF Python HELLO MiniNDN smoke on AI_Lab.conf",
            use_sudo=True,
        ),
        "ndnsf-lp-hello": QuickCheck(
            name="ndnsf-lp-hello",
            command=(
                "python3", "Experiments/NDNSF_TokenBootstrap_Minindn.py",
                "--bootstrap", "lp",
            ),
            marker="LP_BOOTSTRAP_MININDN_OK",
            timeout_s=180,
            description="Installed C++ HELLO with standalone LP bootstrap in real MiniNDN",
            use_sudo=True,
        ),
        "di-local": QuickCheck(
            name="di-local",
            command=(
                "python3", "Experiments/NDNSF_DI_Run_Minindn_Regressions.py",
                "--case", "yolo-layout-local",
                "--layout", "2x2",
                "--parallel-detect-scale-shards",
            ),
            marker="NDNSF_DI_REGRESSION_SUITE_OK case=yolo-layout-local",
            timeout_s=180,
            description="DI planner/local layout smoke without MiniNDN",
        ),
        "di-runtime-compat": QuickCheck(
            name="di-runtime-compat",
            command=(
                "python3", "Experiments/NDNSF_DI_Run_Minindn_Regressions.py",
                "--case", "runtime-compat",
            ),
            marker="NDNSF_DI_REGRESSION_SUITE_OK case=runtime-compat",
            timeout_s=60,
            description="DI planner/policy/LLM CLI runtime compatibility contract",
        ),
        "di-llm-pipeline": QuickCheck(
            name="di-llm-pipeline",
            command=(
                "python3", "Experiments/NDNSF_DI_Run_Minindn_Regressions.py",
                "--case", "llm-pipeline-local",
            ),
            marker="NDNSF_DI_REGRESSION_SUITE_OK case=llm-pipeline-local",
            timeout_s=60,
            description="DI LLM pipeline schema v2 and fake multi-stage execution smoke",
        ),
        "di-transformers-pipeline-local": QuickCheck(
            name="di-transformers-pipeline-local",
            command=(
                "python3", "Experiments/NDNSF_DI_TransformersPipeline_LocalSmoke.py",
                "--self-test-tiny-llama",
                "--stages", "2",
            ),
            marker="NDNSF_DI_TRANSFORMERS_PIPELINE_SMOKE_OK",
            timeout_s=60,
            description="DI local Transformers layer-pipeline correctness smoke with tiny Llama",
        ),
        "di-native-readiness-unit": QuickCheck(
            name="di-native-readiness-unit",
            command=(
                "bash", "-lc",
                "./waf build --targets=unit-tests && "
                "build/unit-tests "
                "--run_test=NativeProviderReadinessAckControlsSelectionEligibility "
                "--catch_system_errors=no && "
                "echo NDNSF_DI_NATIVE_READINESS_UNIT_OK",
            ),
            marker="NDNSF_DI_NATIVE_READINESS_UNIT_OK",
            timeout_s=180,
            description=(
                "DI native provider readiness lifecycle unit regression "
                "(installing/failed ACKs stay negative; ready ACK becomes selectable)"
            ),
        ),
        "di-llama-server": QuickCheck(
            name="di-llama-server",
            command=(
                "python3", "Experiments/NDNSF_DI_Run_Minindn_Regressions.py",
                "--case", "llama-server-local",
            ),
            marker="NDNSF_DI_REGRESSION_SUITE_OK case=llama-server-local",
            timeout_s=300,
            description="Installed native GGUF chat and persistent Repo cache smoke",
        ),
        "uav-quick": QuickCheck(
            name="uav-quick",
            command=("python3", "Experiments/NDNSF_UAV_GUI_Minindn.py", "--quick-smoke"),
            marker="NDNSF_UAV_GUI_MININDN_QUICK_SMOKE_OK",
            timeout_s=30,
            description="UAV launcher/config quick smoke without starting GUI",
        ),
        "di-minindn-native": QuickCheck(
            name="di-minindn-native",
            command=(
                "python3", "Experiments/NDNSF_DI_Run_Minindn_Regressions.py",
                "--case", "yolo-2x2",
            ),
            marker="NDNSF_DI_REGRESSION_SUITE_OK case=yolo-2x2",
            timeout_s=720,
            description="DI YOLO 2x2 native-provider MiniNDN smoke; slower optional check",
        ),
        "di-llama-server-minindn": QuickCheck(
            name="di-llama-server-minindn",
            command=(
                "python3", "Experiments/NDNSF_DI_Run_Minindn_Regressions.py",
                "--case", "llama-server-minindn",
            ),
            marker="NDNSF_DI_REGRESSION_SUITE_OK case=llama-server-minindn",
            timeout_s=300,
            description="DI Qwen GGUF + llama-server repo-backed MiniNDN smoke; slower optional check",
        ),
    }


def command_with_environment(check: QuickCheck) -> list[str]:
    env_prefix = ["env", f"PYTHONPATH={python_path()}"]
    command = [*env_prefix, *check.command]
    if check.use_sudo and os.geteuid() != 0:
        command = ["sudo", "-E", *command]
    return command


def run_check(check: QuickCheck) -> None:
    print(
        "NDNSF_QUICK_CHECK_FIDELITY "
        + json.dumps(
            fidelity_declaration(check),
            sort_keys=True,
            separators=(",", ":"),
        ),
        flush=True,
    )
    print(f"NDNSF_QUICK_CHECK_START case={check.name} desc={check.description}", flush=True)
    start = time.time()
    proc = subprocess.run(
        ["timeout", str(check.timeout_s), *command_with_environment(check)],
        cwd=str(REPO),
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    elapsed = time.time() - start
    print(proc.stdout, end="" if proc.stdout.endswith("\n") else "\n")
    if proc.returncode != 0 or check.marker not in proc.stdout:
        print(
            f"NDNSF_QUICK_CHECK_FAIL case={check.name} "
            f"returncode={proc.returncode} elapsed_s={elapsed:.1f}",
            file=sys.stderr,
        )
        raise SystemExit(proc.returncode or 1)
    print(
        f"NDNSF_QUICK_CHECK_OK case={check.name} "
        f"marker={check.marker} elapsed_s={elapsed:.1f}",
        flush=True,
    )


def selected_checks(selection: str, include_di_minindn: bool,
                    include_llama_server: bool = False) -> list[QuickCheck]:
    all_checks = checks()
    if selection != "all":
        return [all_checks[selection]]
    names = [
        "script-sanity",
        "script-quick-smokes",
        "ndnsf-python-hello",
        "di-runtime-compat",
        "di-llm-pipeline",
        "di-transformers-pipeline-local",
        "di-native-readiness-unit",
        "di-local",
        "uav-quick",
    ]
    if include_llama_server:
        names.append("di-llama-server")
    if include_di_minindn:
        names.append("di-minindn-native")
        names.append("di-llama-server-minindn")
    return [all_checks[name] for name in names]


def main() -> int:
    all_checks = checks()
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--case",
        choices=[*all_checks.keys(), "all"],
        default="all",
        help="Quick check to run. Pass the native prefix and results directory to include LlamaServer.",
    )
    parser.add_argument("--include-di-minindn", action="store_true",
                        help="With --case all, also run the slower DI native-provider MiniNDN smoke.")
    parser.add_argument("--native-install-prefix", type=Path,
                        help="installed stack used by the LlamaServer smoke")
    parser.add_argument("--results-dir", type=Path,
                        help="new evidence directory for the LlamaServer smoke")
    parser.add_argument("--list", action="store_true")
    args = parser.parse_args()

    if args.list:
        for name, check in all_checks.items():
            fidelity = fidelity_declaration(check)
            print(
                f"{name}: tier={fidelity['fidelityTier']} "
                f"deploymentAuthorizing=false {check.description}"
            )
        return 0

    llama_paths = bool(args.native_install_prefix and args.results_dir)
    if ((args.case == "di-llama-server" or args.native_install_prefix or args.results_dir)
            and not llama_paths):
        parser.error("LlamaServer requires --native-install-prefix and --results-dir")
    if llama_paths and args.case not in ("all", "di-llama-server"):
        parser.error("--native-install-prefix and --results-dir apply to the LlamaServer smoke")
    for check in selected_checks(args.case, args.include_di_minindn, llama_paths):
        if check.name == "di-llama-server":
            check = replace(check, command=(*check.command,
                "--native-install-prefix", str(args.native_install_prefix.resolve()),
                "--results-dir", str(args.results_dir.resolve())))
        run_check(check)
    print(f"NDNSF_QUICK_CHECK_SUITE_OK case={args.case}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
