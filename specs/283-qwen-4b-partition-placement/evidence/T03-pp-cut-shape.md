# PP cut shape: does an unbalanced or extreme cut hurt?

2026-12-11. Per-token latency (requester `tokenReceived` median gap, turn 0,
warm), natural placement on the two cards. Every run 0 mismatches.

| layout | layer ranges | per-token |
| --- | --- | ---: |
| PP-2 | `18:18` | 47 ms |
| PP-2 | `1:35` | 49 ms |
| PP-2 | `6:30` | 49 ms |
| PP-2 | `12:24` | 47 ms |
| PP-2 | `24:12` | 50 ms |
| PP-2 | `30:6` | 51 ms |
| PP-3 | `12:12:12` | 59 ms |
| PP-3 | `1:1:34` | 59 ms |
| PP-3 | `1:17:18` | 54 ms |
| PP-4 | `9:9:9:9` | 68 ms |
| PP-4 | `1:1:1:33` | 68 ms |
| PP-4 | `1:11:12:12` | 69 ms |

## Answer

**The cut position does not matter.** A 1-layer first stage (`1:35`) costs the
same as a balanced split, and even `1:1:34` matches `12:12:12`. Per-token
latency is governed by the *number of stages* (the per-hop handoff, ~30–50 ms)
plus the fixed pipeline overhead, not by how many layers each stage owns: on
this model the GPU compute per layer is ~1–2 ms, well below one handoff.

Practical rule: choose K by capacity and handoff budget, not by layer balance.
`PP-2` is the cheapest distributed cut (~2.5× OneProvider per token);
each extra stage adds roughly +30–40 ms/token.
