#!/usr/bin/env python3
"""Run the NDNSF controller for the generic DistributedRepo example."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil

from ndnsf_distributed_inference.policy import load_or_generate_deployment


CONFIG_FILE = "examples/python/NDNSF-DistributedRepo/generic_object_store/repo_policy.yaml"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--config", default=CONFIG_FILE)
    parser.add_argument("--generated-policy-dir",
                        default="/tmp/ndnsf-distributed-repo-generic-policy")
    parser.add_argument("--controller-binary", type=Path)
    args = parser.parse_args()
    executable = args.controller_binary or shutil.which("App_ServiceController")
    if not executable:
        parser.error("install App_ServiceController or specify --controller-binary")
    executable = str(Path(executable).resolve(strict=True))
    deployment = load_or_generate_deployment(args.config, args.generated_policy_dir)
    command = [executable, "--controller-prefix", deployment.controller, "--no-demo-identities",
               "--policy-file", deployment.policy_file, "--trust-schema", deployment.trust_schema]
    if deployment.bootstrap_identities:
        command.extend(("--ensure-identities", ",".join(deployment.bootstrap_identities)))
    os.execv(executable, [str(arg) for arg in command])


if __name__ == "__main__":
    raise SystemExit(main())
