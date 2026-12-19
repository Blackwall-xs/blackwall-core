# Doc notes for issue 18

[[entry]]
title = C2 - Live Bindless Tables & Root Signature Remapping (Issue #18, n/d3d12-bindless-root-sig
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-c
order = 2
text <<BLACKWALL_TEXT
- [x] **C2 \u2014 Live Bindless Tables & Root Signature Remapping ([Issue #18](https://github.com/Blackwall-xs/blackwall-core/issues/18), `n/d3d12-bindless-root-sig`):** `D3D12XboxPlanBindlessRootSignature` remaps a console root signature onto the host's, keeping the console's slot order and holding every parameter to the host's 64-DWORD budget, root-constant ceiling and register windows; `D3D12XboxCreateBindlessRootSignature` builds the host signature with a descriptor table per bindless parameter. `D3D12XboxStageConsoleDescriptorTable` decodes a table of 32/64-byte console descriptors into a live heap (resolving each address against `D3D12XboxRegisterResourceRange`, so a table entry is a real view), and `D3D12XboxSetRootTable` / `SetRootConstants` / `SetRootDescriptor` bind the console parameters. The bindings are published immediately before `DrawInstanced`, `DrawIndexedInstanced`, `Dispatch` and `ExecuteIndirect` together with the heaps they resolve from, and a table whose heap was written since it was bound is re-resolved at that point. The same publication runs on a guest COM command list: `D3D12XboxGetBindlessRootSignatureObject` hands out the signature object a title sets, and the list's own draw, dispatch and indirect paths publish it before submitting, while a raw table handle the guest recorded is dropped when the list's descriptor heaps are replaced. An untrusted `NumParameters` is refused before any array is sized from it. Verified live on WARP in `test_d3d12_bindless_root_sig`: a compute shader indexes a 4-entry bindless SRV table through a root constant and the dispatch's UAV readback matches the table entries, across a second heap window and a re-staged table. *(~40% of Phase C)*
BLACKWALL_TEXT
