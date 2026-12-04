#!/usr/bin/env python3
"""Run one local experiment phase with cgroup v1 memory and block I/O accounting."""

import argparse
import json
from pathlib import Path
import subprocess
import time


def groups():
    root = Path("/sys/fs/cgroup")
    current = {}
    for row in Path("/proc/self/cgroup").read_text().splitlines():
        _, controllers, relative = row.split(":", 2)
        for name in controllers.split(","):
            if name in ("memory", "blkio"):
                current[name] = root / name / relative.lstrip("/")
    if set(current) != {"memory", "blkio"}:
        raise ValueError("the local phase requires memory and block I/O accounting")
    if current["memory"].relative_to(root / "memory") != current["blkio"].relative_to(root / "blkio"):
        raise ValueError("memory and block I/O accounting must cover the same cgroup")
    return current


def snapshot(group):
    memory = group["memory"]
    io = group["blkio"] / "blkio.throttle.io_service_bytes_recursive"
    by_device = {}
    for row in io.read_text().splitlines():
        fields = row.split()
        if len(fields) == 3 and fields[1] in ("Read", "Write"):
            name, direction, value = fields
            by_device.setdefault(name, {})[direction.lower()] = int(value)
    stats = dict(row.split() for row in (memory / "memory.stat").read_text().splitlines())
    host = Path("/proc/meminfo").read_text().splitlines()
    available = next(row.split()[1] for row in host if row.startswith("MemAvailable:"))
    return dict(steadyNs=time.monotonic_ns(), memoryLimitBytes=int((memory / "memory.limit_in_bytes").read_text()),
                peakBytes=int((memory / "memory.max_usage_in_bytes").read_text()),
                rssBytes=int(stats["total_rss"]), fileCacheBytes=int(stats["total_cache"]),
                memoryLimitEvents=int((memory / "memory.failcnt").read_text()),
                hostAvailableBytes=int(available) * 1024, blockIoBytes=by_device)


def delta(before, after):
    result = {}
    for device in sorted(before.keys() | after.keys()):
        result[device] = {}
        for direction in ("read", "write"):
            value = after.get(device, {}).get(direction, 0) - before.get(device, {}).get(direction, 0)
            if value < 0:
                raise ValueError(f"block I/O counter decreased for {device}")
            result[device][direction] = value
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--memory-limit", type=int, required=True)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command:
        parser.error("a phase command is required")
    try:
        group = groups()
        before = snapshot(group)
        if before["memoryLimitBytes"] != args.memory_limit or args.memory_limit <= 0:
            raise ValueError("local phase is outside the requested memory limit")
        with args.output.open("x", encoding="utf-8") as receipt:
            return_code = subprocess.run(command, check=False).returncode
            after = snapshot(group)
            json.dump(dict(scope="local-cgroup-v1", returnCode=return_code,
                           seconds=(after["steadyNs"] - before["steadyNs"]) / 1e9,
                           before=before, after=after,
                           blockIoBytes=delta(before["blockIoBytes"], after["blockIoBytes"])), receipt)
            receipt.write("\n")
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    return return_code if return_code >= 0 else 128 - return_code


if __name__ == "__main__":
    raise SystemExit(main())
