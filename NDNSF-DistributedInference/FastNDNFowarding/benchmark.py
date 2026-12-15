#!/usr/bin/env python3
"""Smoke and forwarding-latency measurement for fast-ndn-forwarding.

The forwarder speaks the same raw concatenated NDN-TLV stream as ndn-cxx's
unix:// transport.  This host-side harness checks fan-out/no-echo semantics and
reads the forwarder's explicitly enabled timing summary; normal forwarding
prints nothing.
"""

import json
import os
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path


def varint(value):
    if value < 252:
        return bytes([value])
    if value <= 0xFFFF:
        return bytes([253]) + value.to_bytes(2, "big")
    if value <= 0xFFFFFFFF:
        return bytes([254]) + value.to_bytes(4, "big")
    return bytes([255]) + value.to_bytes(8, "big")


def tlv(block_type, value):
    return varint(block_type) + varint(len(value)) + value


def recv_exact(sock, size):
    chunks = []
    while size:
        chunk = sock.recv(size)
        if not chunk:
            raise RuntimeError("unexpected socket close")
        chunks.append(chunk)
        size -= len(chunk)
    return b"".join(chunks)


def connect(path, deadline):
    while time.monotonic() < deadline:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(path)
            return sock
        except OSError:
            sock.close()
            time.sleep(0.005)
    raise RuntimeError("forwarder socket did not become ready")


def main():
    binary = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("build/fast-ndn-forwarding")
    if not binary.is_absolute():
        binary = (Path(__file__).resolve().parents[2] / binary).resolve()
    frames = int(os.environ.get("NDNSF_FF_FRAMES", "2000"))
    payload_size = int(os.environ.get("NDNSF_FF_PAYLOAD", "7000"))

    temp = tempfile.mkdtemp(prefix="fast-ndn-forwarding-")
    sock_path = os.path.join(temp, "faces.sock")
    stderr_path = os.path.join(temp, "forwarder.err")
    with open(stderr_path, "wb") as err:
        proc = subprocess.Popen(
            [str(binary), "--socket", sock_path, "--timing", "--duration", "8"],
            stdout=subprocess.DEVNULL,
            stderr=err,
        )
    try:
        deadline = time.monotonic() + 5
        a = connect(sock_path, deadline)
        b = connect(sock_path, deadline)
        c = connect(sock_path, deadline)

        # Fan-out to both other faces, no echo to the source face.
        data = tlv(6, b"\x5d" * 64)
        a.sendall(data)
        assert recv_exact(b, len(data)) == data
        assert recv_exact(c, len(data)) == data
        a.settimeout(0.05)
        try:
            echoed = a.recv(1)
            raise AssertionError(f"source face received echo: {echoed!r}")
        except socket.timeout:
            pass
        a.settimeout(None)

        interest = tlv(5, b"interest")
        b.sendall(interest)
        assert recv_exact(a, len(interest)) == interest
        assert recv_exact(c, len(interest)) == interest
        b.settimeout(0.05)
        try:
            echoed = b.recv(1)
            raise AssertionError(f"source face received echo: {echoed!r}")
        except socket.timeout:
            pass
        b.settimeout(None)

        c.close()
        data_payload = tlv(6, b"\x7a" * payload_size)
        interest_payload = tlv(5, b"\x6b" * 128)
        start = time.monotonic_ns()

        def receive_all():
            for index in range(frames):
                size = len(data_payload if index % 2 == 0 else interest_payload)
                recv_exact(b, size)

        receiver = threading.Thread(target=receive_all)
        receiver.start()
        for index in range(frames):
            a.sendall(data_payload if index % 2 == 0 else interest_payload)
        receiver.join()
        elapsed_ns = time.monotonic_ns() - start
        a.close()
        b.close()
        proc.terminate()
        proc.wait(timeout=5)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)

    report = {
        "frames": frames,
        "payloadBytes": payload_size,
        "clientTransferMs": elapsed_ns / 1e6,
        "clientThroughputMBps": (frames // 2 * len(data_payload) + (frames - frames // 2) * len(interest_payload)) / (elapsed_ns / 1e9) / 1e6,
        "forwarderTiming": [],
    }
    for line in Path(stderr_path).read_text(errors="replace").splitlines():
        if line.startswith("FASTNDNFORWARDING_TIMING "):
            parts = line.split()
            fields = dict(item.split("=", 1) for item in parts[2:] if "=" in item)
            report["forwarderTiming"].append({
                "kind": parts[1],
                "count": int(fields["count"]),
                "minUs": float(fields["min_us"]),
                "meanUs": float(fields["mean_us"]),
                "maxUs": float(fields["max_us"]),
            })
    if not any(item["kind"] == "DATA" for item in report["forwarderTiming"]):
        raise AssertionError("missing forwarder DATA timing summary")
    print(json.dumps(report, indent=2))
    # Keep the temp directory only long enough to inspect a failure.
    if proc.returncode != 0:
        raise AssertionError(f"forwarder exited {proc.returncode}: {Path(stderr_path).read_text(errors='replace')}")


if __name__ == "__main__":
    main()
