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
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import subprocess
import sys
import tempfile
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


def expect(sock, packet):
    if recv_exact(sock, len(packet)) != packet:
        raise RuntimeError("unexpected forwarded frame")


def connect(path, deadline):
    while time.monotonic() < deadline:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(path)
            sock.settimeout(10)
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

    if frames <= 0 or payload_size <= 0:
        raise ValueError("frame count and payload size must be positive")
    with tempfile.TemporaryDirectory(prefix="fast-ndn-forwarding-") as temp, ExitStack() as stack:
        run(binary, frames, payload_size, temp, stack)


def run(binary, frames, payload_size, temp, stack):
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
        a = stack.enter_context(connect(sock_path, deadline))
        b = stack.enter_context(connect(sock_path, deadline))
        c = stack.enter_context(connect(sock_path, deadline))

        # Fan-out to both other faces, no echo to the source face.
        data = tlv(6, b"\x5d" * 64)
        a.sendall(data)
        expect(b, data)
        expect(c, data)
        a.settimeout(0.05)
        try:
            echoed = a.recv(1)
            raise AssertionError(f"source face received echo: {echoed!r}")
        except socket.timeout:
            pass
        a.settimeout(10)

        interest = tlv(5, b"interest")
        b.sendall(interest)
        expect(a, interest)
        expect(c, interest)
        b.settimeout(0.05)
        try:
            echoed = b.recv(1)
            raise AssertionError(f"source face received echo: {echoed!r}")
        except socket.timeout:
            pass
        b.settimeout(10)

        c.close()
        data_payload = tlv(6, b"\x7a" * payload_size)
        interest_payload = tlv(5, b"\x6b" * 128)
        def receive_all():
            for index in range(frames):
                expect(b, data_payload if index % 2 == 0 else interest_payload)

        with ThreadPoolExecutor(max_workers=1) as pool:
            receiver = pool.submit(receive_all)
            start = time.monotonic_ns()
            for index in range(frames):
                a.sendall(data_payload if index % 2 == 0 else interest_payload)
            receiver.result()
            elapsed_ns = time.monotonic_ns() - start
        a.close()
        b.close()
        proc.terminate()
        proc.wait(timeout=5)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)

    stderr = Path(stderr_path).read_text(errors="replace")
    if proc.returncode != 0:
        raise AssertionError(f"forwarder exited {proc.returncode}: {stderr}")
    data_frames = (frames + 1) // 2
    interest_frames = frames // 2
    sent = data_frames * len(data_payload) + interest_frames * len(interest_payload)
    report = {
        "frames": frames,
        "payloadBytes": payload_size,
        "clientTransferMs": elapsed_ns / 1e6,
        "clientThroughputMBps": sent * 1000 / elapsed_ns,
        "forwarderTiming": [],
    }
    for line in stderr.splitlines():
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
    # The forwarder also counts the two smoke frames before measurement.
    counts = {item["kind"]: item["count"] for item in report["forwarderTiming"]}
    if counts != {"DATA": data_frames + 1, "INTEREST": interest_frames + 1}:
        raise AssertionError(f"unexpected forwarder counts: {counts}")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
