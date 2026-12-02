# Raw T51 three-tier expert supply evidence

Job `315225`, Tiger, 2026-12-02, itiger10. `GgufExpertSupply` read real expert 0
and 383 from shard 2 through all three tiers:

```
tiers nvme 2580480 host 2580480 device 2580480 uploads 1 equal 1
```

The fake device upload is controlled by the probe; host and NVME bytes are real
and identical. This validates the tier boundary on real data, not a GPU kernel or
T52.
