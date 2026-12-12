#!/usr/bin/env python3
"""Publish and read back a file across three independently launched MiniNDN Repos."""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time
import uuid

REPO = Path(__file__).resolve().parents[1]
TOPO = REPO / "Experiments/Topology/AI_Lab.conf"
EXAMPLE = REPO / "examples/python/NDNSF-DistributedInference/yolo_2x2"
ROOT_NAME = "/example/hello"
IDENTITIES = {
    "neu": ROOT_NAME + "/controller",
    "memphis": ROOT_NAME + "/user",
    "ucla": ROOT_NAME + "/repoa",
    "wustl": ROOT_NAME + "/repob",
    "arizona": ROOT_NAME + "/repoc",
}
REPO_HOSTS = ("ucla", "wustl", "arizona")
REPO_SERVICE = "/NDNSF/DistributedRepo/Object/v1"
REPO_OPERATIONS = ("CAPABILITY", "STORE", "STORE_RANGE", "COMMIT_RANGES", "ABORT_RANGES",
                   "INSERT", "STORE_MANIFEST", "FETCH", "FETCH_RANGE", "MANIFEST",
                   "DATA_RECEIPT", "DATA_LOCATION", "STATUS")


def quick_smoke() -> int:
    topology = TOPO.read_text().split("[links]", 1)[0]
    hosts = {line[:-1] for line in topology.splitlines() if line.endswith(":")}
    if set(IDENTITIES) != hosts:
        raise RuntimeError("YOLO Repo topology does not match the configured actors")
    for name in ("repo_node.py", "repo_client.py"):
        if not (EXAMPLE / name).is_file():
            raise FileNotFoundError(EXAMPLE / name)
    print("YOLO_2X2_DISTRIBUTED_REPO_MININDN_QUICK_SMOKE_OK")
    return 0


def process_fixture():
    directory = REPO / "tests/standalone"
    sys.path.insert(0, str(directory))
    spec = importlib.util.spec_from_file_location(
        "repo_process_fixture", directory / "run-spec182-native-grant-process.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def provision(root, base, fixture):
    bootstrap = root / "bootstrap"
    (bootstrap / "home").mkdir(parents=True)
    fixture.provision_actor_identities(root, fixture.actor_environment(base, bootstrap),
                                       IDENTITIES.values())
    stores = {}
    for host, identity in IDENTITIES.items():
        store = root / host
        shutil.copytree(bootstrap, store)
        with sqlite3.connect(store / "pib/pib.db") as database:
            database.execute("UPDATE tpmInfo SET tpm_locator=?", (f"tpm-file:{store}/tpm",))
        subprocess.run(["ndnsec", "set-default", identity], check=True, timeout=10,
                       env=fixture.actor_environment(base, store), stdout=subprocess.DEVNULL)
        fixture.remove_private_keys_except(store, [identity])
        stores[host] = store
    return stores


def run(args, root):
    from ndnsf_distributed_inference.ops.cluster import _nfd_config
    from ndnsf_distributed_inference.ops.minindn import MiniNdnFacility

    controller = IDENTITIES["neu"]
    user = IDENTITIES["memphis"]
    group = ROOT_NAME + "/group"
    repo_providers = [{"identity": IDENTITIES[host], "roles": []} for host in REPO_HOSTS]
    policy = dict(application="yolo-repo-smoke", controller=controller, group=group,
                  runtime=dict(user_identity=user, provider_prefix=ROOT_NAME),
                  trust=dict(app_roots=[ROOT_NAME], anchor_file=str(root / "shared/root.cert")),
                  services=[
                      dict(name=REPO_SERVICE + "/" + operation,
                           model=REPO_SERVICE + "/" + operation, roles=[], dependencies=[],
                           users=list(IDENTITIES.values()), providers=repo_providers)
                      for operation in REPO_OPERATIONS])
    policy_file = root / "policy.json"
    policy_file.write_text(json.dumps(policy))
    config = dict(
        platform=dict(topology=str(TOPO),
                      topology_sha256="sha256:" + hashlib.sha256(TOPO.read_bytes()).hexdigest()),
        nodes=[dict(id=host, host=host, nfd=dict(socket=str(root / (host + ".sock")), port=6363))
               for host in IDENTITIES],
        actors=[dict(node=host, identity=identity, external=False)
                for host, identity in IDENTITIES.items()],
        network=dict(group=group, routes=[dict(to=host, prefix=REPO_SERVICE)
                                          for host in REPO_HOSTS]))
    state = dict(boot_id=uuid.uuid4().hex,
                 configuration_sha256=hashlib.sha256(
                     json.dumps(config, sort_keys=True).encode()).hexdigest())
    deadline = time.monotonic() + 120
    facility = MiniNdnFacility(config, root, state, deadline)
    fixture = process_fixture()
    base = dict(os.environ, NDNSF_CONTROLLER_GENERATION_STATE=str(root / "generation.state"))
    stores = provision(root, base, fixture)
    controller_config = root / "controller-config"
    with (root / "policy-generation.log").open("xb") as log:
        subprocess.run([args.application_python, "-m", "ndnsf_distributed_inference.policy",
                        "--config", str(policy_file), "--out-dir", str(controller_config)],
                       check=True, timeout=15, stdout=log, stderr=subprocess.STDOUT)
    children = {}

    def env_for(host):
        return fixture.actor_environment(
            dict(base, NDN_CLIENT_TRANSPORT=f"unix://{root / (host + '.sock')}"), stores[host])

    def launch(host, label, command, env):
        log = root / (label + ".log")
        with log.open("xb") as stream:
            child = facility.launcher(host)(
                [str(arg) for arg in command], env=env, stdin=subprocess.DEVNULL,
                stdout=stream, stderr=subprocess.STDOUT)
        children[label] = child
        return child, log

    def guard():
        if time.monotonic() >= deadline:
            raise RuntimeError("YOLO Repo experiment deadline expired")
        for label, child in children.items():
            if label != "client" and child.poll() is not None:
                raise RuntimeError(f"{label} exited with {child.returncode}")

    try:
        facility.start(guard)
        for node in config["nodes"]:
            host, socket = node["id"], node["nfd"]["socket"]
            nfd_conf = root / f"nfd-{host}.conf"
            nfd_conf.write_text(_nfd_config(socket, node["nfd"]["port"]))
            launch(host, "nfd-" + host, ["nfd", "--config", nfd_conf], env_for(host))
        while not all(Path(node["nfd"]["socket"]).exists() for node in config["nodes"]):
            guard()
            time.sleep(.05)
        for host in IDENTITIES:
            for prefix in (group, REPO_SERVICE):
                child = facility.launcher(host)(
                    ["nfdc", "strategy", "set", prefix, "/localhost/nfd/strategy/multicast"],
                    env=env_for(host), stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
                try:
                    _, error = child.communicate(timeout=5)
                finally:
                    if child.poll() is None:
                        child.kill()
                    child.wait()
                if child.returncode:
                    raise RuntimeError(f"nfdc strategy failed on {host}: {error.decode()}")
        facility.routes(root, guard)
        child, log = launch("neu", "controller", [
            args.controller_binary, "--controller-prefix", controller, "--policy-file",
            controller_config / "controller.policies", "--trust-schema",
            controller_config / "trust-schema.conf",
            "--ensure-identities", ",".join(identity for identity in IDENTITIES.values()
                                            if identity != controller),
            "--no-serve-certificates"],
            fixture.controller_environment(env_for("neu"), stores["neu"]))
        fixture.wait_marker(child, log, "NDNSF_CONTROLLER_READY", 25)
        for host in REPO_HOSTS:
            identity = IDENTITIES[host]
            child, log = launch(host, host, [
                args.application_python, EXAMPLE / "repo_node.py", "--config", policy_file,
                "--generated-policy-dir", root / (host + "-config"), "--provider-id",
                identity.rsplit("/", 1)[1], "--repo-node", identity,
                "--storage-dir", root / (host + "-repo"), "--failure-domain", host,
                "--server-binary", args.server_binary], env_for(host))
            fixture.wait_marker(child, log, "Persistent Repo serving", 25)

        child, log = launch("memphis", "client", [
            args.application_python, EXAMPLE / "repo_client.py", "--config", policy_file,
            "--generated-policy-dir", root / "client-config", "--model", args.model,
            "--replication-factor", "2", "--ack-timeout-ms", "2000", "--timeout-ms", "30000"],
            env_for("memphis"))
        child.wait(timeout=max(.01, deadline - time.monotonic()))
        if child.returncode != 0 or "YOLO_2X2_NATIVE_REPO_OK" not in log.read_text():
            raise RuntimeError(f"native Repo publication or fetch failed; see {log}")
    finally:
        cleanup = {label: fixture.stop(child) for label, child in reversed(children.items())}
        (root / "process-cleanup.json").write_text(json.dumps(cleanup))
        closed = facility.close()

    if not closed or any(code != 0 for code in cleanup.values()):
        raise RuntimeError(f"Repo experiment did not close cleanly; see {root}")
    print(f"YOLO_2X2_DISTRIBUTED_REPO_MININDN_OK evidence={root}", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--quick-smoke", action="store_true")
    parser.add_argument("--model", type=Path, help="file to replicate and verify")
    parser.add_argument("--output-dir", type=Path)
    parser.add_argument("--application-python", default=sys.executable)
    parser.add_argument("--controller-binary", default="App_ServiceController")
    parser.add_argument("--server-binary", default="DistributedRepoServer")
    args = parser.parse_args()
    if args.quick_smoke:
        return quick_smoke()
    if args.model is None or not args.model.is_file():
        parser.error("--model requires an existing file")
    args.model = args.model.resolve()
    if args.output_dir is None:
        root = Path(tempfile.mkdtemp(prefix="ndnsf-yolo-repo-"))
    else:
        root = args.output_dir.resolve()
        root.mkdir(mode=0o700)
    os.umask(0o077)
    print(f"YOLO Repo evidence directory {root}", flush=True)
    run(args, root)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
