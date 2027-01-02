"""Prepare and verify matched CPU, CUDA and cross-site Qwen deployments.

The prepared pair has a base/workstation.json, edge/ and <run id>/deployment.json.
Prepublish each distinct graph with the installed MiniNDN Requester and pass
its evidence directory as publication. Transfer only the remote bundle, then submit its installed cluster
owner before joining the window. --reference checks the collected run directory.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Dict, Optional

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "NDNSF-DistributedInference"))
sys.path.insert(0, str(REPO / "Experiments"))

DEFAULT_ASSET_MANIFEST = Path("/home/tma1/NDN/models/qwen3-0.6b-int4-v1/asset-manifest.json")
DEFAULT_SSH_HOST = "tma1@itiger.memphis.edu"
DEFAULT_TIGER_APPTAINER = "/home/tma1/.local/opt/apptainer-1.5.3-spec217/bin/apptainer"
DEFAULT_TIGER_SIF = "/project/tma1/ndnsf-di/candidates/spec295-v13-hetero/candidate.sif"
DEFAULT_TIGER_SOURCE_CACHE = (
    "/project/tma1/ndnsf-di/cache/spec235-frozen-source-v1/"
    "7557b30a67a6d0d576f1e0fdfaaefb07581822ad29e877caef8593b530170a29"
)
DEFAULT_TIGER_06B_MODEL_DIR = "/project/tma1/ndnsf-di/models/qwen3-0.6b-int4-v1-spec235"
DEFAULT_LOCAL_06B_MODEL_DIR = "/home/tma1/NDN/models/qwen3-0.6b-int4-v1"
DEFAULT_TIGER_RUN_ROOT = "/project/tma1/ndnsf-di/runs/s295v14"
FULL_CATALOG_PATH = REPO / "Experiments" / "fixtures" / "native-deployment" / "qwen06b-full-catalog.json"
GEN_OPTS_PATH = REPO / "Experiments" / "fixtures" / "native-deployment" / "qwen06b-generation-options.json"
RECIPE_PATH = REPO / "Experiments" / "recipes" / "qwen3-0.6b-int4.json"
BASE_PROFILE_PATH = REPO / "Experiments" / "profiles" / "qwen06b-tp-cpu.json"


def load_json(path: Path) -> Any:
    return json.loads(path.read_text(encoding="utf-8"))


def write_json(path: Path, data: Any, mode: Optional[int] = None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    if mode is not None:
        os.chmod(path, mode)


def make_adaptive_profile(
    profile_dir: Path,
    run_id: str,
    provider_count: int,
    max_new_tokens: int,
    calibration_obj: Dict[str, Any],
    topology_path: Path,
    control_cut: Optional[int] = None,
    layout: str = "adaptive-joint",
    strategy: str = "spec295-joint",
    adaptive: bool = True,
    expected_turns: int = 2,
    prefix: Optional[Path] = None,
    provider_lease_ms: Optional[int] = None,
    input_family: str = "v13-hybrid-shared",
) -> Path:
    """Build a valid ndnsf-experiment-local-profile-v1 reusing s295.build_profile."""
    import run_qwen06b_spec295_suite as s295

    profile_dir.mkdir(parents=True, exist_ok=True)
    base_profile = load_json(BASE_PROFILE_PATH)
    full_catalog = load_json(FULL_CATALOG_PATH)
    gen_opts = load_json(GEN_OPTS_PATH)
    recipe = load_json(RECIPE_PATH)
    base_pp_budgets = load_json(REPO / "Experiments" / "profiles" / "qwen06b-pp-cpu.json").get("budgets")
    cal_bytes = (json.dumps(calibration_obj, indent=2) + "\n").encode("utf-8")
    scenario = {
        "scenario_id": run_id,
        "suite": "V14",
        "topology": {
            "kind": "star",
            "providers": provider_count,
            "link": {"bandwidth_mbps": 1000, "delay_us": 50, "loss_percent": 0.0, "jitter_us": 0},
        },
        "providers": [
            {
                "cpu_threads": 4,
                "cpu_millicores": 4000,
                "host_memory_gib": 6,
                "staging_gib": 8,
                "worker_count": 1,
                "disk_media": "nvme",
            }
            for _ in range(provider_count)
        ],
        "workload": {
            "input_tokens": 16,
            "generated_tokens": max_new_tokens,
            "expected_turns": expected_turns,
        },
        "placement": {
            "expected_turns": expected_turns,
            "queue_wait_bound_ms_per_item": 200,
        },
    }
    if control_cut is not None:
        require(not adaptive and layout == "pp-offset", "cut requires fixed PP")
        scenario["control_cut"] = control_cut
    if not adaptive:
        require(prefix and (prefix / "bin/DI_NativeRequester").is_file(),
                "fixed controls require the installed native layout generator")
    profile, artifacts, _ = s295.build_profile(
        scenario,
        strategy,
        run_id,
        base_profile=base_profile,
        full_catalog=full_catalog,
        generation_options=gen_opts,
        recipe=recipe,
        calibration_bytes=cal_bytes,
        calibration_note="calibration.json",
        layout=layout,
        adaptive=adaptive,
        score_mode="request-cost-v2",
        expected_turns=expected_turns,
        # Match the adaptive recipe. The legacy PP ceiling would reduce
        # host reservations independently of the selected layer range.
        max_assembled_override=s295.FULL_MAX_ASSEMBLED_BYTES,
        base_pp_budgets=base_pp_budgets,
        prefix=prefix, use_native=prefix is not None,
    )
    # Assembly and CUDA session warmup run inside the activated execution lease.
    # The Requester's timeout alone cannot extend the Provider's deadline.
    if provider_lease_ms is not None:
        for provider in profile["providers"]:
            provider["resources"]["admission-lease-ttl-ms"] = provider_lease_ms
    for name, content in artifacts.items():
        (profile_dir / name).write_bytes(content)
    # Only H1-H5 parity checks share the legacy fixture. Field groups supply their own seed.
    for turn_index, turn in enumerate(profile.get("fixture", {}).get("turns", [])):
        turn["input_tokens"] = s295.synthetic_tokens(input_family, turn_index, 16)
    profile_path = profile_dir / "profile.json"
    write_json(profile_path, profile)
    return profile_path


def rewrite_paths(obj: Any, replacements: Dict[str, str]) -> Any:
    if isinstance(obj, str):
        for old, new in replacements.items():
            if old in obj:
                obj = obj.replace(old, new)
        return obj
    if isinstance(obj, list):
        return [rewrite_paths(x, replacements) for x in obj]
    if isinstance(obj, dict):
        return {k: rewrite_paths(v, replacements) for k, v in obj.items()}
    return obj


def run_prepare_native_deployment(
    profile_path: Path,
    prefix: Path,
    asset_manifest: Path,
    model_cache: Path,
    work_root: Path,
    namespace: str,
) -> Path:
    env = dict(os.environ)
    env["LD_LIBRARY_PATH"] = f"{prefix}/lib:" + env.get("LD_LIBRARY_PATH", "")
    env["PATH"] = f"{prefix}/bin:" + env.get("PATH", "")
    cmd = [
        sys.executable,
        str(REPO / "Experiments" / "prepare-native-deployment.py"),
        "--local-profile-file", str(profile_path),
        "--prefix", str(prefix),
        "--asset-manifest", str(asset_manifest),
        "--model-cache-dir", str(model_cache),
        "--work-root", str(work_root),
        "--namespace", namespace,
        "--ack-timeout-ms", "8000",
        "--offline",
    ]
    proc = subprocess.run(cmd, cwd=REPO, env=env, capture_output=True, text=True, timeout=600)
    if proc.returncode != 0:
        raise RuntimeError(f"prepare-native-deployment failed ({proc.returncode}):\n{proc.stderr[-2000:]}\n{proc.stdout[-1000:]}")
    return work_root / "deployment.json"


def fix_placement(config, provider_ids):
    """Pin the existing catalog roles for a measured control."""
    requester = config["requester"]
    splitter = requester["catalog"]["splitter"]
    roles = splitter["roles"]
    degrees = splitter.get("tensor_degrees", [1] * len(roles))
    require(roles and len(roles) == len(degrees) and all(type(d) is int and d > 0 for d in degrees)
            and sum(degrees) == len(provider_ids), "expected one owner per role or rank")
    if any(d > 1 for d in degrees):
        # NativeQwenLayerSplit lowers every hybrid stage to rank roles,
        # including the one-rank suffix.
        roles = [f"{role}/Tensor/Rank/{rank}" for role, degree in zip(roles, degrees)
                 for rank in range(degree)]
    if splitter.get("adaptive") or len(roles) != len(provider_ids):
        raise ValueError("a fixed control requires a concrete layout and one owner per role")
    identities = {p["id"]: p["identity"] for p in config["actors"] if p["kind"] == "provider"}
    requester["fixed_placement"] = {
        "role_providers": {role: identities[provider] for role, provider in zip(roles, provider_ids)}
    }
    for key in ("placement_strategy", "placement_score_mode", "placement_calibration"):
        requester["request"].pop(key, None)


def check_published_root(config, publication, packs):
    """A source namespace can hold distinct native manifests for different cuts."""
    require(publication is not None, "missing local Requester publication evidence")
    prior = load_json(publication / "requester.json")
    requester = config["requester"]
    identity = next(a["identity"] for a in config["actors"] if a["kind"] == "requester")
    require(prior["core"]["requester_identity"] == identity and
            prior["catalog"]["model"] == requester["catalog"]["model"] and
            prior["catalog"]["recipe"] == requester["catalog"]["recipe"] and
            prior["cache_compatibility"]["source_namespace"] ==
            requester["model_input"]["source_namespace"], "different Requester, graph or recipe")
    with (publication / "requester.log").open() as lines:
        roots = {line.split(" manifestDigest=sha256:", 1)[1].split()[0] for line in lines
                 if " NDNSF_DI_NATIVE_SELECTION_COMMITTED " in line and
                 " manifestDigest=sha256:" in line}
    require(len(roots) == 1, "missing or ambiguous Requester publication")
    digest = roots.pop()
    matches = [line.split() for line in (packs / "index.txt").read_text().splitlines()
               if line.startswith(digest + " ")]
    require(len(matches) == 1, "current layout manifest absent from source cache")
    index, offset, size = map(int, matches[0][1:])
    with (packs / f"pack-{index:06d}.bin").open("rb") as stream:
        stream.seek(offset)
        payload = stream.read(size)
    require(len(payload) == size and hashlib.sha256(payload).hexdigest() == digest,
            "current layout manifest digest mismatch")


def copy_published_cache(source_dir, bundle):
    """Copy the publication index and packs. Payloads stay in the site's shared store."""
    snapshot = bundle / "source" / source_dir.name
    snapshot.mkdir(parents=True, mode=0o700)
    (snapshot / "payloads").mkdir(mode=0o700)
    shutil.copyfile(source_dir / "cache-identity.json", snapshot / "cache-identity.json")
    packs = source_dir / "objects" / "packs"
    require((packs / "index.txt").is_file(), "prepublish the matching Requester cache")
    require(all(f.is_file() and not f.is_symlink() and
                re.fullmatch(r"index[.]txt|pack-[0-9]+[.]bin", f.name)
                for f in packs.iterdir()), "unexpected source cache contents")
    shutil.copytree(packs, snapshot / "objects" / "packs")


def bind_qwen_cuda(actor, node, device, memory_mib, *, strata_cache=None):
    """Keep host quotas and model identity when assigning a CUDA execution device."""
    require(actor["kind"] == "provider" and actor["node"] == node["id"] and
            device in node["gpu_devices"] and type(memory_mib) is int and memory_mib > 0,
            "invalid CUDA assignment")
    params = actor["parameters"]
    params.pop("onnx-cpu-threads", None)
    params["limit-device-memory-mib"] = memory_mib
    if strata_cache is not None:
        require(params.get("selection-provisioned") is True, "Strata requires a role-free Provider")
        params.pop("declared-cpu-ops", None)
        params.update({"offer-backend": "gguf-strata-folder-cuda",
                       "gguf-strata-cache-root": str(strata_cache)})
    else:
        params.update({"offer-backend": "onnxruntime-cuda",
                       "declared-cpu-ops": "GroupQueryAttention"})
    actor["resources"]["gpu_devices"] = [device]


def _repo_leaf(config, site, repo_site, repo_mbps):
    """Resolve one source publication to one Repo leaf, with asymmetric shaping."""
    repos = [a for a in config["actors"] if a["kind"] == "repo"]
    model = config["requester"]["model_input"]
    if not repos:
        require(repo_site is None and repo_mbps is None and model["mode"] == "source-cache",
                "expected source-cache without Repo")
        return None
    target = model.get("repo_target", {})
    require(len(repos) == 1 and model["mode"] in ("source", "stored") and
            repo_site in ("local", "peer") and type(repo_mbps) is int and repo_mbps > 0 and
            target.get("provider_identity") == repos[0]["identity"] and
            target.get("service_prefix") == config["network"]["repo_service"] and
            target.get("repo_node") == repos[0].get("parameters", {}).get(
                "repo-node", repos[0]["identity"]) and not repos[0].get("external"),
            "expected a single matching Repo, site and egress rate")
    return repos[0] if site == repo_site else None


def project_minindn_peer(base, bundle, remote, prefix, edge, publication, *,
                          tokenizer, window=300, cuda=None, repo_site=None, repo_mbps=None):
    """Project a prepared star onto the peer. Never transfer the local actors' keys."""
    config = load_json(base / "deployment.json")
    source = config["requester"]["model_input"]
    repo = _repo_leaf(config, "peer", repo_site, repo_mbps)
    replacements = {str(base): str(remote)}
    if source["mode"] == "source-cache":
        source_dir = Path(source["source_directory"])
        require(source["source_namespace"] == "sha256:" + source_dir.name, "wrong source cache")
        check_published_root(config, publication, source_dir / "objects/packs")
        replacements[str(source_dir)] = str(remote / "source" / source_dir.name)
    else:
        require(publication is None, "Repo and source-cache publication cannot be combined")
    bundle.mkdir(mode=0o700, parents=True, exist_ok=False)
    if source["mode"] == "source-cache":
        copy_published_cache(source_dir, bundle)
    shutil.copytree(base / "inputs", bundle / "inputs")
    nodes = {n["id"]: n for n in config["nodes"]}
    config["nodes"] = [nodes["router"]]

    def leaf(template, name):
        node = dict(nodes[template], id=name, host=name)
        node["nfd"] = dict(node["nfd"], socket=str(remote / "sockets" / (name + ".sock")))
        config["nodes"].append(node)

    cuda = dict(cuda or {})
    leaf("provider0", "gateway")
    for actor in config["actors"]:
        if (actor["kind"] == "requester" or actor["id"] == "provider-0" or
                (actor["kind"] == "repo" and actor is not repo)):
            make_external(actor)
            continue
        if actor["kind"] == "provider":
            leaf(actor["node"], actor["node"])
            if actor["id"] in cuda:
                device, memory_mib = cuda.pop(actor["id"])
                node = config["nodes"][-1]
                node["gpu_devices"] = [device]
                bind_qwen_cuda(actor, node, device, memory_mib)
        else:
            require(actor["kind"] in ("controller", "artifact-authority", "repo"),
                    "unexpected peer actor")
            leaf(actor["node"], actor["id"])
            actor["node"] = actor["id"]
        home = Path(actor["credential_home"])
        shutil.copytree(home, bundle / home.relative_to(base))
        if actor.get("file_keyring"):
            key = Path(actor["file_keyring"])
            shutil.copy2(key, bundle / key.relative_to(base))
        if actor["kind"] == "provider":
            path = bundle / Path(actor["parameters"]["recipient-key-map"]).relative_to(base)
            write_json(path, rewrite_paths(load_json(path), replacements), 0o600)
    require(not cuda, "CUDA assignment outside peer")
    trust = bundle / "inputs/trust-schema.conf"
    trust.write_text(rewrite_paths(trust.read_text(), replacements))
    config.update(requester={}, service_window_seconds=window,
                  requester_edge=dict(node="gateway", peer_ipv4="127.0.0.1", directory=str(edge)),
                  release=dict(prefix=str(prefix),
                               manifest=str(prefix / "share/ndnsf/stack-install-manifest.json")))
    config["security"].pop("requester_policy_revalidation_period_ms", None)
    config["model"]["tokenizer"] = str(tokenizer)
    names = [node["host"] for node in config["nodes"]]
    topology = bundle / "inputs/topology.conf"
    topology.write_text("[nodes]\n" + "".join(f"{n}: _\n" for n in names) +
                        "\n[links]\n" + "".join(f"{n}:router delay=0.05ms bw=1000 loss=0\n"
                                                for n in names if n != "router"))
    config["platform"].update(
        topology_sha256="sha256:" + hashlib.sha256(topology.read_bytes()).hexdigest(),
        egress=[{"from": src, "to": dst, "delay_us": 50,
                 "mbps": repo_mbps if repo and src == repo["node"] else 1000,
                 "queue_packets": 4096, "loss_percent": 0, "jitter_us": 0}
                for name in names if name != "router"
                for src, dst in ((name, "router"), ("router", name))])
    write_json(bundle / "deployment.json", rewrite_paths(config, replacements), 0o600)
    return load_json(bundle / "deployment.json")


def project_tiger(base, bundle, remote, node, address, port, gpu_type, budgets, *,
                  publication=None, repo_site=None, repo_mbps=None,
                  peer=None, window=180, cache=DEFAULT_TIGER_SOURCE_CACHE,
                  model=DEFAULT_TIGER_06B_MODEL_DIR, sif=DEFAULT_TIGER_SIF,
                  apptainer=DEFAULT_TIGER_APPTAINER,
                  sif_sha256="sha256:d405193a07c3d41016e65fb4318e0f4cacfc3bb1558f2dc09bb24c7e27d63a0a",
                  local_model=DEFAULT_LOCAL_06B_MODEL_DIR):
    """Project a prepared local deployment onto the installed Slurm owner.

    A service window owns the Controller, Authority and remote Providers.
    The standalone CUDA check owns all roles including the Requester.
    """
    config = load_json(base / "deployment.json")
    require(budgets and set(budgets) <= {a["id"] for a in config["actors"]
                                        if a["kind"] == "provider"}, "invalid GPU owners")
    source = config["requester"]["model_input"]
    catalog = config["requester"].get("catalog", {})
    strata = catalog.get("splitter", {}).get("kind") == "GGUF_FOLDER"
    if strata:
        identity = catalog["source"]["digest"]
        require(source == {"mode": "source"} and not peer and not publication and
                repo_site is None and repo_mbps is None and
                not any(a["kind"] == "repo" for a in config["actors"]) and
                catalog["recipe"]["backend_abi"] == "ndnsf-di-gguf-strata-greedy-v1" and
                re.fullmatch("sha256:[0-9a-f]{64}", identity) and
                catalog["source"]["model_manifest_digest"] == identity and
                Path(cache).is_absolute() and "sampling" in config["requester"]["request"],
                "expected sampled local Strata deployment with a pinned folder")
        catalog["source"]["gguf_folder"] = str(Path(cache) / identity[7:])
        repo = None
    else:
        repo = _repo_leaf(config, "local", repo_site, repo_mbps)
    if source["mode"] == "source-cache":
        if peer:
            check_published_root(config, publication, Path(source["source_directory"]) / "objects/packs")
        if Path(cache).name != source["source_namespace"].split(":")[-1]:
            raise ValueError("frozen source-cache namespace differs")
    elif not strata:
        require(peer and repo and publication is None,
                "a workstation Repo requires a service window without a source cache")
    remote = Path(remote)
    if not re.fullmatch(r"[a-zA-Z0-9_-]{1,24}", remote.name):
        raise ValueError("expected a short execution identifier")
    tmp = Path("/tmp") / ("di-" + remote.name)
    if not peer:
        request = config["requester"]["request"]
        if "sampling" in request:
            # The native sampler binds roles after ACK. Its feasible pool does
            # not use the workstation's MiniNDN-only ranking calibration.
            require(request["sampling"].get("use_policy_scores") is False,
                    "sampling cannot use policy scores")
            request.pop("placement_score_mode", None)
            request.pop("placement_calibration", None)
        else:
            fix_placement(config, list(budgets))
        # The container grants writes to the entire parent. Keep the frozen
        # evidence and credentials outside every turn output mount.
        for index, turn in enumerate(config["requester"]["turns"]):
            turn["output_file"] = str(remote / "outputs" / f"turn-{index}-output.json")
    else:
        config.update(requester={}, service_window_seconds=window,
                      requester_edge=dict(node="edge", peer_ipv4=peer))
        config["security"].pop("requester_policy_revalidation_period_ms", None)
    substitutions = {str(base): str(remote), str(local_model): str(model)}
    if source["mode"] == "source-cache":
        substitutions[source["source_directory"]] = str(cache)
    release = "/opt/ndnsf-di/current"
    config["release"] = dict(prefix=release, manifest=str(remote.parent / "ledger.json"))
    config["storage"].update(actor_log_root=str(remote / "logs"),
                             scratch_root=str(tmp / "scratch"), max_bytes=32 * 1024**3)
    # Reserve four CPUs and 16 GiB for the node's non-Provider processes.
    cpus, memory_mib = 4, 16 * 1024
    for actor in config["actors"]:
        if actor["kind"] != "provider" or actor["id"] not in budgets:
            continue
        cores = actor["resources"].setdefault("cpus", 4)
        require(type(cores) is int and cores > 0, "invalid Tiger Provider CPUs")
        params = actor["parameters"]
        limit = params.setdefault("limit-cpu-millicores", cores * 1000)
        ram = params.setdefault("limit-memory-mib", 16 * 1024)
        require(type(limit) is int and 0 < limit <= cores * 1000
                and type(ram) is int and ram > 0, "invalid Tiger Provider allocation")
        cpus += cores
        memory_mib += ram
    config["platform"] = dict(
        kind="slurm-apptainer", sif=sif, build_record=str(Path(sif).with_name("build-record.json")),
        sif_sha256=sif_sha256,
        apptainer=apptainer,
        slurm=dict(partition="bigTiger", account="devs", wallTime="00:15:00",
                   tasksPerNode=1, cpusPerTask=cpus, memory=f"{(memory_mib + 1023) // 1024}G",
                   gpu=dict(type=gpu_type, count=len(budgets))))
    devices = {actor: f"allocated:{index}" for index, actor in enumerate(budgets)}
    config["nodes"] = [dict(id="edge", host=node, cpus=cpus, gpu_devices=list(devices.values()),
                            nfd=dict(mode="managed", address=address, port=port,
                                     socket=str(tmp / "socket/nfd.sock")))]
    bundle.mkdir(mode=0o700, parents=True, exist_ok=False)
    if peer and not repo:
        # A cache namespace identifies the weights. The root and receipt also
        # bind the publishing Requester's prefix, so carry its frozen objects.
        source_dir = Path(source["source_directory"])
        copy_published_cache(source_dir, bundle)
        substitutions[str(source_dir)] = str(remote / "source" / source_dir.name)
        config["platform"]["source_cache_payloads"] = str(Path(cache) / "payloads")
    shutil.copytree(base / "inputs", bundle / "inputs")
    for actor in config["actors"]:
        name, kind = actor["id"], actor["kind"]
        if peer and (kind == "requester" or actor is repo or
                     (kind == "provider" and name not in budgets)):
            make_external(actor)
            continue
        actor["node"] = "edge"
        home = Path(actor["credential_home"])
        shutil.copytree(home, bundle / home.relative_to(base))
        if actor.get("file_keyring"):
            path = Path(actor["file_keyring"])
            shutil.copy2(path, bundle / path.relative_to(base))
        if kind == "provider":
            params = actor["parameters"]
            params.pop("nic-interface", None)
            params.setdefault("limit-nic-mbps", 10000)
            bind_qwen_cuda(actor, config["nodes"][0], devices[name], budgets[name],
                           strata_cache=cache if strata else None)
            path = bundle / Path(params["recipient-key-map"]).relative_to(base)
            write_json(path, rewrite_paths(load_json(path), substitutions), 0o600)
    trust = bundle / "inputs/trust-schema.conf"
    trust.write_text(rewrite_paths(trust.read_text(), substitutions))
    write_json(bundle / "deployment.json", rewrite_paths(config, substitutions), 0o600)
    return load_json(bundle / "deployment.json")


def make_external(actor):
    for key in ("resources", "parameters", "credential_home", "file_keyring", "node"):
        actor.pop(key, None)
    actor["external"] = True


def project_workstation(base, directory, configuration_sha256, release_sha256,
                        *, cpu_threads, cpu_mib, mbps, delay_us, jitter_us=0, fixed=None,
                        repo_site=None, repo_mbps=None):
    """Keep one CPU leaf, a Requester and a dedicated gateway on a wired star."""
    config = load_json(base / "deployment.json")
    if fixed:
        fix_placement(config, fixed)
    repo = _repo_leaf(config, "local", repo_site, repo_mbps)
    for actor in config["actors"]:
        if actor["kind"] == "requester" or actor is repo:
            continue
        if actor["id"] == "provider-0":
            actor["resources"]["cpus"] = cpu_threads
            actor["parameters"].update({"limit-cpu-millicores": cpu_threads * 1000,
                                        "onnx-cpu-threads": cpu_threads,
                                        "limit-memory-mib": cpu_mib})
            continue
        make_external(actor)
    config["artifact_authority"] = {}
    for key in ("controller_policy", "controller_policy_lease_ms", "controller_recovery_checkpoint"):
        config["security"].pop(key, None)
    platform = config["platform"]
    nodes = {node["host"]: node for node in config["nodes"]}
    gateway = nodes.pop("provider1")
    gateway.update(id="gateway", host="gateway")
    gateway["nfd"]["socket"] = str(base / "sockets/gateway.sock")
    config["nodes"] = [nodes[key] for key in ("requester", "provider0", "router")] + [gateway]
    if repo:
        template = nodes[repo["node"]]
        repo["node"] = repo["id"]
        config["nodes"].append(dict(template, id=repo["node"], host=repo["node"],
                                    nfd=dict(template["nfd"], socket=str(
                                        base / "sockets" / (repo["node"] + ".sock")))))
    directory.mkdir(mode=0o700, parents=True, exist_ok=False)
    platform["uplink"] = dict(node="gateway", directory=str(directory), port=16362,
                              configuration_sha256=configuration_sha256, release_sha256=release_sha256)
    topology = Path(platform["topology"])
    links = ["requester:router delay=0.05ms bw=1000 loss=0",
             "provider0:router delay=0.05ms bw=1000 loss=0",
             f"gateway:router delay={delay_us / 1000:g}ms bw={mbps} loss=0"]
    names = ["requester", "router", "provider0", "gateway"]
    if repo:
        names.append(repo["node"])
        links.append(repo["node"] + ":router delay=0.05ms bw=1000 loss=0")
    topology.write_text("[nodes]\n" + "".join(f"{name}: _\n" for name in names) +
                        "\n[links]\n" + "\n".join(links) + "\n")
    platform["topology_sha256"] = "sha256:" + hashlib.sha256(topology.read_bytes()).hexdigest()
    rows = []
    for leaf in (name for name in names if name != "router"):
        for source, dest in ((leaf, "router"), ("router", leaf)):
            remote = leaf == "gateway"
            rate = mbps if remote else 1000
            if repo and source == repo["node"]:
                rate = repo_mbps
            rows.append({"from": source, "to": dest, "mbps": rate,
                         "delay_us": delay_us if remote else 50, "queue_packets": 4096,
                         "loss_percent": 0, "jitter_us": jitter_us if remote else 0})
    platform["egress"] = rows
    write_json(base / "workstation.json", config, 0o600)
    return config


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def check_site_owners(workstation, remote):
    """Both projections must describe the same actors with complementary ownership."""
    require(workstation["network"] == remote["network"], "service prefixes differ")

    def actors(dep):
        return {(a["id"], a["kind"], a["identity"]): a["external"] for a in dep["actors"]}
    require(actors(remote) == {k: not v for k, v in actors(workstation).items()},
            "role ownership mismatch")


def run_site(root, prefix, ssh, deadline):
    """Join a submitted service window. The installed owners manage both NFDs."""
    config = root / "base/workstation.json"
    workstation = load_json(config)
    remote = load_json(root / root.name / "deployment.json")
    require(re.fullmatch(r"[a-z][a-z0-9-]{0,18}", root.name), "bad run ID")
    directory = str(Path(remote["storage"]["evidence_root"]).parent)
    require(Path(directory).name == root.name and
            re.fullmatch(r"/project/[A-Za-z0-9_./-]+", directory) and
            ".." not in Path(directory).parts, "unexpected remote directory")
    edge_dir = root / "edge"
    require(not list(edge_dir.iterdir()), "reuse of a previous operation")
    check_site_owners(workstation, remote)

    def read(filename, watch=None):
        while time.monotonic() < deadline:
            if watch is not None and watch.poll() is not None:
                raise RuntimeError("workstation stopped before " + filename)
            cmd = f"cd {directory} && if test -f {filename}; then cat {filename}; " \
                  "elif test -e down.json; then exit 8; else exit 6; fi"
            reply = subprocess.run([*ssh, cmd], capture_output=True, timeout=12, check=False)
            if reply.returncode == 0:
                return json.loads(reply.stdout)
            if reply.returncode != 6:
                raise RuntimeError(f"remote read {filename}: {reply.returncode}")
            time.sleep(0.6)
        raise TimeoutError(filename)

    def signal_owner(name, value):
        temp = edge_dir / (name + ".tmp")
        write_json(temp, value, 0o600)
        temp.replace(edge_dir / name)

    dep_id = remote["deployment_id"]
    require(re.fullmatch(r"[A-Za-z0-9_.-]+", dep_id), "bad deployment ID")
    state = read(f"state/{dep_id}/state.json")
    while not state["job_reference"].get("job_id"):
        time.sleep(1)
        state = read(f"state/{dep_id}/state.json")
    checked = read("check.json")
    require(checked["status"] == "CONFIGURATION_CHECKED" and checked["deployment_id"] == dep_id,
            "wrong remote deployment")
    reference = state["job_reference"]
    binding = {key: reference[key] for key in (
        "boot_id", "job_id", "configuration_sha256", "release_sha256")}
    require(re.fullmatch(r"[0-9a-f]{32}", binding["boot_id"]) and
            checked["configuration_digest"] == "sha256:" + binding["configuration_sha256"] and
            state["boot_id"] == binding["boot_id"], "operation identity mismatch")
    remote_dir = f"evidence/{dep_id}/{binding['boot_id']}"
    local = workstation["platform"]["uplink"]
    require(Path(local["directory"]) == edge_dir, "wrong edge directory")
    local.update({k: binding[k] for k in ("configuration_sha256", "release_sha256")})
    write_json(config, workstation, 0o600)
    cli = [str(prefix / "bin/ndnsf-di"), "cluster"]
    cfg = ["--config", str(config)]
    subprocess.run([*cli, "check", *cfg], check=True, timeout=60)
    target = remote["nodes"][0]["nfd"]
    forward = edge_dir / "forward.sock"
    tunnel = subprocess.Popen([*ssh[:-1], "-N", "-o", "ExitOnForwardFailure=yes", "-L",
                               f"{forward}:{target['address']}:{target['port']}", ssh[-1]])
    owner = None
    try:
        with (root / "up.json").open("x") as output:
            owner = subprocess.Popen([*cli, "up", *cfg, "--timeout", "720", "--timing"], stdout=output)
            edge = read(remote_dir + "/requester-edge.json", owner)
            require(all(edge[k] == v for k, v in binding.items()) and
                    (edge["address"], edge["port"]) == (target["address"], target["port"]) and
                    tunnel.poll() is None and forward.is_socket(), "unbound tunnel")
            signal_owner("requester-edge.json", edge)
            window = read(remote_dir + "/service-window.json", owner)
            require(all(window[k] == v for k, v in binding.items()) and
                    window["requester_edge"]["remote"].startswith(
                        "tcp4://" + remote["requester_edge"]["peer_ipv4"] + ":"),
                    "remote route not bound to SSH peer")
            signal_owner("service-window.json", window)
            result = owner.wait(timeout=max(1, deadline - time.monotonic()))
            require(result == 0 and tunnel.poll() is None, "workstation or tunnel failed")
    finally:
        try:
            if owner and owner.poll() is None:
                owner.terminate()
                owner.wait(timeout=170)
            if owner:
                with (root / "down.json").open("x") as output:
                    subprocess.run([*cli, "down", *cfg, "--timeout", "120"],
                                   check=True, timeout=140, stdout=output)
        finally:
            tunnel.terminate()
            tunnel.wait(timeout=10)
            if forward.is_socket():
                forward.unlink()


def provider_evidence(folder, *, strata=False):
    ranges = {}
    offers = {}
    for log in folder.glob("provider-*.log"):
        with log.open() as lines:
            for line in lines:
                if " NDNSF_DI_NATIVE_PROVIDER_ACK_DECISION " in line and 'payload="{' in line:
                    offer, _ = json.JSONDecoder().raw_decode(line.split('payload="', 1)[1])
                    if offer.get("schema") == "DI_PLACEMENT_V3":
                        offers.setdefault(offer["request_id"], {})[offer["provider"]] = dict(
                            boot=offer["boot_epoch"], devices=offer["resources"])
                # Strata stages can execute without registering a reusable ONNX runner.
                event = "NATIVE_SELECTION_ACCEPTED" if strata else "RUNNER_REUSE_KEY"
                if " NDNSF_DI_" + event + " " not in line:
                    continue
                fields = dict(t.split("=", 1) for t in line.split() if "=" in t)
                if strata:
                    key = (fields["requestId"], fields["planDigest"], fields["provider"],
                           fields["providerBootId"], fields["role"], fields["artifactDigest"])
                    bounds = int(fields["layerBegin"]), int(fields["layerEnd"])
                else:
                    key = (fields["provider"], fields["bootId"], fields["role"], fields["artifact"])
                    bounds = tuple(map(int, fields["layers"].split("-")))
                require(len(bounds) == 2 and 0 <= bounds[0] < bounds[1] and
                        ranges.setdefault(key, bounds) == bounds, "inconsistent role range")
    return ranges, offers


def check_gpu_bindings(turns, allocated):
    """project_tiger assigns one exclusive device to each CUDA Provider for the boot."""
    bindings = {}
    for turn in turns:
        for role in turn["roles"]:
            if role["device"] != "cuda":
                continue
            provider, uuid = role["provider"], role["uuid"]
            require(uuid and uuid in allocated, "unallocated GPU")
            require(bindings.setdefault(provider, uuid) == uuid, "Provider changed GPU")
    require(len(set(bindings.values())) == len(bindings), "Providers shared an exclusive GPU")


def verify_run(folder, reference, *, external=False, fixed=None, deployment=None):
    """Join one frozen allocation to its Requester, roles and independent token oracle."""
    expected = "EXTERNAL_UNVERIFIED" if external else "COMPLETE"
    gpu = load_json(folder / "gpu-allocation.json")
    check = load_json(folder / "check.json")
    for name in ("up", "down"):
        row = load_json(folder / (name + ".json"))
        job = row["job_reference"]
        require(row["status"] == expected and not row["failure"] and
                row["actor_cleanup"] == "ZERO" and row["scheduler"]["state"] == "COMPLETED" and
                row["scheduler"]["exit_code"] == "0:0" and
                (name == "up" or row["operation_stage"] == "STOPPED") and
                row["boot_id"] == job["boot_id"] and
                check["configuration_digest"] == "sha256:" + job["configuration_sha256"] and
                all(job[k] == gpu[k] for k in ("boot_id", "job_id", "configuration_sha256",
                                               "release_sha256")), "incomplete allocation")
    uuids = {item["uuid"] for item in gpu["devices"]}
    require(gpu["status"] == "OBSERVED" and uuids and len(uuids) == len(gpu["devices"]) and
            uuids == set(gpu["native_probe"]["visible_uuids"]), "GPU visibility mismatch")
    if external:
        local = load_json(folder / "local-up.json")
        down = load_json(folder / "local-down.json")
        for row in (local, down):
            require(row["status"] == "STOPPED" and row["boot_id"] == local["boot_id"] and
                    row["execution"] == "EXTERNAL_UNVERIFIED" and
                    row["requester"]["exit_code"] == 0 and
                    not row["failure"] and row["cleanup"] and
                    all(c["status"] == "ZERO" and not c["forced"] for c in row["cleanup"]),
                    "workstation cleanup")
        uplink = load_json(folder / "uplink.json")
        for key in ("edge", "window"):
            require(all(uplink[key][k] == job[k] for k in
                        ("boot_id", "job_id", "configuration_sha256", "release_sha256")),
                    "uplink mismatch")

    turns = verify_turns(folder, reference, external=external, fixed=fixed, deployment=deployment)
    check_gpu_bindings(turns, uuids)
    return dict(job=job["job_id"], boot=job["boot_id"], turns=turns)


def verify_minindn_pair(folder, reference, *, fixed=None, allocated=(), deployment=None):
    """Verify the two deployment owners before admitting one joined run."""
    uplink = load_json(folder / "uplink.json")
    boots = {}
    for site in ("local", "peer"):
        checked = load_json(folder / (site + "-check.json"))
        require(checked["platform"] == "minindn" and checked["status"] == "CONFIGURATION_CHECKED",
                "unchecked MiniNDN site")
        for stage in ("up", "status", "down"):
            row = load_json(folder / f"{site}-{stage}.json")
            require(row["deployment_id"] == checked["deployment_id"] and
                    row["status"] == "STOPPED" and row["execution"] == "EXTERNAL_UNVERIFIED" and
                    not row["failure"] and row["cleanup"] and
                    all(c["status"] == "ZERO" and not c["forced"] for c in row["cleanup"]) and
                    row["boot_id"] and boots.setdefault(site, row["boot_id"]) == row["boot_id"],
                    f"{site} {stage} incomplete")
            if site == "local":
                require(row["requester"]["exit_code"] == 0, "Requester did not finish")
        if site == "peer":
            for key, name in (("edge", "requester-edge"), ("window", "service-window")):
                receipt = load_json(folder / (name + ".json"))
                require(receipt == uplink[key] and receipt["boot_id"] == boots[site] and
                        receipt["deployment_id"] == checked["deployment_id"] and
                        "sha256:" + receipt["configuration_sha256"] == checked["configuration_digest"],
                        "unbound peer receipt")
    require(boots["local"] != boots["peer"] and
            re.fullmatch("[0-9a-f]{64}", uplink["edge"].get("release_sha256", "")) and
            uplink["edge"]["release_sha256"] == uplink["window"].get("release_sha256"),
            "invalid gateway binding")
    if deployment:
        target = deployment["platform"]["uplink"]
        require(all(target[k] == uplink["edge"][k] for k in
                    ("deployment_id", "configuration_sha256", "release_sha256")) and
                set(uplink["prefixes"]) ==
                {a["identity"] for a in deployment["actors"] if a["external"]},
                "unexpected peer or route")
    turns = verify_turns(folder, reference, external=True, fixed=fixed, deployment=deployment)
    check_gpu_bindings(turns, set(allocated))
    return dict(boots=boots, turns=turns)


def reference_rounds(folder, reference, strata_catalog):
    """Bind the standalone whole-model reference to the deployed Strata inputs."""
    if strata_catalog is None:
        line = reference.read_text().splitlines()[-1]
        prefix = "SPEC220_CPP_MODEL_REFERENCE_PASS "
        require(line.startswith(prefix), "independent oracle failed")
        return json.loads(line[len(prefix):])["modelReference"]["rounds"]
    ref = load_json(reference)
    require(ref["schema"] == "spec295-strata-whole-reference-v1" and
            ref["sourceDigest"] == strata_catalog["source"]["model_manifest_digest"] and
            ref["profileDigest"] == strata_catalog["recipe"]["artifact_profile_digest"],
            "Strata reference material mismatch")
    for i, turn in enumerate(ref["rounds"]):
        for kind in ("input", "options"):
            path = folder / f"turn-{i}-{kind}.{'bin' if kind == 'input' else 'json'}"
            require(turn[kind + "Digest"] == "sha256:" + hashlib.sha256(path.read_bytes()).hexdigest(),
                    "Strata reference input mismatch")
    return ref["rounds"]


def verify_turns(folder, reference, *, external, fixed, deployment=None):
    """Use the same native role, offer, placement and token checks on both platforms."""
    def records(path):
        return [json.loads(line) for line in path.read_text().splitlines() if line.strip()]

    catalog = (deployment or {}).get("requester", {}).get("catalog", {})
    strata = catalog.get("recipe", {}).get("backend_abi") == "ndnsf-di-gguf-strata-greedy-v1"
    layers, offers = provider_evidence(folder, strata=strata)
    oracle = reference_rounds(folder, reference, catalog if strata else None)
    requests = records(folder / "requester-statistics.jsonl")
    roles = [r for path in folder.glob("provider-*-statistics.jsonl")
             for r in records(path) if r["type"] == "request"]
    # expected_turns is a planning horizon. The deployment lists the actual calls.
    expected = len(deployment["requester"]["turns"]) if deployment is not None else 2
    require(expected > 0 and len(requests) == len(oracle) == expected and
            len({r["requestId"] for r in requests}) == len(requests) and
            {r["requestId"] for r in roles} == {r["requestId"] for r in requests},
            "incomplete or unrelated requests")
    placements = {}
    probes = {}
    marker = "NDNSF_DI_NATIVE_PLACEMENT_DECISION requestId="
    log = (folder / "requester.log").read_text()
    sampling = deployment["requester"]["request"].get("sampling") if deployment else None
    if sampling:
        from spec295_collection import check_executed_layers, check_releases, verify_turn
        require(fixed is None, "sampling with fixed placement")
        events = {a["identity"]: (folder / (a["id"] + ".log")).read_text()
                  for a in deployment["actors"] if a["kind"] == "provider"}
    for entry in log.splitlines():
        if " NDNSF_DI_NATIVE_PLACEMENT_OBSERVATION_SNAPSHOT " in entry and "activeProbeGoodputRows=" in entry:
            request_id = entry.split("requestId=", 1)[1].split()[0]
            rows, _ = json.JSONDecoder().raw_decode(entry.split("activeProbeGoodputRows=", 1)[1])
            for row in rows:
                probes.setdefault(request_id, {})[row["sample_digest"]] = {
                    key: row.get(key) for key in ("src_provider", "dst_provider",
                                                 "probe_rate_status", "probe_rate_reason",
                                                 "probe_train_goodput_mbps")}
        if marker in entry:
            request_id = entry.split(marker, 1)[1].split()[0]
            require(request_id not in placements, "ambiguous placement")
            placements[request_id] = json.loads(entry.split("decisionJson=", 1)[1])
    turns = []
    for i, (req, ref) in enumerate(zip(requests, oracle)):
        output = load_json(folder / f"turn-{i}-output.json")
        require(req["requestIndex"] == i + 1 and req["requestCount"] == len(requests) and
                req["responseStatus"] and req["leaseDrainConfirmed"] and not req["error"] and
                req["status"] == "executed" and req["planDigest"] and req["elapsedMs"] > 0 and
                all(req[key] == output[key] for key in ("requestId", "generationId")) and
                output["generatedTokens"] == len(ref["tokenIds"]) > 0 and
                output["tokenIds"] == ref["tokenIds"], f"turn {i} output or lease")
        execution = []
        for role in roles:
            if role["requestId"] != req["requestId"]:
                continue
            ev = role["finalExecutionEvidence"]
            require(role["completionAdmitted"] and not role["failureReason"] and
                    role["planDigest"] == req["planDigest"] and role["epochsExecuted"] > 0 and
                    role["providerBootId"] == ev["providerBootId"] and
                    role["provider"] == ev["providerName"] and role["role"] in ev["roles"] and
                    ev["requestId"] == req["requestId"] and ev["executionCompleted"] == "true" and
                    ev["realCompute"] == "true", f"turn {i} execution")
            device = ev["device"]["kind"]
            offer = offers[req["requestId"]][role["provider"]]
            require(str(offer["boot"]) == str(role["providerBootId"]), "unbound Provider offer")
            if device == "cuda":
                require(any(d["device"].startswith("cuda:") and d["free_memory_mb"] > 0
                            for d in offer["devices"]), "missing CUDA offer")
                expected_runner = "gguf-strata-folder-cuda" if strata else "onnxruntime-cuda"
                require(ev["runnerKind"] == expected_runner and
                        ev["cpuFallbackUsed"] == "false",
                        "unverified CUDA execution")
            else:
                require(external and not strata and device == "cpu" and ev["runnerKind"] == "onnxruntime-cpu"
                        and ev["cpuFallbackUsed"] == "false", "unexpected device")
            key = (role["provider"], role["providerBootId"], role["role"],
                   role["admittedArtifactDigest"])
            if strata:
                key = (req["requestId"], req["planDigest"]) + key
            require(key in layers, "missing verified stage range")
            bounds = layers[key]
            execution.append(dict(provider=role["provider"], role=role["role"], layers=bounds,
                                  device=device, uuid=ev.get("gpuUuid"),
                                  cpuMs=(role["finishedProcessCpuNs"] -
                                         role["startedProcessCpuNs"]) / 1e6))
        decision = placements.get(req["requestId"])
        sample = None
        if sampling:
            require(not decision, "sampling used a policy decision")
            sample = verify_turn(log, req, roles, sampling,
                                 previous=turns[0]["sample"]["receipt"] if turns else None)
            check_executed_layers(sample["receipt"]["action"], execution)
            sample["feedback"] = check_releases(events, req["requestId"], sample["roles"])
            require(sample["admitted"] == len(sample["feedback"]) == sample["receipt"]["providers"],
                    "incomplete ACK evidence")
        elif external:
            require(decision or fixed, "missing placement decision")
        if fixed:
            require(sorted((r["role"], r["provider"]) for r in execution) ==
                    sorted(fixed.items()), "fixed placement mismatch")
        measurements = probes.get(req["requestId"], {})
        if decision:
            for edge in decision["edge_costs"]:
                if edge.get("rate_source") == "ACTIVE_PROBE_GOODPUT":
                    source = measurements[edge["sample_digest"]]
                    require(source["probe_rate_status"] in ("MEASURED_GOODPUT", "CONSERVATIVE_BOUND")
                            and source["src_provider"] == edge["src_peer"]
                            and source["dst_provider"] == edge["dst_peer"], "unbound probe")
            expected_roles = sorted((a["provider"], a["role_key"], a["backend"])
                                    for a in decision["selected_assignments"])
            actual_roles = sorted((r["provider"], r["role"], "onnxruntime-" + r["device"])
                                  for r in execution)
            require(expected_roles == actual_roles, f"turn {i} assignments differ")
        turns.append(dict(requestId=req["requestId"], planDigest=req["planDigest"],
                          decision=decision, probes=measurements,
                          offers=offers.get(req["requestId"], {}),
                          elapsedMs=req["elapsedMs"], tokenIds=output["tokenIds"], roles=execution))
        if sample:
            turns[-1]["sample"] = sample
    return turns


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="private directory for this prepared pair")
    parser.add_argument("--reference", type=Path,
                        help="verify collected evidence against the independent C++ oracle log")
    parser.add_argument("--deployment", type=Path,
                        help="workstation deployment for verifying a fixed placement")
    parser.add_argument("--peer-deployment", type=Path,
                        help="peer MiniNDN projection for verifying a joined run")
    parser.add_argument("--prefix", type=Path)
    parser.add_argument("--ssh-host", default=DEFAULT_SSH_HOST)
    parser.add_argument("--ssh-key", type=Path)
    args = parser.parse_args()
    if args.peer_deployment and not (args.reference and args.deployment):
        parser.error("--peer-deployment requires --reference and --deployment")
    if args.reference:
        deployment = load_json(args.deployment) if args.deployment else None
        fixed = (deployment["requester"].get("fixed_placement", {}).get("role_providers")
                 if deployment else None)
        if args.peer_deployment:
            peer = load_json(args.peer_deployment)
            check_site_owners(deployment, peer)
            allocated = [device for node in deployment["nodes"] + peer["nodes"]
                         for device in node["gpu_devices"]]
            result = verify_minindn_pair(args.root, args.reference, fixed=fixed,
                                         allocated=allocated, deployment=deployment)
        else:
            external = load_json(args.root / "check.json")["external_actors"] > 0
            result = verify_run(args.root, args.reference, external=external, fixed=fixed,
                                deployment=deployment)
        print(json.dumps(result, indent=2))
        return
    if not args.prefix or not args.ssh_key:
        parser.error("running a deployment requires --prefix and --ssh-key")
    require(re.fullmatch(r"[A-Za-z0-9_.]+@[A-Za-z0-9_.-]+", args.ssh_host), "invalid host")
    ssh = ["ssh", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes",
           "-o", "UserKnownHostsFile=" + str(args.ssh_key.parent / "known_hosts"),
           "-o", "ConnectTimeout=10", "-i", str(args.ssh_key), args.ssh_host]
    os.umask(0o077)
    run_site(args.root.resolve(), args.prefix.resolve(), ssh, time.monotonic() + 690)


if __name__ == "__main__":
    main()
