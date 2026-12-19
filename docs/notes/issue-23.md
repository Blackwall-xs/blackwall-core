# Doc notes for issue 23

[[entry]]
title = D4 - GPU-Side DXR Sanitization & Live BLAS/TLAS (Issue #23, n/dxr-gpu-sanitize
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-d
order = 4
text <<BLACKWALL_TEXT
- [x] **D4 \u2014 GPU-Side DXR Sanitization & Live BLAS/TLAS ([Issue #23](https://github.com/Blackwall-xs/blackwall-core/issues/23), `n/dxr-gpu-sanitize`):** `clamp_ib` and `copy_vb` run as compute dispatches for a geometry the CPU cannot read (`src/shims/xbox_bvh_builder_gpu.h`): the two programs are assembled as DXIL, accepted by `dxil.dll`, and dispatched into `DEFAULT`-heap buffers behind a clean root signature, pipeline states cached per `ID3D12Device5`, the source/destination transitions and a UAV barrier. A two-byte index buffer is widened to four-byte indices and the build is handed that width, a work item count past one dispatch's 65535-group limit is split across several dispatches, and both sanitizers scrub the same magnitude threshold. `XboxBvhBuilder` picks the GPU form for a geometry it cannot read and refuses one whose vertex count is unknown (`src/shims/xbox_bvh_builder_shim.cpp`). `test_dxr_gpu_sanitize` reads the results back, drives `BwXboxBvhBuildSingle` with a `DEFAULT`-heap `R16_UINT` geometry, and walks a live BLAS build, clone, compaction, serialize/deserialize and TLAS build over them on hardware and WARP DXR, with the D3D12 debug layer on. *(~15% of Phase D)*
BLACKWALL_TEXT
