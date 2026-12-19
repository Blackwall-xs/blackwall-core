# Doc notes for issue 17

[[entry]]
title = C1 - Wire Console Descriptor Heap Translation (Issue #17, n/d3d12-descriptor-heap-wire
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-c
order = 1
text <<BLACKWALL_TEXT
- [x] **C1 \u2014 Wire Console Descriptor Heap Translation ([Issue #17](https://github.com/Blackwall-xs/blackwall-core/issues/17), `n/d3d12-descriptor-heap-wire`):** `DecodeConsoleDescriptor` and `DecodeConsoleSampler` are called by `D3D12XboxWriteConsoleDescriptor` / `D3D12XboxWriteConsoleSampler` in `d3d12_xs_shim.cpp` and write the host view or sampler into a live heap; the element arithmetic and constant-buffer limits are `TranslateConsoleBufferView` / `TranslateConsoleConstantBufferView` in `coherence.cpp`, verified in `test_d3d12_console_descriptor`. *(30% of Phase C)*
BLACKWALL_TEXT
