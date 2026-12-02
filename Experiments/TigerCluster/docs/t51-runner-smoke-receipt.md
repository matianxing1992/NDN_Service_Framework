# T51 native runner smoke receipt (Tiger)

Job `315151`, recorded 2026-12-02 from the Tiger cluster.

```
$ sacct -j 315151 --format=JobID,NodeList,AllocTRES,State,ExitCode,Elapsed
315151        itiger01  billing=16,cpu=16,mem=140G,node=1  COMPLETED  0:0  00:20:17
315151.batch            cpu=16,mem=140G,node=1             COMPLETED  0:0  00:20:17
315151.extern           billing=16,cpu=16,mem=140G,node=1  COMPLETED  0:0  00:20:17
```

The submitted script
`/project/tma1/ndnsf-di/ndnsf-gguf-runner-smoke.sbatch` contains
`#SBATCH -w itiger01`, `--mem=140G`, and executes:

```
ndnsf-di-gguf-runner -m .../DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00001-of-00006.gguf \
  -p Hello -n 1 -ngl 0 -t 16 -c 64
```

Log: `/project/tma1/ndnsf-di/ndnsf-gguf-runner-315151.log`
size `548612` bytes, sha256
`2d116077f778ea20467e5f47d3021753bdd78ac280a0eb307c4ca59cb316661a`.
Tail:

```
{"text":"\n","tokens":[201],"promptTokens":1}
```

Raw evidence files and their hashes are under
`Experiments/TigerCluster/evidence/t51-runner-smoke/`:

- `sacct.txt` — the exact sacct output above;
- `sbatch.sh` — the submitted script;
- `log-summary.txt` — log sha256/size and tail;
- `README.md` — source commands and per-file sha256.

This is a standalone runner smoke, not an NDNSF Provider or T52 result.
