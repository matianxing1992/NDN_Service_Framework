# Raw T51 runner serve smoke evidence

Collected read-only from Tiger on 2026-12-02 for Slurm job `315186`.

| File | Source command |
| --- | --- |
| `sacct.txt` | `sacct -j 315186 --format=JobID,JobName%20,NodeList,AllocTRES%60,State,ExitCode,Elapsed -P` |
| `sbatch.sh` | `cat /project/tma1/ndnsf-di/ndnsf-gguf-serve-smoke.sbatch` |
| `log-summary.txt` | `sha256sum`/`stat` of the job log plus the three result lines |

The full job log remains at
`/project/tma1/ndnsf-di/ndnsf-gguf-serve-315186.log` (583 bytes, sha256
`286ef14431fc3af4e9e0ad50b550069b5b7da0fee444f40692a0a4d63dbe10ff`).

Result: `output bytes: 517124`, `count: 129280`,
`first logits: -4.900907 -1.0346713 -1.2535169`. This proves the real runner's
`--serve` protocol emitted a complete 129,280-float logits vector after loading
the six-shard GGUF. It is not an NDNSF Provider or T52 result.
