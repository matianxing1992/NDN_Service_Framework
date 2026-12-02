# Raw T51 runner two-request serve evidence

Job `315193`, Tiger, 2026-12-02. The runner received two token lines (`1` and
`1,2`) over one `--serve` process.

Result: `output bytes: 1034248`, `count1: 129280`, `count2: 129280`.
`1034248 = 2 * (4 + 129280 * 4)`, proving two complete logits responses from one
loaded process.

Files: `sacct.txt`, `sbatch.sh`, `log-summary.txt`; full log remains at
`/project/tma1/ndnsf-di/ndnsf-gguf-serve2-315193.log`.
This is runner transport evidence, not an NDNSF Provider or T52 result.
