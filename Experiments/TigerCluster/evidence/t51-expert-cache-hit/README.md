# Raw T51 real expert-cache hit evidence

Job `315218`, Tiger, 2026-12-02, itiger10. Each probe process acquired the same
real expert twice:

```
expert 0 bytes 2580480 first 128 repeat 128 misses 1 hits 1 resident 2580480
expert 383 bytes 2580480 first 5 repeat 5 misses 1 hits 1 resident 2580480
```

The first acquisition reads from shard 2; the second is a cache hit with the same
bytes and identity. This validates lease retention/cache-hit behavior on real
data, not a runner or T52.
