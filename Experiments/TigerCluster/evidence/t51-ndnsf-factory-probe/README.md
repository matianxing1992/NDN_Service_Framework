# Raw T51 NDNSF provider-factory boundary evidence

Job `315214`, Tiger, 2026-12-02. The probe registered `gguf-llama-serve` in a
`RegistryNativeModelRunnerFactory`, created it from a `NativeModelRunnerSpec`
with runner/model/context metadata, and ran a real `input_ids` bundle:

```
factory count 129280 first -4.900907 -1.034671 -1.253517
```

The same values match the direct backend and `GgufLogitsRunner` paths. This
validates the maintained factory boundary on the frozen model, but still does not
exercise Provider role/profile selection, expert supply or T52.
