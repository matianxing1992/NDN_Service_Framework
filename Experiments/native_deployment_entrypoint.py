"""Delegate current experiment execution to the installed deployment owner.

Historical profile/material-preparation commands remain explicit compatibility
paths. This module owns no inference or application lifecycle.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess


def run_deployment(argv, *, require_workload=False, required_adapter=None):
    parser = argparse.ArgumentParser(
        description='Run the same installed native applications as Tiger using deployment JSON.')
    parser.add_argument('action', nargs='?', default='run', choices=('check', 'run', 'status', 'down'))
    parser.add_argument('--deployment', required=True)
    parser.add_argument('--timeout', type=float, default=1800)
    parser.add_argument('--debug', action='store_true')
    parser.add_argument('--cpu-placement', type=Path, help='MiniNDN actor CPU map for cluster up')
    parser.add_argument('--timing', action='store_true',
                        help='record native phase and Provider readiness events')
    parser.add_argument('--verify', action='store_true',
                        help='verify execution evidence and replay the unsplit model with the C++ oracle')
    parser.add_argument('--oracle', type=Path, help='explicit native oracle candidate for qualification')
    parser.add_argument('--model-reference-source', type=Path,
                        help='frozen source descriptor for replay when source files are out of band')
    args = parser.parse_args(argv)
    if (args.debug or args.timing) and args.action != 'run':
        parser.error('--debug and --timing only apply to run')
    if args.cpu_placement is not None and args.action != 'run':
        parser.error('--cpu-placement applies to run')
    if args.verify and args.action != 'run':
        parser.error('--verify applies to run')
    if (args.oracle or args.model_reference_source) and not args.verify:
        parser.error('--oracle and --model-reference-source require --verify')
    from ndnsf_di_launcher import _bind_package_root
    _bind_package_root()
    from ndnsf_distributed_inference.ops.cli import main
    if (require_workload or required_adapter) and args.action in ('check', 'run'):
        from ndnsf_distributed_inference.ops.deployment_config import (
            DeploymentConfigError,
            load_deployment,
        )
        try:
            deployment = load_deployment(args.deployment)
        except DeploymentConfigError as error:
            parser.error(str(error))
        if deployment['platform']['kind'] != 'minindn':
            parser.error('this experiment requires a MiniNDN deployment')
        requester = deployment['requester']
        if require_workload and not requester['request'].get('workload'):
            parser.error('native tracer requires requester.request.workload')
        if required_adapter:
            adapter = requester.get('catalog', {}).get('model', {}).get('adapter', {})
            if adapter.get('name') != required_adapter:
                parser.error(f'this experiment requires the {required_adapter} adapter')
    oracle_command = []
    if args.verify:
        from ndnsf_distributed_inference.ops.deployment_config import load_deployment
        config = load_deployment(args.deployment)
        if config['platform']['kind'] != 'minindn':
            parser.error('this local qualification requires platform.kind=minindn')
        oracle = (args.oracle or Path(config['release']['prefix']) /
                  'bin/multiturn-oracle').resolve(strict=True)
        oracle_command = [str(oracle), '--require-multi-token', '--model-reference']
        if args.model_reference_source is not None:
            reference = args.model_reference_source.resolve(strict=True)
            if not reference.is_file():
                parser.error('--model-reference-source must be a file')
            oracle_command.extend(['--model-reference-source', str(reference)])
    action = 'up' if args.action == 'run' else args.action
    command = ['cluster', action, '--config', args.deployment]
    if action != 'check':
        command.extend(['--timeout', str(args.timeout)])
    if args.debug:
        command.append('--debug')
    if args.verify or args.timing:
        command.append('--timing')
    if args.cpu_placement is not None:
        command.extend(['--cpu-placement', str(args.cpu_placement)])
    result = main(command)
    if result or not args.verify:
        return result
    from ndnsf_distributed_inference.ops.cluster import _locator
    _, root = _locator(args.deployment)
    completed = subprocess.run([*oracle_command, '--deployment-state', str(root / 'state.json')],
                              stdin=subprocess.DEVNULL, timeout=60)
    return completed.returncode


def validate_pipeline_fixture(config: dict, fixture: Path, graph_name: str,
                              stages: int) -> tuple[list[str], dict]:
    """Bind the independently prepared graph, input and oracle to this run."""
    requester = config["requester"]
    catalog = requester["catalog"]
    splitter = catalog["splitter"]
    roles = splitter["roles"]
    providers = [actor for actor in config["actors"] if actor["kind"] == "provider"]
    nodes = {actor["node"] for actor in providers}
    if (config["platform"]["kind"] != "minindn" or len(providers) != stages or len(nodes) != stages
            or any(actor["external"] for actor in providers)):
        raise ValueError(f"The fixture requires {stages} managed Providers on distinct MiniNDN nodes")
    if (splitter["kind"] != "ONNX_SOURCE" or splitter["selection_mode"] != "component"
            or len(roles) != stages):
        raise ValueError(f"The fixture requires native ONNX source partitioning with {stages} stages")
    if stages > 2 and len(splitter.get("pipeline_boundaries", [])) != stages - 1:
        raise ValueError("The fixture requires one ordered cut per stage boundary")
    graph_digest = "sha256:" + hashlib.sha256((fixture / graph_name).read_bytes()).hexdigest()
    if catalog["source"]["digest"] != graph_digest:
        raise ValueError("The deployment source differs from the frozen graph")
    if len(requester["turns"]) != 1:
        raise ValueError("The fixture accepts one complete application request")
    turn = requester["turns"][0]
    for field, name in (("input_file", "input.bin"), ("options_file", "options.json")):
        if Path(turn[field]).read_bytes() != (fixture / name).read_bytes():
            raise ValueError(f"The deployment {field} differs from the frozen fixture")
    oracle = json.loads((fixture / "oracle.json").read_text(encoding="utf-8"))
    if requester.get("oracle") != oracle:
        raise ValueError("The native Requester must use the fixture's independent numerical oracle")
    return roles, oracle


def verify_pipeline_run(state: dict, roles: list[str], oracle: dict,
                        expected_dependencies: set[tuple[str, str]]) -> str:
    """Check that the native oracle passed and every role executed on its own node."""
    if state["status"] != "STOPPED" or state["execution"] != "COMPLETE":
        raise RuntimeError("The native pipeline deployment did not complete and stop")
    facility = state["facility"]
    if (facility["status"] != "STOPPED" or facility["namespace_survivors"]
            or facility["remaining_interfaces"] or not state["cleanup"]
            or any(row["forced"] or row["status"] != "ZERO"
                   for row in state["cleanup"] + facility["cleanup"])):
        raise RuntimeError("The native pipeline deployment did not clean up every launched process")
    logs = {entry["id"]: Path(entry["log"]) for entry in state["launches"]
            if entry["kind"] == "requester"}
    requester_log, = logs.values()
    requester = requester_log.read_text(encoding="utf-8", errors="replace")
    success = re.findall(r"^NATIVE_REQUEST_SUCCEEDED request=(\S+)", requester, re.MULTILINE)
    oracle_marker = (f"NATIVE_NUMERICAL_ORACLE_PASS tensor={oracle['tensor']} "
                     f"values={len(oracle['float32'])}")
    if len(success) != 1 or oracle_marker not in requester.splitlines():
        raise RuntimeError(f"The native Requester did not complete the numerical oracle: {requester_log}")
    request, = success
    providers = [entry for entry in state["launches"] if entry["kind"] == "provider"]
    if (len(providers) != len(roles)
            or len({entry["network_namespace"] for entry in providers}) != len(roles)):
        raise RuntimeError("The deployment receipt does not identify distinct Provider namespaces")
    executions = []
    dependencies = set()
    for entry in providers:
        log = Path(entry["log"])
        history = log.read_text(encoding="utf-8", errors="replace")
        completed = re.findall(
            rf"stage=EXECUTION_COMPLETED status=observed requestId={re.escape(request)} "
            r"provider=\S+ role=(\S+)", history)
        if len(completed) != 1:
            raise RuntimeError(f"Expected one completed role in {log}")
        executions.extend(completed)
        dependencies.update(re.findall(
            rf"NDNSF_DI_DEPENDENCY_INPUT_TIMING session={re.escape(request)} "
            r"role=(\S+) producer=(\S+)", history))
    if set(executions) != set(roles) or dependencies != expected_dependencies:
        raise RuntimeError("The execution receipt differs from the pipeline contract")
    return request


def run_pipeline(*, stages: int, graph_name: str, exporter: Path, marker: str,
                 dependencies: tuple[tuple[int, int], ...] | None = None) -> int:
    parser = argparse.ArgumentParser(description=f"Run a native {stages}-stage MiniNDN toy.")
    parser.add_argument("--quick-smoke", action="store_true")
    parser.add_argument("--deployment", type=Path, help="frozen native MiniNDN deployment JSON")
    parser.add_argument("--fixture", type=Path, help="directory containing the frozen graph, input and independent oracle")
    parser.add_argument("--timeout", type=float, default=120)
    args = parser.parse_args()
    if args.quick_smoke:
        if not exporter.is_file():
            raise FileNotFoundError(exporter)
        print(marker[:-3] + "_QUICK_SMOKE_OK")
        return 0
    if args.deployment is None or args.fixture is None:
        parser.error("--deployment and --fixture are required for a native run")

    from ndnsf_di_launcher import _bind_package_root
    _bind_package_root()
    from ndnsf_distributed_inference.ops.cli import main as ops
    from ndnsf_distributed_inference.ops.cluster import _locator
    from ndnsf_distributed_inference.ops.deployment_config import load_deployment

    roles, oracle = validate_pipeline_fixture(load_deployment(args.deployment),
                                              args.fixture, graph_name, stages)
    result = ops(["cluster", "up", "--config", str(args.deployment),
                  "--timeout", str(args.timeout), "--debug", "--timing"])
    if result:
        return result
    _, state_dir = _locator(args.deployment)
    state_path = state_dir / "state.json"
    state = json.loads(state_path.read_text(encoding="utf-8"))
    expected_dependencies = (
        set(zip(roles[1:], roles)) if dependencies is None
        else {(roles[consumer], roles[producer]) for producer, consumer in dependencies}
    )
    request = verify_pipeline_run(state, roles, oracle, expected_dependencies)
    print(f"{marker} request={request} state={state_path}")
    return 0
