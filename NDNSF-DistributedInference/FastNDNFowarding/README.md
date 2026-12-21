# FastNDNFowarding

This forwarder carries NDN-TLV frames over Unix streams or connected UDP faces.
For Unix streams, use a private directory and fresh socket paths.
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

## MiniNDN node mode

Set `"forwarder": "fast"` in the MiniNDN `platform` object for an inference
deployment on a tree. Omit `fast_tensor_port`. The default remains NFD.
The launcher starts one installed Fast process per namespace, including the
router, under the existing `nfd.<node>` placement and cleanup slot. Applications
connect through the node's Unix socket. All inter-node traffic uses the existing
links and ports. Set the optional MiniNDN `platform.mtu` in bytes to compare
link MTUs. The launcher sets both ends before starting forwarders and checks
the live values in both snapshots. Omitting the field retains MiniNDN's MTU.
For example, a leaf can run

```sh
fast-ndn-forwarding --node "$dir/leaf.sock" --cs-max-packets 0 \
  --multicast /example/group --link 10.0.0.1:6363 10.0.0.2:6363 \
  --prefix /example/group --prefix /example/producer
```

Each `--link LOCAL PEER` owns the following static prefixes. Equal longest
matches multicast. A versioned local subscription inherits the configured
group's network routes. A longer static Producer route takes precedence.
Only local applications can register or unregister prefixes on their own
socket. Keep the socket directory private. Closing a stream removes its
routes and pending requests. One poll loop serves up to 64 connected UDP links
and at least 64 local streams, with 4 MiB of queued output per local stream
and 4096 pending records each for exact and prefix Interests. Each ready UDP
link yields up to eight datagrams without waiting for a full batch. The node
discards truncated datagrams and processes each complete frame separately.
It drains the local Unix queues at the end of a burst, keeping any unsent
suffix for the next writable event. Each outgoing UDP packet remains a
separate datagram.

Nodes with three or more UDP links use two send threads for Data with multiple
downstreams. The poll loop still matches Interests and owns the Content Store.
Each link maps to one FIFO. Unicast traffic uses the poll loop directly while
its FIFO is idle. Otherwise it queues behind earlier packets. Each FIFO holds
up to 32 datagrams including the one being sent. A full FIFO pauses the poll
loop until a slot is free. The UDP queues and the Content Store share one
immutable copy of a multicast Data packet. Eviction releases only the store's
reference. Snapshots and shutdown drain both queues.

The optional Content Store uses each node's `nfd.cs_max_packets` (default 0,
maximum 65536). It evicts oldest entries first, limiting the total Name and
original Data bytes to 64 MiB. A hit never adds another queue record. Only
solicited Data with positive freshness is admitted. Exact lookups check expiry
and any requested implicit digest. Prefix Interests go upstream. Send SIGUSR1
for live UDP face, route, PIT aggregation and cache counters. The launcher
captures them before and after the request workload for `check-minindn-star.py`.

This mode implements the local RIB commands used by ndn-cxx and forwards bare
Interest and Data packets. Use NFD for other management commands, forwarding
hints, LP fragmentation, cyclic topologies and Repo benchmarks.

## MiniNDN tensor router

Set `fast_tensor_port` on one forwarding-only node in a MiniNDN deployment,
for example `"fast_tensor_port": 6364` alongside the node's `nfd` object.
Use a port distinct from NFD's. Each Provider needs its own directly connected
leaf. The installed cluster launcher starts Fast in the router namespace with
the router NFD's CPU placement. It adds a second UDP face at each Provider
NFD and capture routes for the other Providers' `/NDNSF-DI/tensor` subtrees.
The original faces carry control traffic. The links retain their configured
bandwidth and delay. Omit the field to use NFD for all forwarding.

For example, with two point-to-point links and leaf NFDs listening on UDP 6363,
run this command in the router namespace. The deployment launcher derives the
addresses from the actual link endpoints.

```sh
fast-ndn-forwarding \
  --udp-route /example/a/NDNSF-DI/tensor 10.0.0.2:6364 10.0.0.1:6363 \
  --udp-route /example/b/NDNSF-DI/tensor 10.0.0.6:6364 10.0.0.5:6363
```

Each `--udp-route PREFIX LOCAL_IP:PORT PEER_IP:PORT` binds an IPv4 router interface
and connects it to the adjacent leaf NFD. Use two to 64 routes with distinct
prefixes, local addresses and peers. A single poll loop handles one bare
Interest or Data packet per datagram. A second leaf requesting the same
pending name and digest joins the pending entry. Same-leaf retries still
reach the Producer. There is no CS, LP fragmentation or management protocol
on these faces. The exit log reports matched Interests and Data, aggregated
Interests, sends, send errors and invalid frames. The leaf face counters in
`check-minindn-star.py` distinguish Fast from control traffic.

## Shared socket

```sh
fast-ndn-forwarding --socket /path/to/faces.sock
```

The original hub forwards each complete frame unchanged to every other
connection without echo. It allows a larger backlog (one maximum hub frame)
for compatibility. Its registration-free connections must keep their reads
active. Normal ndn-cxx prefix registration requires NFD.

Both Unix modes use two workers by default. Set `--workers N` for 1 to 32 workers.
`--timing` reports the time to route each complete frame and hand it to
send or a bounded output queue. It excludes socket delivery and receiver
scheduling. `--duration SECONDS` bounds a standalone run.

Build the Waf targets `fast-ndn-forwarding` and `fast-ndn-forwarding-tests`.
Native tests cover four Unix connections and three UDP faces. The existing host smoke test checks
the hub's fan-out, no echo and timing counters.

```sh
build/fast-ndn-forwarding-tests
python3 NDNSF-DistributedInference/FastNDNFowarding/benchmark.py build/fast-ndn-forwarding
```
