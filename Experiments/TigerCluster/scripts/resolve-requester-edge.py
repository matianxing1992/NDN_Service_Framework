#!/usr/bin/env python3
"""Resolve the SSH target for one external Requester allocation."""

import argparse
import hashlib
import ipaddress
import json
from pathlib import Path


def resolve(configuration, operation, receipt):
    if operation.get("schema") != "ndnsf-di-slurm-operation-v1":
        raise ValueError("unexpected operation schema")
    if not isinstance(receipt.get("schema"), str) or not receipt["schema"]:
        raise ValueError("unexpected requester-edge receipt schema")
    reference = operation["job_reference"]
    keys = ("job_id", "boot_id", "configuration_sha256", "release_sha256")
    if any(receipt[key] != reference[key] for key in keys):
        raise ValueError("edge receipt belongs to a different allocation")
    canonical = json.dumps(configuration, sort_keys=True, separators=(",", ":")).encode()
    digest = hashlib.sha256(canonical).hexdigest()
    if (digest != reference["configuration_sha256"] or
            digest != operation["configuration_sha256"] or
            receipt["boot_id"] != operation["boot_id"] or
            configuration["deployment_id"] != operation["deployment_id"]):
        raise ValueError("allocation configuration binding differs")
    edge = configuration["requester_edge"]
    node, = (node for node in configuration["nodes"] if node["id"] == edge["node"])
    nfd = node["nfd"]
    if (nfd["mode"] != "managed" or receipt["node"] != node["id"] or
            receipt["address"] != nfd["address"] or receipt["port"] != nfd["port"]):
        raise ValueError("edge endpoint differs from the allocated managed NFD")
    address = ipaddress.IPv4Address(nfd["address"])
    port = nfd["port"]
    if (address.is_unspecified or address.is_multicast or address.is_loopback or
            type(port) is not int or not 1 <= port <= 65535):
        raise ValueError("invalid edge forwarding endpoint")
    return address, port


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("configuration", "operation", "receipt"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    try:
        address, port = resolve(*(json.loads(path.read_bytes()) for path in
                                  (args.configuration, args.operation, args.receipt)))
    except (OSError, KeyError, TypeError, ValueError) as error:
        parser.error(str(error))
    print(address, port)


if __name__ == "__main__":
    main()
