# The D3D12.X to PC D3D12 translation layer

Scope: plan task N3 (`docs/tasks/core/N03-d3d12x-translation-layer.md` in the
plan repo, issue #32). Code: `include/blackwall/gpu/d3d12x_translate.h` and
`src/gpu/d3d12x_translate.cpp`. Evidence: `tests/test_d3d12x_translate.cpp`.

The console's graphics API is the PC one with four differences: how a device is
created, how a frame is presented, what a descriptor is, and how memory works.
This layer holds the translation for the first three. Memory belongs to the
XMem mapping (N4) and is out of scope here.

## 1. Two rules the layer is built on

**Roles, never positions.** A console method is named by what it does
(`CreateCommandQueue`, `Signal`, `PresentX`). The position it occupies in a
published table is derived at run time from the public declaration order of the
shared interfaces plus the anchor calls whose argument shapes cannot be
mistaken for a neighbour's (E2 section 3, steps M1 and M5). No slot number, byte
offset or structure size taken from a title binary appears in this layer, in its
test or in this page.

**Conclusions, not devices.** Every function here is a decision over plain
values. Nothing allocates a device, calls a driver or reads a title. That is
why the whole layer is testable on a machine with no GPU, and why the shim
stays the only place that issues D3D12 calls.

## 2. Role maps

`DeviceRole`, `QueueRole` and `DescriptorHeapRole` are ordered lists that follow
the interfaces' declaration order: `IUnknown`, then `ID3D12Object`, then each
numbered interface appending its members. The console's own methods are an
extension layer at the end of the list. The list order is the baseline
hypothesis of E2, not a measurement.

`ResolveDeviceRoles` and `ResolveQueueRoles` take the anchors a live probe
confirmed and place every role:

| Situation | What the map does |
|---|---|
| All anchors agree with the baseline distance between them | Every role gets a position; roles past the last anchor are marked unconfirmed |
| Two anchors disagree with the baseline distance | The findings name the two roles and both counts; the roles between them stay unresolved, because a console table that inserts a method inside a shared layer can only be settled by an anchor inside that layer |
| An anchor is reported for a role whose call shape is ambiguous | The anchor is refused, with a finding |
| The same anchor is reported twice | The second report is refused, with a finding |
| No anchor at all | Nothing is placed; every role is unresolved |
| The first anchor answers before the baseline leaves room for it | That anchor is placed; the roles in front of it are unresolved and nothing is derived from a negative offset |

Findings name roles and counts and never print a position, so a log line or an
issue comment can be pasted without carrying a value measured from a title.

The trailing segment is the honest weak spot: the roles after the last anchor
rest on the last confirmed offset. The map says so
(`trailing_segment_unconfirmed`), and each role is confirmed the first time it
is called, because the proxy knows which role it was reached as.

## 3. Device creation

| Console request (role) | Host decision |
|---|---|
| Debug flag in the process debug flags | The debug layer is enabled; the instrumented flag has no host equivalent and produces a note |
| The title asked for the software adapter | The software adapter is preferred for the device |
| The title did not | A hardware adapter is chosen first, and the software adapter stays as the last resort: a host without a usable adapter still has to boot |
| Feature level | `12_0`, then `11_0`. `12_1` is not requested: asking for it on a host without it fails the whole creation instead of the feature |
| Queue ring size, graphics and compute scratch sizes | Recorded and never applied. The host owns its ring and its scratch memory, and inventing an equivalent would put a console number into a host allocation |
| SDK version | Names which role baseline applies; zero means the unversioned baseline, and that is a note |

### The host runtime is named, not assumed

`src/gpu/d3d12_core_probe.cpp` fills `D3D12CoreCapabilities` when the backend
creates its device: the full path of the loaded `D3D12Core.dll`, the four parts
of its file version, whether the runner's own image announces an Agility SDK
runtime (`D3D12SDKVersion`/`D3D12SDKPath`, read back from the executable's
exports) and the device's answers to the four queries a Gen9 feature set needs -
`D3D12_FEATURE_SHADER_MODEL` (walked from 6.9 down, because the query answers
`E_INVALIDARG` for a level the device does not have), `RESOURCE_BINDING_TIER`,
`RAYTRACING_TIER` and `D3D12_FEATURE_D3D12_OPTIONS1`'s wave lanes.
`FormatD3D12CoreReport` prints it as one block at startup, and
`MissingD3D12Capabilities` names every miss with the required value and the one
found (SM 6.6, binding tier 3, DXR 1.1, a 32-lane wave) instead of the run
discovering them at the first call that needs one. `D3D12AdapterInfo` carries the
same shader model, binding tier and wave lanes, and
`LastProbedD3D12Capabilities()` hands the block to a shim or a test without
creating a second device.

An Agility SDK runtime is announced with `-DBLACKWALL_AGILITY_SDK_DIR=<dir>`
(pointing at a directory holding `D3D12Core.dll`), which compiles the two exports
into the runner (`src/gpu/d3d12_agility_exports.cpp`, version from
`-DBLACKWALL_AGILITY_SDK_VERSION`) and copies the runtime to `D3D12/` beside the
executable, the directory the exported path names. Without a directory nothing is
exported, the inbox runtime is used, and the report states "not announced" rather
than leaving the fallback implicit. `test_d3d12_core_probe` drives the naming,
every missing-capability reason, the formatted block and a live WARP probe.

## 4. Command queue

| Console call | Translation |
|---|---|
| `ExecuteCommandLists(count, lists)` | Forwarded unchanged |
| The console submission variant with words after the count and the array | Count and array are forwarded; the extra words are logged and not acted on, until a log shows the title depending on them (E3 section 4.2) |
| `Signal(fence, value)` | Forwarded; the fence identity and the value are the title's and are never renumbered |
| `SignalX(fence, value, flush)` | The documented signal, with the flush word carried, logged and not acted on: the host runtime does its own visibility work at submission |
| `Wait(fence, value)` | Forwarded, same identity and value |
| A signal or wait naming a fence the runner never handed out | Forwarded, and reported: dropping it would turn a shim defect into a stall |
| A submission with no lists | Dropped, with a diagnostic |

## 5. PresentX

The plane parameter block is read by role: the frame token, the resource count,
the resource array and, when the title sets one, the source rectangle. The
runner's swap chain is its own, flip model, and the presented resource is an
ordinary committed resource whose "present" state is bookkeeping (E3 section
6.2).

| Situation | Plan |
|---|---|
| No planes | `Release`: nothing is queued, and that is the teardown call, not an error |
| A plane with no resources | `Release` |
| Planes named without plane parameters | `Deferred`, with a diagnostic |
| The runner has no swap chain yet | `Deferred`: the frame is dropped and the loop keeps running |
| The presented resource is not in the present state | A transition is inserted around the copy, with a diagnostic |
| Same format, same size, no source rectangle | `Blit`: one copy, no shader |
| Different size or format, or a source rectangle | `BlitRegion`: the copy takes the source rectangle |
| An empty source rectangle | Treated as no rectangle, with a diagnostic |
| A swap chain that is not the flip model | A diagnostic; the copy is still valid |

The copy rides on the queue that presented, so it is ordered after that queue's
submissions. The present interval is one, which is the runner's approximation of
scanout.

## 6. Descriptors

The three strategies of the V3 proof of concept are selectable by name.
Selection follows V3's finding:

- Bind-time translation (strategy 2) is the base whenever the requested strategy
  cannot hold: address-space identity is not mapped yet, or the title writes
  descriptor memory directly and a mirror would never see it.
- VA identity (strategy 3) is used only when the title's address really is a
  host address. A handle still has to be resolved to its heap before a table
  bind.
- A host heap with a mirror (strategy 1) is used when the title does not write
  descriptor memory itself; the mirror is refreshed before every bind.

Heap plans follow E4 section 3: CBV, SRV and UAV share one view heap and one
increment, samplers live in a separate heap, and render target and depth views
are consumed by CPU handle, so they are never shader visible. The increment is
always queried from the device per heap type; this layer carries no descriptor
size.

Handle resolution covers the three documented cases: a known heap object (the
index is arithmetic on the measured console increment), a table the title built
by hand in its own memory, and an address the runner cannot account for, which
is a diagnostic and not a crash. An address inside a heap but off a descriptor
boundary is also a diagnostic: the translation does not round it to a guess.

Constant buffer views are rebuilt under the rules of E4 section 6.4: the title's
address never reaches the host, the size is clamped to the resource and rounded
down to the placement alignment, and a misaligned address is refused instead of
being left to the driver. A `LoudOnce` latch keeps a per-draw flood from hiding
the first sign of a translation gap.

## 7. Shaders

V1's output contract is a DXBC container whose `DXIL` part holds the program,
which is exactly what a `D3D12_SHADER_BYTECODE` carries. The integration
validates and forwards:

| Check | Reason |
|---|---|
| The blob is a DXBC container | The host accepts a container, not a program header |
| The container has a `DXIL` part | A container without one is not a translated program, and the diagnostic names the parts it did find |
| Raw LLVM bitcode is refused | A translator that skips the wrapper produces a blob the host cannot load, and that failure is easier to read here |
| The entry point is a plain name | Empty, whitespace-bearing or over-long entry names fail at pipeline creation |
| The DXIL version is present | A version of zero is a translator defect |
| Bindings split into a view group and a sampler group | The PC API takes at most one of each (E4 section 3.2) |

The container is then forwarded byte for byte. The layer does not rewrite the
program, and the host's own validation stays the authority.

## 8. What is wired, what is only tested, and the switch

Everything below the shim is a decision over plain values, so none of it runs
unless `src/shims/d3d12_xs_shim.cpp` calls it. Only three call sites do, and
each is guarded by `BLACKWALL_D3D12X_TRANSLATE`, which is **off** unless a run
sets it to `1`. With the switch off the shim computes exactly what it computed
before this layer existed, which is what makes the change class B.

Behind the switch in `src/shims/d3d12_xs_shim.cpp`:

- device creation (`D3D12XboxCreateDevice`): the debug layer and the adapter
  preference come from the translation, and the console sizes are recorded;
- submission (`ExecuteCommandLists`): the console extra word is read by role
  and the translated submission is logged; the count and array forwarded are
  the same ones the unswitched path forwards;
- present (`PresentX`): the plane block is read by role instead of by raw word
  offsets, and the plan's diagnostics are logged when tracing is on. The copy
  itself is still the code that already ran, so the plan is consumed for its
diagnostics only.

Tested but not wired at all, because each needs a call site this layer does not
own:

- the fence registry (needs one lock-free identity table on the device's fence
  creation path, which is a hot path and its own review);
- the bindless tables (they are the root-signature remapping work, C2 in the
  readiness tracker). The console descriptor decoders this bullet used to name
  are now wired: `D3D12XboxWriteConsoleDescriptor` and
  `D3D12XboxWriteConsoleSampler` read the console's raw descriptor and write the
  host's view or sampler into a live heap (C1);
- the shader integration (needs the shim's pipeline creation to take the
  translator's container; V1 landed in plan PR 39, so what is missing is the
  wiring, not the translator).

## 9. What this change does not prove

- No host run, with or without the switch: no D3D12 device was created here, so
  the copy strategy, the present interval and the per-driver symptoms of a bad
  descriptor are unmeasured. The switch has never been turned on against a
  title, so its on-path is unproven as well as unreviewed by a driver.
- No A/B measurement. This layer is deliberately class B instead: the switch is
  off, so a run of `main` and a run of this branch with the switch off take the
  same path. The measurement against a control from `main` is owed by the
  change that first turns the switch on.
- V1 landed on 2026-12-05 (plan PR 39, issue #26), so a translator now fills
  the container this layer expects. What is added here is the integration side:
  what a pipeline accepts, and the failures a translator defect produces before
  the host sees the blob.
- The checks have not been run against the output of plan PR 39. Every container
  they saw was built by this repository's own helper in
  `tests/test_d3d12x_translate.cpp`, so what is proven is that a well-formed
  container of the expected shape is accepted and that malformed blobs are
  refused. Whether a real translation from V1 passes the same checks is
  unmeasured. Nothing yet feeds the shim's pipeline creation from the
  translator's output, which is the follow-up wiring tracked on plan issue #32.
- The mirror strategy assumes a refresh before every bind. Observing the title's
  own writes to descriptor memory is E4 open question 5 and is not solved here.
- No real console table was mapped. The resolution rules are exercised against
  synthetic anchor sets, including one that disagrees with the baseline.

## 10. Running the evidence

```
ctest --test-dir build -R test_d3d12x_translate --output-on-failure
```

The test needs no GPU and no host adapter: every case is a call into the
decisions described above.