# Raw T51 NDNSF runner-boundary evidence

Job `315208`, Tiger, 2026-12-02. The probe exercised both the real
`GgufServeBackend` and the `GgufLogitsRunner` wrapper over one model load:

```
first count 129280 first -4.900907 -1.034671 -1.253517
second count 129280 first -4.980574 0.617263 -2.073534
runner count 129280 first -4.900907 -1.034671 -1.253517
```

`runner count` is decoded from the TensorBundle returned by
`GgufLogitsRunner::run`, using a real `input_ids` int64 bundle. This validates
the NDNSF runner boundary on the frozen model. It is not Provider role/profile
selection, expert supply, or T52.
