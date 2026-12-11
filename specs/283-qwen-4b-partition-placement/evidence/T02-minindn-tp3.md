# T02 MiniNDN TP-3: star topology, two-hop leaves, token parity

2026-12-10. First `platform.kind=minindn` run of spec283 on the 2×22 GB host.

## Deployment

- Fixture `fixtures/tp3-minindn` (created this round): topology
  `user:provider0`, `user:provider1`, `user:provider2`, each link
  `delay=1ms bw=1000` (the spec's baseline network), NFD per node, Requester /
  Controller / Authority on `user`.
- Three Providers on separate leaf hosts, all bound to the same physical
  `cuda:0` (`gpu_devices=["0"]`, `allowSharing=true`) — the same-card group with
  real network namespaces.
- Work root `/var/lib/spec283/tp3-minindn`, namespace
  `/ndnsf/spec283/tp3minindn`, sealed asset + shared source cache, no Repo.

## Result

| field | value |
|---|---|
| operation | `COMPLETE` |
| requester | exit 0, wall 281.5 s |
| turn-0 | `max_tokens`, 24 tokens, **0 mismatches** vs reference |
| turn-1 | EOS `[151645]`, **0 mismatches** |
| oracle | `NOT_RUN` in the native run; parity against the unfused ORT reference |

## Route evidence

`routes.json` records 48 `nfdc route add` commands. The user node holds routes
to `provider-0/1/2` and `group`; every leaf holds routes to
`controller`, `authority`, `requester` (all on the user node) **and to the other
two providers**, so leaf-to-leaf traffic must traverse the user's NFD. Faces are
UDP (`udp4://10.0.0.x:6363`), i.e. two hops per provider-to-provider path.

## Not covered

- qdisc delay/loss/bandwidth matrix (18 conditions) — needs the network phase.
- Provider restart and cold/warm MiniNDN receipts.
- 64/64 workload fixture.
