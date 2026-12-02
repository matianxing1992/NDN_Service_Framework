# Raw T51 runner smoke evidence

Collected read-only from Tiger on 2026-12-02 for Slurm job `315151`.

| File | Source command | sha256 |
| --- | --- | --- |
| `sacct.txt` | `sacct -j 315151 --format=JobID,JobName%20,NodeList,AllocTRES%60,State,ExitCode,Elapsed -P` | `7d815060a962280c16e03bfe1dac30bc5eeac2005e0fdbb087e6931224c5be72` |
| `sbatch.sh` | `cat /project/tma1/ndnsf-di/ndnsf-gguf-runner-smoke.sbatch` | `15a7b7cb4536b89ed8a993d2fa8e7d7abc29830f6d4c8a44df95f7b053e9676b` |
| `log-summary.txt` | `sha256sum`, `stat`, `tail -5` of `ndnsf-gguf-runner-315151.log` | `7287777425b6916a42d6db5c37edfd8fdf8a6c4af54d39d1e7a846a19f4fba8f` |

The full log remains on Tiger at
`/project/tma1/ndnsf-di/ndnsf-gguf-runner-315151.log`
(548612 bytes, sha256 `2d116077f778ea20467e5f47d3021753bdd78ac280a0eb307c4ca59cb316661a`).
This evidence supports the standalone one-token runner smoke only.
