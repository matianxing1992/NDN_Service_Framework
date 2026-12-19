# FastNDNFowarding

This local forwarder carries concatenated NDN-TLV frames over Unix streams.
It has two independent modes. Use a private directory and fresh socket paths.
The process refuses an existing path and removes the sockets it owns at exit.

## Directed tensor forwarding

Assign one Unix socket to each Provider's complete tensor prefix. For example,

```sh
dir=$(mktemp -d)
fast-ndn-forwarding --route /example/a/NDNSF-DI/tensor "$dir/a.sock" \
                    --route /example/b/NDNSF-DI/tensor "$dir/b.sock" \
                    --route /example/c/NDNSF-DI/tensor "$dir/c.sock"
```

Each Provider connects to its own socket once to both send and receive. Use 2
to 64 distinct prefix/path pairs. An exact Interest goes to the longest
matching binary component prefix. Missing, offline and self destinations
receive no traffic. Returning Data must arrive on that Producer connection
and match the pending Name. For an Interest ending in an implicit SHA-256
digest, the forwarder hashes the original Data wire once and checks the
requested digest before consuming the entry. It sends the original bytes once
to each unexpired requester and consumes those entries. Disconnects cannot
transfer pending requests to a new connection. There is no content cache.

The supported subset is bare Interest (Name, optional MustBeFresh, Nonce and
InterestLifetime up to one hour) and Data within the ndn-cxx packet limit.
No CanBePrefix, LP fragments, forwarding hints or management commands.
Each Producer connection tracks at most 1024 pending name/requester pairs.
A retry refreshes its entry and goes to the Producer again. At capacity new
pairs time out. An unread destination can queue at most 4 MiB before it is
disconnected. Other destinations continue independently.

The operator controls access to the sockets. Routes are forwarding hints only.
Endpoints still check object names, signatures, service authorization and
request bindings. Keep NFD for registration, discovery and control. The
two-Provider launcher `Experiments/qwen4-ep/run-expert-stream.py` accepts
`--fast-forwarder` to run both processes and use Fast for tensor packets.

For the local dual-trunk experiment, combine `--dual-trunk --fast-forwarder` with
`--tensor-poll-cpus MAIN_FACE MAIN_WORKER REMOTE_FACE REMOTE_WORKER FAST`.
Choose five distinct allowed Linux CPU IDs. After both GPU backends start, the
launcher pins the two Provider main threads, their other threads and Fast to
the corresponding CPUs. It verifies the assignments after each request.
The two Providers poll briefly for Face events, exact results and local relay
frames before blocking. The launcher starts Fast with `--workers 1 --poll-after-read`
on its dedicated CPU. After client read readiness, the worker checks all its
descriptors without blocking for up to 1 ms, then resumes blocking waits.
This can consume extra CPU during inference. The existing `--tensor-cpus`
mode keeps blocking waits and needs only three CPUs.

If both local Strata processes select the same CPU for their host threads,
add `--strata-host-cpus MAIN REMOTE` to `--tensor-poll-cpus`. For example,
`--tensor-poll-cpus 3 4 5 6 7 --strata-host-cpus 0 8` uses seven distinct
allowed CPUs. The launcher waits for both GPU processes to name their host
threads, verifies each belongs to its Provider, and pins only those two
threads. Strata retains control of its expert pools. The `strataHostCpu`
entry in `result.json` records the CPUs, the monotonic binding time in
microseconds and the number of verified rounds. Binding can occur during
the first prefill. A missing host or a changed affinity fails the run.

## Shared socket

```sh
fast-ndn-forwarding --socket /path/to/faces.sock
```

The original hub forwards each complete frame unchanged to every other
connection without echo. It allows a larger backlog (one maximum hub frame)
for compatibility. Its registration-free connections must keep their reads
active. Normal ndn-cxx prefix registration requires NFD.

Both modes use two workers by default. Set `--workers N` for 1 to 32 workers.
`--timing` reports the time to route each complete frame and hand it to
send or a bounded output queue. It excludes socket delivery and receiver
scheduling. `--duration SECONDS` bounds a standalone run.

Build the Waf targets `fast-ndn-forwarding` and `fast-ndn-forwarding-tests`.
The native test uses four connections. The existing host smoke test checks
the hub's fan-out, no echo and timing counters.

```sh
build/fast-ndn-forwarding-tests
python3 NDNSF-DistributedInference/FastNDNFowarding/benchmark.py build/fast-ndn-forwarding
```
