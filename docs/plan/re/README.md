# Reverse engineering findings

One file per finding, named `<slug>.md`. Every finding carries an evidence
level:

| Level | Meaning |
|---|---|
| **A** | Proven: reproduced, with the exact inputs and outputs recorded |
| **B** | Consistent evidence: several independent observations agree |
| **C** | Single observation: noted, not trusted yet |

A finding without a level is a rumour. Nothing in here goes into a commit
of any other repo: no game data, no offsets from a private build, no
captures.

These six findings are the plan repository's own reverse-engineering record,
carried over when that repository was folded into the core repo (issue `#357`).
The plan repository also held three reference readings of third-party public
code. Those were not carried over: the rule in
[`CONTRIBUTING.md`](../../../CONTRIBUTING.md) section 4 is that reference
material is named in notes kept outside this tree. They remain in the archived
plan repository and its history.

## Index

| Finding | Level | File |
|---|---|---|
| D3D12.X device object: vtable mapping method and role map | C | [d3d12-device-vtable.md](d3d12-device-vtable.md) |
| Command queues and PresentX (E3) | B | [queues-presentx.md](queues-presentx.md) |
| Descriptors and resource heaps: console address model vs PC handle model, and the CBV failure | B | [descriptors-heaps.md](descriptors-heaps.md) |
| XMem and console physical memory | C | [xmem-memoria-fisica.md](xmem-memoria-fisica.md) |
| RDNA2 shader containers and a path to DXIL | C | [shaders-rdna2-dxil.md](shaders-rdna2-dxil.md) |
