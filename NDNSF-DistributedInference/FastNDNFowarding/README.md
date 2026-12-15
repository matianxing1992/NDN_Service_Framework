# FastNDNFowarding

Local NDN face hub for the EP-2 two-provider setup. It speaks the same raw
concatenated NDN-TLV stream as ndn-cxx `unix://` faces, so a Provider can use a
normal `ndn::Face` with:

```text
unix:///path/to/faces.sock
```

Run (default 2 forwarding workers):

```text
fast-ndn-forwarding --socket /path/to/faces.sock
```

Use `--workers N` to select a different fixed worker count. Each worker owns its
connections' receive buffers and parses complete frames; the frame is sent
unchanged to all other faces. No worker is created per packet and there is no
packet queue between workers.

The process binds one `AF_UNIX` stream socket. Every complete NDN-TLV block
received from a connected face is forwarded unchanged to every other connected
face; the source face receives no echo. It does not decode Interest or Data,
does not re-encode, and does not log per packet. The forwarding path is a single
poll loop: read directly into the connection buffer, parse only the TLV length,
and hand the same buffer to `send()` for each destination.

`--timing` enables one bounded summary at exit (normal operation is silent). It
reports the time from a complete frame being received to the last destination
`send()` returning:

```text
fast-ndn-forwarding --socket /path/to/faces.sock --timing --duration 8
```

Host-side smoke and latency measurement:

```text
python3 NDNSF-DistributedInference/FastNDNFowarding/benchmark.py build/fast-ndn-forwarding
```

The benchmark uses 7000-byte Data frames and small Interest frames, checks
fan-out without source echo, and prints the forwarder's `DATA`/`INTEREST` timing
summary.
