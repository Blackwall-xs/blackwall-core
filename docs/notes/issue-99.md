# Doc notes for issue 99

[[entry]]
title = D5 - Batched, Serialized and Rehydrated Structures (Issue #99, n/f16-gpu-bvh-batched-rehydrate
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-d
order = 5
text <<BLACKWALL_TEXT
- [x] **D5 \u2014 Batched, Serialized and Rehydrated Structures ([Issue #99](https://github.com/Blackwall-xs/blackwall-core/issues/99), `n/f16-gpu-bvh-batched-rehydrate`):** the console's builder hands a title's whole batch of structures to one command list and a structure's serialized bytes to a later run, and both were missing: every structure was recorded and submitted on its own, and nothing could turn a structure back into a structure from bytes. The recording is now split from the submission (`RecordOne` / `BuildOne` / `BuildBatched` in `src/shims/xbox_bvh_builder_shim.cpp`), so a batch lands on one list and the queue sees one submission, and the buffers a recording reads - the uploaded geometry of a geometry the CPU could read and the instances of a top level - are kept alive until that submission completes instead of being released behind recorded commands, which removed the device. Four exports complete the mangled surface to 16 methods, 24 items (`src/shims/xbox_bvh_builder.def`, documented in `include/blackwall/gpu/d3d12_xs_abi.h`): `BuildRaytracingAccelerationStructureBatchedX` (a batch of host build descriptors, one submission), `SerializeRaytracingAccelerationStructureX` (the device's `SERIALIZE` copy read back to the caller's memory, sized from the `SERIALIZATION` postbuild info, a null or too small buffer answering the size alone), `RehydrateRaytracingAccelerationStructureFromBlobX` (the bytes uploaded and turned back into a structure with `DESERIALIZE`) and `DiscardRaytracingAccelerationStructureX` (a structure and its resources dropped with its address). `test_dxr_gpu_sanitize` builds two bottom-level structures over a `DEFAULT`-heap `R16_UINT` geometry in one batched call, serializes the first, rehydrates it from those bytes, checks the rehydrated structure serializes to the same size, raises a top-level structure over all three in a second batched call, and discards every address, with the device's removal reason `S_OK` and the debug layer's corruption count zero. *(~5% of Phase D)*
BLACKWALL_TEXT

[[entry]]
title = Batched builds and the serialized round trip (issue #99
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-4
order = 1
text <<BLACKWALL_TEXT
- [x] **Batched builds and the serialized round trip (issue `#99`):** a batch of build descriptors is recorded on one command list and submitted once, a built structure is serialized into the caller's memory, rehydrated from those bytes with the device's `DESERIALIZE` copy, and discarded with its address, all verified in `test_dxr_gpu_sanitize` with the device's removal reason `S_OK`.
BLACKWALL_TEXT
