"""Run and verify a frozen Strata inference workload. The runner owns sampling."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import select
import signal
import subprocess
import time

parser = argparse.ArgumentParser()
parser.add_argument("config", type=Path)
parser.add_argument("output", type=Path)
parser.add_argument("--rounds", type=int, default=2)
parser.add_argument("--relay-fds", type=int, nargs=2)
parser.add_argument("--layer", type=int, default=18)
parser.add_argument("--remote-slots", type=int, default=64)
args = parser.parse_args()
configuration = json.loads(args.config.read_text())
reference_path = Path(configuration["reference"])
reference_bytes = reference_path.read_bytes()
reference_hash = hashlib.sha256(reference_bytes).hexdigest()
if configuration.get("referenceSha256", reference_hash) != reference_hash:
    raise ValueError("sealed token reference digest mismatch")
reference = json.loads(reference_bytes)
prompt, tokens = reference["promptTokenIds"], reference["tokenIds"]
if len(prompt) != 4096 or len(tokens) != 512 or reference["maxNewTokens"] != 512:
    raise ValueError("expected the frozen 4096/512 workload")
if args.rounds <= 0:
    parser.error("--rounds must be positive")
argv = list(configuration["arguments"])
env = dict(configuration["environment"])
context = argv[argv.index("--max-context") + 1] if "--max-context" in argv else "8192"
fd = tuple(args.relay_fds or [])
if fd:
    env["STRATA_NDNSF_EP_MAIN_FD"], env["STRATA_NDNSF_EP_REMOTE_FD"] = map(str, fd)
    if not os.environ.get("STRATA_NDNSF_EP_ALL_LAYERS"):
        env["STRATA_NDNSF_EP_LAYER"] = str(args.layer)
    else:
        env.pop("STRATA_NDNSF_EP_LAYER", None)
    if not os.environ.get("SPEC285_TRUE_EP"):
        argv += ["--expert-cache-device1", str(args.remote_slots)]
    else:
        # Create the remote-expert handle without duplicating the peer
        # partition cache; the remote provider owns that cache.
        argv += ["--expert-cache-device1", "1"]
else:
    # Match the EP actors' explicit table I/O and routing settings on the local control.
    if "--ple-io" in argv:
        if argv[argv.index("--ple-io") + 1] != "direct":
            parser.error("the EP comparison requires --ple-io direct")
    else:
        argv += ["--ple-io", "direct"]
    env.update(STRATA_WINDOW_WARM="0", STRATA_ROUTE_TAIL_SKIP="0")
args.output.mkdir()
(args.output / "config.json").write_text(json.dumps(dict(
    arguments=argv, environment=env, reference=str(reference_path),
    referenceSha256=reference_hash), indent=2) + "\n")
def interrupted(signum, frame):
    raise InterruptedError(f"benchmark interrupted by signal {signum}")

signal.signal(signal.SIGTERM, interrupted)
# Full EP moves the sparse prompt in addition to all decode layers.
full_ep = fd and os.environ.get("SPEC285_TRUE_EP") and os.environ.get("STRATA_NDNSF_EP_ALL_LAYERS")
deadline = time.monotonic() + (3600 if full_ep else 720)
rows = []
with (args.output / "stderr.log").open("w") as errors, (args.output / "stdout.log").open("w") as raw:
    process = subprocess.Popen(argv, env=env, pass_fds=fd, stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, stderr=errors, start_new_session=True)
    for descriptor in fd:
        os.close(descriptor)
    try:
        ready = False
        pending = bytearray()
        issued = 0
        emitted = []
        received = []
        mismatch = []
        sentence = ("GEN 512 " + ",".join(map(str, prompt)) + "\n").encode()

        def launch():
            start = time.monotonic()
            process.stdin.write(sentence)
            process.stdin.flush()
            return start

        while len(rows) < args.rounds:
            interval = deadline - time.monotonic()
            if interval <= 0 or not select.select([process.stdout], [], [], interval)[0]:
                raise RuntimeError("timeout waiting for Strata request progress")
            chunk = os.read(process.stdout.fileno(), 65536)
            if not chunk:
                raise RuntimeError(f"Strata closed stdout early, code {process.poll()}")
            pending.extend(chunk)
            while b"\n" in pending:
                newline = pending.index(10)
                line = bytes(pending[:newline]).decode()
                del pending[:newline+1]
                raw.write(line + "\n")
                raw.flush()
                if line.startswith("READY "):
                    if ready or line.split()[1] != context: raise RuntimeError(line)
                    ready = True
                    started = launch()
                    issued += 1
                elif line.startswith("ERR "):
                    raise RuntimeError(line)
                elif line.startswith("T "):
                    if not ready or len(received) >= len(tokens): raise RuntimeError(line)
                    token = int(line.split()[1])
                    if tokens[len(received)] != token:
                        mismatch.append(dict(position=len(received), expected=tokens[len(received)], actual=token))
                    received.append(token)
                    emitted.append(time.monotonic())
                elif line.startswith("DONE "):
                    end = time.monotonic()
                    fields = line.split()
                    if fields[1:3] != ["512", "4096"] or len(received) != 512:
                        raise RuntimeError(line)
                    intervals = sorted(1000 * (later - earlier)
                                       for earlier, later in zip(emitted, emitted[1:]))
                    row = dict(round=issued, intervals=len(intervals),
                               inter_token_ms={str(q): intervals[(len(intervals)*q+99)//100-1]
                                               for q in (50, 95, 99)}, ttft_s=emitted[0]-started,
                               decode_tok_s=511 / (emitted[-1] - emitted[0]), total_s=end-started,
                               token_match=not mismatch, first_mismatch=mismatch[:1],
                               mismatches=len(mismatch), status_line=line,
                               tokens_sha256=hashlib.sha256(json.dumps(received).encode()).hexdigest())
                    rows.append(row)
                    with (args.output / "summary.jsonl").open("a") as output:
                        print(json.dumps(row), file=output)
                    if len(rows) == args.rounds:
                        break
                    received, emitted, mismatch = [], [], []
                    started = launch()
                    issued += 1
        process.stdin.close()
        if process.wait(timeout=15) != 0:
            raise RuntimeError("Strata failed cleanup")
    finally:
        if process.poll() is None:
            os.killpg(process.pid, signal.SIGTERM)
            try:
                process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()
if any(not row["token_match"] for row in rows):
    raise SystemExit("independent Strata token reference mismatch")
