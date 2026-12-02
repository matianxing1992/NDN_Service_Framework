# Raw T51 NDNSF serve-backend two-request evidence

Job `315206`, Tiger, 2026-12-02. The same `GgufServeBackend` instance served two
requests (`{1}` then `{1,2}`) from one spawned runner process.

```
first count 129280 first -4.900907 -1.034671 -1.253517
second count 129280 first -4.980574 0.617263 -2.073534
```

Both vectors are complete and differ with the input, proving the persistent
serve backend path works for repeated NDNSF calls. This is a backend/probe
result, not Provider role/profile execution or T52.
