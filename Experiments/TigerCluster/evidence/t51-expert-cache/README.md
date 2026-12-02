# Raw T51 real expert-cache evidence

Job `315217`, Tiger, 2026-12-02, itiger10. `GgufExpertCache` read two routed
experts from real shard 2:

```
expert 0 bytes 2580480 first 128 misses 1 hits 0 resident 2580480
expert 383 bytes 2580480 first 5 misses 1 hits 0 resident 2580480
```

Each expert slice is 2,580,480 bytes, matching the header-derived stride. The two
invocations are separate processes, so each reports one miss. This validates the
real expert slice/cache read path, not a runner or T52.
