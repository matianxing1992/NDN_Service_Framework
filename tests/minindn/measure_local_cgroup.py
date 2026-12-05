#!/usr/bin/env python3
"""Run one local experiment phase with cgroup v1 CPU, memory, and block I/O accounting."""

import argparse
import json
import os
from pathlib import Path
import stat
import subprocess
import time


def groups():
    root = Path("/sys/fs/cgroup")
    controllers_needed = {"memory", "blkio", "cpuacct"}
    current = {}
    for row in Path("/proc/self/cgroup").read_text().splitlines():
        _, controllers, relative = row.split(":", 2)
        for name in controllers.split(","):
            if name in controllers_needed:
                current[name] = root / name / relative.lstrip("/")
    if set(current) != controllers_needed:
        raise ValueError("the local phase requires CPU, memory, and block I/O accounting")
    if len({directory.relative_to(root / name) for name, directory in current.items()}) != 1:
        raise ValueError("CPU, memory, and block I/O accounting must cover the same cgroup")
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
    return dict(
        steadyNs=time.monotonic_ns(),
        cpuUsageNs=int((group["cpuacct"] / "cpuacct.usage").read_text()),
        memoryLimitBytes=int((memory / "memory.limit_in_bytes").read_text()),
        peakBytes=int((memory / "memory.max_usage_in_bytes").read_text()),
        rssBytes=int(stats["total_rss"]), fileCacheBytes=int(stats["total_cache"]),
        memoryLimitEvents=int((memory / "memory.failcnt").read_text()),
        hostAvailableBytes=int(available) * 1024, blockIoBytes=by_device,
    )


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


def resident_bytes(fd):
    target = f"/proc/self/fd/{fd}"
    result = subprocess.run(["fincore", "--json", "--bytes", "-o", "RES", target],
                            pass_fds=(fd,), capture_output=True, text=True, check=True, timeout=30)
    return json.loads(result.stdout)["fincore"][0]["res"]


def prepare_cold_weights(path):
    started = time.monotonic()
    with path.open("rb") as stream:
        fd = stream.fileno()
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_size == 0:
            raise ValueError("cold weights require a nonempty regular file")
        before = resident_bytes(fd)
        os.fdatasync(fd)
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        after = resident_bytes(fd)
        if after:
            raise ValueError(f"could not clear {after} resident bytes from {path}")
        return dict(path=str(path), sizeBytes=info.st_size,
                    residentBeforeBytes=before, residentAfterBytes=after,
                    seconds=time.monotonic() - started)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--memory-limit", type=int, required=True)
    parser.add_argument("--peak-budget", type=int,
                        help="fail if the measured memory peak exceeds this many bytes")
    parser.add_argument("--cold-weights", type=Path)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command:
        parser.error("a phase command is required")
    if args.peak_budget is not None and args.peak_budget <= 0:
        parser.error("the peak budget must be positive")
    try:
        group = groups()
        before = snapshot(group)
        if before["memoryLimitBytes"] != args.memory_limit or args.memory_limit <= 0:
            raise ValueError("local phase is outside the requested memory limit")
        with args.output.open("x", encoding="utf-8") as receipt:
            cold_weights = prepare_cold_weights(args.cold_weights) if args.cold_weights else None
            if cold_weights is not None:
                before = snapshot(group)
            return_code = subprocess.run(command, check=False).returncode
            after = snapshot(group)
            cpu_ns = after["cpuUsageNs"] - before["cpuUsageNs"]
            if cpu_ns < 0:
                raise ValueError("cgroup CPU counter decreased")
            result = dict(scope="local-cgroup-v1", returnCode=return_code,
                          seconds=(after["steadyNs"] - before["steadyNs"]) / 1e9,
                          cpuUsageNs=cpu_ns, before=before, after=after, coldWeights=cold_weights,
                          blockIoBytes=delta(before["blockIoBytes"], after["blockIoBytes"]))
            if args.peak_budget is not None:
                result["peakBudgetBytes"] = args.peak_budget
                result["peakBudgetPassed"] = after["peakBytes"] <= args.peak_budget
            json.dump(result, receipt)
            receipt.write("\n")
        if return_code == 0 and result.get("peakBudgetPassed") is False:
            raise ValueError(
                f'measured cgroup peak {after["peakBytes"]} B exceeds {args.peak_budget} B')
    except (OSError, subprocess.SubprocessError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    return return_code if return_code >= 0 else 128 - return_code


if __name__ == "__main__":
    raise SystemExit(main())
