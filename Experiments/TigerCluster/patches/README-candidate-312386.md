# Candidate 312386 backport

`candidate-312386-backport.patch` is the exact diff applied on top of candidate
`1036c0d5` (the 312382 source) to build the ephemeral 360p mixed-backend SIF
`312386`:

- `examples/DI_NativeRequester.cpp`: `validateWanPlacement` transplanted from the
  spec271 branch so UMT5 single + DiT pp + VAE single is a supported mixed layout.
- `tests/fixtures/wan-video/wan-video-oracle.cpp`: CPU-Provider acceptance
  (`verifyCpuRequest`, CPU statistics branch, backend-dependent trace) backported
  to the candidate's older reference API.

Source archive used by the build: sha256
`69c7fd141df211ab75b681fcebbf47c8c11dab02c49757f73b4a078b01fbfa48`, seal
`5ae4d3bc9af4eaceaca11b6e6a74a3fcbfd02ca638f6d8561ad7a1bf9a0e6add`; resulting SIF
`c577263cf1184db9ea198c0f95fb444b00a5fb731d0a1c7d33744a9853c8bff9`.
The build log was labelled `LOCAL_SIF_BUILT_UNQUALIFIED` because it is not a
HEAD-source SIF; it is a diagnostic image only, not main-acceptance evidence.
