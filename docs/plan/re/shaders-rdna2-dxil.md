# Xbox Series X|S RDNA2 shader containers and a path to DXIL

| | |
|---|---|
| Task | E6 - RDNA2 to DXIL shader translator |
| Status | Study, stage 1 |
| Evidence level | **C** (overall) - see section 11 |
| Scope | Container format, load path, translation options |
| Out of scope | Implementing the translator, downloading or distributing shaders |
| Data | Public sources only; no game data examined or included |

## 1. Question

A PC driver accepts DXIL. An Xbox Series X|S title supplies shaders compiled for
the console GPU. This report answers three questions:

1. What is in an Xbox Series X|S shader container?
2. How does a title load and use that container?
3. What are the realistic ways to turn the console program into DXIL, and what
   does each one cost?

The report is a study, not a translator design. It records what is public, what
is inferred, and what is still unknown, so that a later proof of concept starts
from measured facts instead of assumptions.

## 2. Method and limits

The study used public, documented material only:

- Microsoft's DXIL specification, the LLVM DirectX container documentation, the
  public D3D12 and Xbox D3D12 reference pages, and the DXIL validator notes.
- AMD's public RDNA2 instruction-set reference.
- Public third-party format descriptions and open-source implementations. The
  most detailed are the XSEmu/XCL project and the PercyStar project. They are
  used as descriptions of the format, not as code to copy; their licences are
  discussed in section 9.

The study did **not**:

- open, download, decrypt or inspect a game, a shader archive or a shader;
- run the title or a console;
- implement or measure a translator.

Two consequences follow. First, every offset and field below is quoted from a
public source, not measured here. Second, the official Xbox GDK shader-compiler
documentation is access-restricted, so the compilation flow is reconstructed
from the container's contents and from public API documentation, not from the
compiler's manual.

## 3. Background

### 3.1 The console GPU

Xbox Series X has a custom RDNA2 GPU with 52 compute units at 1.825 GHz and
12 TFLOPS; Xbox Series S is a smaller configuration of the same generation.
The GPU supports hardware ray tracing, variable-rate shading and mesh shaders.
Microsoft documents the console as "Custom RDNA 2" and exposes a D3D12-family
API, usually called D3D12.X in public discussion.

The exact LLVM target name for the console GPU is not public. Some public
projects use the `gfx1013` tables, others use the retail `gfx10.3` tables.
`gfx1013` is a GFX10.1 (RDNA 1) target, not another name for `gfx10.3`
(RDNA 2), so either table is an approximation: the console code combines
RDNA2-class instructions with gfx10.1-era opcodes that the retail RDNA2
reference no longer lists. A decoder should therefore be built from the AMD
RDNA2 reference plus the console-only opcodes reported by public analyses, not
from one LLVM target name.

### 3.2 DXIL and DXBC

DXIL is Microsoft's shader intermediate language for Direct3D 12. It is based
on LLVM 3.7 bitcode with DirectX-specific metadata and intrinsics. A DXIL shader
is delivered inside a DXBC-style container: a header, a digest, and a list of
named parts such as `DXIL`, `ISG1`, `OSG1`, `PSG1`, `PSV0`, `SFI0`, `HASH`,
`RTS0` and `STAT`. The DXIL validator checks that the module obeys the shader
model; the external validator also writes a hash into the container, and the
Direct3D runtime recomputes and compares that hash when the shader is loaded,
unless the experimental-shader-models feature is enabled. The hash is an
integrity check, not a cryptographic signature.

DXIL is deliberately narrower than LLVM IR. Two constraints matter for this
study:

- the control-flow graph must be reducible;
- recursion is not allowed.

Both are enforced by the validator. A translator that emits DXIL must respect
them even if the console program does not.

### 3.3 Why a console container is not a PC shader

A PC DXIL container carries the bitcode that the driver will compile. The
console container described here keeps the outer DXBC shape and the DXIL
metadata, but the `DXIL` part contains a four-byte `NOBC` placeholder instead of
LLVM bitcode. The executable payload is a compressed native program for the
console GPU. A PC driver therefore has nothing it can compile, even though the
container looks familiar at the part level.

## 4. Container format

The chain reported by the public analyses is:

```text
DXBC container
├── SFI0, ISG1, OSG1, PSG1 (when needed), PSV0, HASH, PRIV
└── DXIL part
    ├── DxilProgramHeader (24 bytes: stage/SM, size, "DXIL", version,
    │                      bitcode offset, bitcode size)
    ├── XDAT at part-data +0x18
    │   ├── 0x12: 16-byte hash
    │   ├── 0x0D: XBCH v3 -> zlib -> FSSM
    │   └── 0x07: nested DxilProgramHeader (also "NOBC")
    └── "NOBC" placeholder at the header's bitcode offset
```

The following subsections describe each layer. The field tables are the common
interpretation in the public sources; where the sources disagree, the
disagreement is recorded rather than hidden.

### 4.1 Outer DXBC container

The outer container follows the public DirectX container format:

```c
struct Header {
    uint8_t  Magic[4];        // "DXBC"
    uint8_t  Digest[16];      // container hash, written by the validator
    uint16_t MajorVersion;    // 1
    uint16_t MinorVersion;    // 0
    uint32_t FileSize;
    uint32_t PartCount;
    // uint32_t PartOffsets[PartCount] follows this 32-byte header
};

struct PartHeader {
    uint8_t  Name[4];
    uint32_t Size;
};
```

The part-offset array follows the 32-byte header; it is not part of
`sizeof(Header)`.

The parts reported in console containers are the normal DXIL parts. The public
observation names `SFI0`, `ISG1`, `OSG1`, `PSV0`, `HASH`, `DXIL` and `PRIV`;
`PSG1` appears when the stage needs it.

| Part | Public meaning | Relevance here |
|---|---|---|
| `SFI0` | Shader feature flags | Tells the runtime which device features the shader needs |
| `ISG1` | Input signature (SM 5.1+) | The translator's source of VS/PS inputs |
| `OSG1` | Output signature (SM 5.1+) | The translator's source of VS/PS outputs |
| `PSG1` | Patch-constant signature (SM 6+) | Present when the stage needs it; primitive data is in `PSV0` |
| `PSV0` | Pipeline state validation | Reflection: stream/primitive topology, group size, etc. |
| `HASH` | Shader MD5 hash | Integrity and cache identity |
| `PRIV` | Compiler-private data | Opaque; at most one part, and it must be last |
| `DXIL` | The program part | Here it carries `XDAT` and a `NOBC` placeholder |

`RTS0` and `STAT` are standard parts in some DXIL containers, but they were not
reported in the console containers described here.

The part semantics are public and well documented. Their presence in a console
container is a public observation, not something this study reproduced.

### 4.2 The DXIL part is a placeholder

The `DXIL` part starts with the normal 24-byte `DxilProgramHeader`:

```c
struct DxilBitcodeHeader {
    uint32_t DxilMagic;      // "DXIL"
    uint32_t DxilVersion;
    uint32_t BitcodeOffset;  // relative to the start of this header
    uint32_t BitcodeSize;
};

struct DxilProgramHeader {
    uint32_t ProgramVersion; // (stage kind << 16) | (major << 4) | minor
    uint32_t SizeInUint32;   // size of the whole part, in dwords
    DxilBitcodeHeader BitcodeHeader;
};
```

`ProgramVersion` still names the API stage and shader model. The public
analyses report SM 6.6 in the containers they examined. The stage kind is the
usual DXIL enum: pixel, vertex, geometry, hull, domain, compute, library, the
ray-tracing stages, mesh and amplification.

In a normal container, `BitcodeOffset` is 16 and the bitcode begins immediately
after the bitcode header. In the console container, `XDAT` begins at part-data
`+0x18`, which is exactly where the bitcode would normally begin, and the
header's `BitcodeOffset` points past `XDAT` to a four-byte `NOBC` placeholder.
`SizeInUint32` is the DXIL part size in dwords; the DXBC part header's `Size` is
the authoritative bound for the whole part.

The `XDAT` id `0x07` entry is a nested `DxilProgramHeader` whose own bitcode is
also `NOBC`. Its role is not public. The most economical reading is that it
describes the API-level program (the "library" view) while the `0x0D` entries
describe the hardware-stage variants; that is an inference, not a confirmed
fact.

### 4.3 XDAT: the index of native payloads

`XDAT` is a small table at the start of the DXIL part's data area:

```c
struct XdatHeader {
    uint8_t  Magic[4];       // "XDAT"
    uint32_t Count;
    uint32_t TableOffset;    // relative to the DXIL part data
};

struct XdatEntry {
    uint32_t Id;
    uint32_t Offset;         // part-data-relative; XDAT-relative in one fallback
    uint32_t Size;
};
```

The public analyses report three ids:

| Id | Payload |
|---|---|
| `0x07` | Nested `DxilProgramHeader` with a `NOBC` placeholder |
| `0x0D` | `XBCH` compressed native program (one per hardware-stage variant) |
| `0x12` | 16-byte hash |

A vertex shader that feeds a geometry shader has two `XBCH` entries: an `ES`
(export/vertex) variant and a `VS` variant. XCL's design note reports that a
geometry shader has a `GS` descriptor and a `VS` descriptor for its copy shader,
but only one native program; the copy shader is produced outside the FSSM.
XSEmu's synthetic GS fixture instead places two programs in one code region,
which conflicts with the "one program" reading. A container with a GS program
should settle this before a translator relies on either layout.

The table offset and the entry base are the two places where implementations
differ. The public description reads `TableOffset` relative to the DXIL part
data, so the table starts at part-data `+TableOffset`; XSEmu also accepts the
table immediately after the XDAT header (`XDAT + 12`) as a fallback. Entry
offsets are part-data-relative in the public description; XSEmu also accepts
offsets relative to `XDAT` as a fallback. A robust reader should try the
part-data-relative reading first, validate the table and every entry against
the part bounds, then try the XDAT-relative reading; reject the container if
neither fits.

### 4.4 XBCH: the compressed native program

`XBCH` wraps a zlib stream:

```c
struct XbchHeader {
    uint8_t  Magic[4];       // "XBCH"
    uint32_t Version;        // 3
    uint64_t PackedSize;     // compressed bytes
    uint64_t UnpackedSize;   // decompressed bytes
    uint8_t  ZlibStream[];   // at +0x18
};
```

The field width is one of the disagreements in the public sources: the detailed
format note gives `u64` for both sizes, while one implementation reads only the
low 32 bits at `+0x08` and `+0x10`. For the sizes reported in the public corpus
both readings agree, but a reader that wants to be correct on arbitrary input
should read `u64`, sanity-check the values against the part size, and treat a
mismatch as a malformed container.

The decompressed payload is an `FSSM`.

### 4.5 FSSM: the native program and its metadata

Three bases appear in this section: file-relative (the start of the
decompressed FSSM), payload-relative (file `+0x10`), and descriptor-relative
(the start of the active descriptor). The tables label the base they use; do
not mix them.

`FSSM` version `0x101` is the container for one native program plus the
metadata the driver needs to launch it:

```c
struct FssmHeader {
    uint8_t  Magic[4];       // "FSSM"
    uint32_t Version;        // 0x101
    uint64_t PayloadSize;    // everything after this 16-byte header
    // ...
};

struct StageDescriptor {
    uint64_t CodeOffset;     // +0x00, payload-relative
    uint64_t CodeSize;       // +0x08
    uint32_t Unknown10;      // +0x10, unknown/reserved
    uint32_t Flags;          // +0x14: bit 5 = wave32, otherwise wave64
    // ...
};
```

All embedded pointers are relative to the payload base at `+0x10`, not to the
start of the file. The `PayloadSize` width is disputed in the same way as the
`XBCH` sizes: PercyStar reads `u64` at `+8`, while XSEmu writes and reads `u32`.
For the sizes reported in the public corpus both readings agree; a reader should
sanity-check the value against the actual payload length. The code region ends
with `s_endpgm`; a program may contain several `s_endpgm` instructions (for
example a shared "all pixels discarded" exit in a pixel shader, or trampolines
reached through `s_setpc`). Constants can be embedded in the code as
`s_endpgm | u32 N | N dwords | s_endpgm` and addressed through `s_getpc_b64`.
A scan for `s_endpgm` cannot distinguish a real exit from a constant sentinel
or a trampoline, so it must not be used as a production fallback.

The stage-pointer table starts at file `+0x18` (payload `+0x08`); the first
eight payload bytes are not part of it and are not classified here. It has six
graphics pointer slots, two compute/mesh pointer slots, and four further slots
that remain unclassified in the public description. The offsets below are
payload-relative; add `0x10` for the file offset:

| Payload slot | File offset | Stage |
|---|---|---|
| `+0x08` | `+0x18` | LS (local/vertex shader) |
| `+0x10` | `+0x20` | HS (hull shader) |
| `+0x18` | `+0x28` | ES (export/vertex shader) |
| `+0x20` | `+0x30` | GS (geometry shader) |
| `+0x28` | `+0x38` | VS (vertex shader) |
| `+0x30` | `+0x40` | PS (pixel shader) |
| `+0x48` | `+0x58` | MS (mesh shader) |
| `+0x60` | `+0x70` | CS (compute shader) |

An empty pointer is `0xDEADBEEFDEADBEEF`. PercyStar reports one active stage
per FSSM blob in its corpus; multiple `XDAT` entries account for the native
variants. XCL's design note adds that a GS blob carries GS and VS descriptors
for one program, with the copy shader produced outside the FSSM. The stage tag
at descriptor `+0x40`, not the pointer slot, is the authoritative stage.

The wave flag is quoted at file `+0xD4` in one implementation, but the more
precise public description reads it at descriptor `+0x14`. The absolute
`+0xD4` reading happens to work when the descriptor begins at file `+0xC0`, as
in the PercyStar corpus. A reader should use the descriptor-relative form.

### 4.6 Stage descriptors and resource metadata

The active descriptor begins at file `+0xC0` (payload `+0xB0`) in the corpus
described by PercyStar; a stage-pointer value of payload `0xB0` produces that
file offset. A robust parser should follow the non-empty stage-pointer slot
(payload-relative, plus `0x10` for the file offset) rather than hardcode
`+0xC0`; that value is a corpus fact, not a constant. A 64-bit stage tag sits at
descriptor `+0x40` (file `+0x100` when the descriptor is at file `+0xC0`):

```text
0x000000C0_0002_AAHH
```

`HH` is the PAL hardware stage and `AA` is the API stage. The public analyses
name these values:

| `HH` | Hardware stage | `AA` | API stage |
|---|---|---|---|
| 0 | LS | 0 | VS |
| 1 | HS | 1 | PS |
| 2 | ES | 2 | GS |
| 3 | GS | 3 | CS |
| 4 | VS | 6 | MS |
| 5 | PS | | |
| 6 | CS | | |
| 7 | NGG (reported on mesh shaders; interpretation not confirmed) | | |

The active stage descriptor has this layout (offsets from the descriptor):

| Offset | Field |
|---|---|
| `+0x00` | `u64` program offset (payload-relative) |
| `+0x08` | `u64` program byte size |
| `+0x10` | `u32` unknown/reserved |
| `+0x14` | `u32` flags: bit 5 = wave32, otherwise wave64; other bits retained |
| `+0x18..+0x27` | unknown/reserved (16 bytes) |
| `+0x28` | `u64` root-layout table offset (payload-relative) |
| `+0x30` | `u64` used-resource table offset (payload-relative) |
| `+0x38` | `u32` root-layout entry count |
| `+0x3C` | `u32` used-resource entry count |
| `+0x40` | `u64` stage tag `0x000000C0_0002_AAHH` |
| `+0x48` | `u32` unknown/reserved |
| `+0x4C` | `u32` LDS byte size |
| `+0x50` | `u32` register word: VGPR count bits 0..9, SGPR count bits 20..27 |

The descriptor prefix is `0x54` bytes; stage-specific extension tables follow
it (section 4.7). One public note places stage tags from file `+0x100` at a
spacing of `0x88` bytes, while the corpus-backed analysis reads extension
tables that extend past descriptor `+0x88` for VS, PS and MS. The two
observations cannot both describe inline per-stage records of `0x88` bytes.
This report does not resolve the conflict: treat `0x88` as an unverified tag
spacing, do not use it to walk descriptors, and validate the descriptor and
its extension extent against the code offset. A container with two stage
records is the test that settles it.

The root-layout and used-resource tables are the bridge between the shader and
the D3D12.X root signature. The public description gives 20-byte entries:

```c
struct native_root_layout_entry { // 20 bytes
    uint32_t root_type;
    uint32_t table_offset_dwords;
    uint32_t user_sgpr_count;
    uint32_t base_register;
    uint8_t  first_user_data_dword;
    uint8_t  root_slot;
    uint16_t reserved;
};

struct native_resource_usage_entry { // 20 bytes
    uint8_t  resource_kind; // SRV=0, sampler=1, CBV=2, UAV=3
    uint8_t  root_type;
    uint16_t reserved;
    uint32_t table_offset_dwords;
    uint32_t lower_bound_register;
    uint32_t stride;
    uint8_t  descriptor_dword_count;
    uint8_t  first_user_data_dword;
    uint8_t  root_slot;
    uint8_t  reserved_tail;
};
```

The root types named in the public description are: constants `0`, direct
descriptor `1`, table `3`, immediate sampler `4`, resource heap `5`, sampler
heap `6`. Unknown enum values and reserved fields should be preserved rather
than guessed. Descriptor placement is 32 bytes even when the shader consumes
four dwords; the compiler's stride is buffer-layout context, not a replacement
for constant-member byte offsets or texture-handle indices.

The user-data mapping is stage-dependent: VS, PS and CS use the user-data
indices directly, while LS, HS, ES, GS and MS add eight system SGPRs. A compute
user-data index of 16 or more denotes argument-memory context rather than an
inline SGPR assignment. These are entry-ABI annotations; register copies and
dynamic descriptor uses still need data-flow analysis.

### 4.7 Stage extensions

The public description gives the following extension tables. They are inline
between the descriptor and the code region. Offsets here are
descriptor-end-relative: add `0x54` for the descriptor-relative offset, and add
the descriptor's file offset for the file offset. Every table must end before
the program's `CodeOffset`; a table that crosses it is malformed.

| Stage | Extension |
|---|---|
| VS | Inputs: 32 five-byte records at `+0x24`, count at `+0xC4` (usage, signature row, channel mask, fetch VGPR). Outputs: 32 six-byte records at `+0xC8`, count at `+0x188` (signature row, export parameter, fp16/packed flags). |
| PS | Inputs: 32 eight-byte records at `+0x24`, count at `+0x124` (interpolation attributes, signature rows, masks, second packed row, flat/linear/fp16 flags). `SPI_PS_INPUT_ADDR` at `+0x134`, `DB_SHADER_CONTROL` at `+0x138`. Export patch width at `+0x148`; eight 404-byte export slots at `+0x14C`, each with a code offset and ten format alternatives. |
| CS | `COMPUTE_PGM_RSRC2` at `+0x24`; group dimensions at `+0x28`, `+0x2C`, `+0x30`. |
| MS | Uses the VS output table; parameter bit 7 marks per-primitive outputs. Eight register words at `+0x18C`; at `+0x448`, `u16` group lanes, maximum vertices, maximum primitives, `u8` user-SGPR count and topology. |

Merged-stage extension layouts (for example HS+DS or GS+VS) remain unparsed in
the public description. The common descriptor and root metadata are still
available.

### 4.8 A reading order for an implementation

A parser can be built in this order, with a validation gate at each step:

1. Read the DXBC header; check the magic, version, file size and part count;
   walk the part offsets and reject overlaps or out-of-range parts.
2. Find the `DXIL` part. If its bitcode does not start with `NOBC`, treat the
   container as an ordinary DXIL container (Option D) unless the `XDAT` entries
   show a native payload as well.
3. Read `XDAT` at part-data `+0x18`; validate the table against the part
   bounds; read the `0x12`, `0x0D` and `0x07` entries.
4. For each `0x0D` entry, check `XBCH` version 3, read the `u64` sizes, locate
   the zlib stream at `+0x18`, inflate with a size limit, and check the
   decompressed length.
5. Check the `FSSM` magic and version. Follow the non-empty stage-pointer slot:
   the slot value is payload-relative, so add `0x10` for the file offset.
   Validate that the descriptor starts after the pointer table, inside the
   payload, and does not overlap another descriptor.
6. Read `CodeOffset` and `CodeSize` at descriptor `+0x00` and `+0x08` (both
   payload-relative). Require `code_offset >= descriptor + 0x54`, a non-zero
   4-byte-aligned size, and `code_offset + code_size` inside the payload. If
   the header is inconsistent, fail with a precise error; do not scan for
   `s_endpgm`.
7. Match the tag at descriptor `+0x40` (`0xC0_0002_AAHH`) and record the
   hardware and API stages. Treat the reported `0x88` tag spacing as an
   unverified public note, not as a descriptor stride.
8. Read the active descriptor's flags, root-layout table, used-resource table,
   LDS size and register counts. Validate every table against the payload and
   against the code offset.
9. Decode the program with the RDNA2 tables plus the console opcodes. Record
   every instruction that does not decode; do not silently skip it.

### 4.9 Open questions in the format

- The exact semantics of most FSSM header fields. Only the code pointer/size,
  the wave flag, the stage descriptors and the descriptor fields above are
  named in public sources.
- The role of the `0x07` nested program header.
- The GS copy shader: XCL reports one program with a copy shader produced
  outside the FSSM, while XSEmu's synthetic fixture has two programs in one
  code region.
- The full `PRIV` schema and its relationship to the root signature.
- The relationship between the `HASH` part and the `0x12` hash entry.
- The extension layouts for merged stages, and the meaning of the unclassified
  pointer slots.
- Whether the format is identical across titles and GDK versions. Public
  projects mention multiple FSSM versions and variants; this study did not
  verify a version matrix.
- The exact LLVM target name and the complete list of console-only opcodes.
- Ray-tracing containers: the public material covers graphics, compute and
  mesh programs in detail, but not the state-object/library path.

## 5. How a title loads and uses a shader

This section separates the public API path from the inference about the
console runtime. The API path is documented; the runtime's internal use of the
FSSM metadata is not.

### 5.1 Compilation flow (inferred)

The container's shape implies a two-output compiler:

1. The title's shader source is compiled offline by the Xbox shader compiler.
2. The compiler emits the native RDNA2 program for the target hardware
   stage(s), plus the DXIL-side metadata: the program header, signatures,
   `PSV0`, `SFI0` and the private root/descriptor data.
3. The native program is compressed into `XBCH` and wrapped in `FSSM`; the
   `FSSM` carries the stage descriptor, root layout and used-resource tables.
4. The `XDAT` table indexes the native payloads inside the DXIL part; the LLVM
   bitcode is replaced by the four-byte `NOBC` placeholder.
5. The resulting DXBC container is stored in the title's shader archive.

The public material does not include the compiler's manual or its command line,
so this flow is inferred from the container's contents. The important point for
Blackwall is that the native program and the DXIL-side metadata are produced
together: the metadata is a reliable description of the shader's interface even
though the executable payload is not DXIL.

### 5.2 The public D3D12.X path

The container format implies that the title compiles its shaders offline and
ships the resulting containers. At runtime it creates pipeline state objects
through the D3D12.X API:

- **Graphics, legacy description.** `D3D12_GRAPHICS_PIPELINE_STATE_DESC`
  contains `D3D12_SHADER_BYTECODE` structures for the vertex, pixel, domain,
  hull and geometry stages. The title calls
  `ID3D12Device::CreateGraphicsPipelineState`.
- **Graphics, pipeline stream.** `D3D12_PIPELINE_STATE_STREAM_DESC` carries an
  alternating stream of subobject type and subobject data. The title calls
  `ID3D12Device2::CreatePipelineState`. Mesh shaders require this form.
- **Compute.** `D3D12_COMPUTE_PIPELINE_STATE_DESC` carries the compute shader;
  the title calls `CreateComputePipelineState`.
- **Ray tracing.** `D3D12_STATE_OBJECT_DESC` describes a state object with DXIL
  libraries and hit groups; the title calls `CreateStateObject`.

The Xbox documentation for `D3D12_SHADER_BYTECODE` says the pointer may be "the
entire compiled blob as is loaded from disk". That is consistent with the title
passing the whole container, not a stripped program.

Pipeline libraries are a separate cache: `CreatePipelineLibrary` builds or
loads a cached library blob so that PSOs sharing data do not duplicate
metadata. A title may ship a library, build one on first run, or not use one.
The shader container is still the input to PSO creation.

Mesh shaders use the same pipeline-stream mechanism and a `DispatchMesh` call.
The public mesh-shader API overview shows the feature query
(`D3D12_FEATURE_D3D12_OPTIONS7`, `D3D12_MESH_SHADER_TIER_1`), the stream
description, and `ID3D12GraphicsCommandList::DispatchMesh`. On the PC path the
method is `ID3D12GraphicsCommandList6::DispatchMesh`; the Xbox overview writes
the base interface because the console API adds the method there.

### 5.3 What the container implies about the runtime

The container carries everything a driver needs to launch the native program:

- the API stage and shader model, in the DXIL program header;
- the native program, in `XBCH`/`FSSM`;
- the input/output/patch signatures, in `ISG1`/`OSG1`/`PSG1`;
- the pipeline-state validation data, in `PSV0`;
- the feature flags, in `SFI0`;
- the root-layout and used-resource tables, in the active FSSM descriptor;
- the LDS size and register counts, in the same descriptor;
- the stage-specific input, output, interpolation and export tables, in the
  descriptor extensions.

The most economical reading is that the console runtime or driver parses the
container, selects the FSSM program for the active stage, and uses the
root-layout and used-resource tables to place root arguments in the shader's
user SGPRs and descriptor tables. The DXIL part is not executed; it keeps the
container self-describing for tools and for the API's reflection queries.

That reading explains why the container still has `ISG1`, `OSG1`, `PSV0` and
`SFI0`: the runtime and tools need the same metadata a PC DXIL container would
provide, even though the executable payload is native code. It also explains
why the `NOBC` placeholder is exactly four bytes: it preserves the part shape
without carrying a bitcode module.

This is an inference. The division of labour between the runtime and the
driver, and the exact point at which the FSSM is parsed, are not public.

### 5.4 What is not known

- Whether the title uses pipeline libraries, and whether the shader containers
  are preloaded, memory-mapped or loaded on demand.
- The title's shader archive format and cache key. These are title-specific and
  outside this study.
- Whether the root signature comes from the container's `PRIV`/`RTS0` data, the
  title's explicit root signature, or both.
- How the runtime handles a container whose native program does not match the
  current GPU revision.
- The ray-tracing path: state objects, libraries, shader binding tables and the
  console native equivalent are not covered by the public format descriptions.

## 6. Translation to DXIL

### 6.1 Requirements

A translator that is useful to Blackwall must:

1. accept a container and produce a valid DXIL container for the same API stage;
2. preserve the shader's observable behaviour: outputs, resource reads, UAV
   writes, atomics, derivatives, interpolation and discard;
3. produce a shader the PC driver can compile and run, on both AMD and NVIDIA
   GPUs, without vendor-specific code;
4. be incremental: a shader that cannot be translated must fail with a precise
   reason, not produce a wrong image;
5. be cacheable: the output is a pure function of the input container and the
   translator version.

The core stays GPU-agnostic because the output is DXIL, not because the input
is vendor-neutral. The RDNA2 decoder is necessarily input-specific; the
backend is not.

### 6.2 What must be preserved

The hard part is not instruction selection. It is the execution model:

- **Uniform versus per-lane state.** SGPRs, VCC, EXEC, M0 and SCC are
  wave-uniform state (the masks hold the same value for every lane); VGPRs are
  per-lane. A translation that treats everything as per-lane is correct but
  slow; one that treats a divergent value as uniform is wrong.
- **EXEC masks.** Vector writes are masked by the lane's EXEC bit. HLSL has no
  EXEC register; the translator must model the mask explicitly and use wave
  intrinsics where the program observes it.
- **Wave size.** The FSSM flag says wave32 or wave64. DXIL's `WaveSize`
  attribute is only available on compute shaders in SM 6.6; it cannot be used
  on vertex, pixel, geometry, hull, domain, mesh or amplification shaders,
  where the driver chooses the wave size. A wave64 program translated to HLSL
  may run on a 32-lane NVIDIA wave.
- **Control flow.** Console branches are scalar, so the whole wave follows the
  same path. DXIL requires a reducible CFG. A dispatcher loop over basic blocks
  with a uniform program counter is the exact fallback; structured output is
  the fast path.
- **Memory and barriers.** LDS, scratch, `s_waitcnt`, `s_barrier` and the
  descriptor-based resource model must be mapped to groupshared memory,
  barriers and root-signature resources.
- **Floating-point semantics.** `v_mul_legacy_f32` has DX9 semantics (`0 * x =
  0`). The console keeps gfx10.1-era forms such as `v_mac_f32`, `v_madmk_f32`
  and `v_madak_f32`, which the RDNA2 reference's removed-instruction list
  replaces with FMA forms; other MAD forms, including `v_mad_f32`, must be
  checked against the exact ISA revision the console implements. Denormal and
  precision modes matter too. The translator must not let the HLSL compiler
  contract or reassociate these operations silently.
- **Signatures and interpolation.** Pixel-shader inputs carry interpolation
  modes, centroid/sample flags and packed fp16 values. Exports carry MRT
  formats and patch alternatives. These must be reconstructed from the
  container's signature and extension tables, not guessed from register
  numbers.

### 6.3 Option A: RDNA2 -> typed IR -> HLSL -> DXC -> DXIL

This is the lowest-risk path and the recommended first proof of concept.

```text
container -> XDAT/XBCH/FSSM -> RDNA2 decoder -> CFG
          -> typed SSA IR (per-lane values, uniform values, masks, memory)
          -> HLSL (wave intrinsics, groupshared, typed resources, signatures)
          -> DXC -> DXIL container -> dxil.dll (validate + hash) -> PSO
```

Why it is attractive:

- DXC owns the hardest output-side problems: signature packing, PSV0/SFI0
  generation, resource metadata, validator rules and the container hash.
- HLSL is debuggable. A wrong shader can be read, compared and reduced.
- The translator can grow instruction by instruction; unsupported instructions
  fail at translation time, not at runtime.
- The output is ordinary DXIL, so the PC driver path is the well-trodden one.

Costs and limits:

- HLSL is not a perfect target for EXEC-masked code. Some programs need a
  dispatcher loop and per-lane predicates; the result is correct but slower.
- Irreducible control flow must be lowered before DXC sees it.
- DXC may contract or reassociate floating-point operations; the translator
  needs explicit flags and, where necessary, bit-level emulation.
- Very large shaders can produce very large HLSL; compile time and DXIL size
  need measurement.
- Wave-size assumptions must be made explicit and tested on both 32-lane and
  64-lane hardware.

### 6.4 Option B: RDNA2 -> SPIR-V -> HLSL -> DXIL

SPIR-V is a typed, validated IR with mature tooling. The path would decode
RDNA2 into SPIR-V, validate and optimise it, then use SPIRV-Cross to emit HLSL
and DXC to produce DXIL.

Why it is attractive:

- SPIR-V has a formal validator and a well-understood memory/execution model.
- Public RDNA2-to-SPIR-V work (for example AnyPS5, a PS5 RDNA2 recompiler)
  provides reference semantics for many instructions.
- Optimisation passes can run before the HLSL emission.

Costs and limits:

- The console execution model (EXEC, wave64, scalar registers, the descriptor
  ABI) does not map one-to-one onto SPIR-V. The hard semantic work is the same;
  it is moved, not removed.
- SPIRV-Cross's HLSL output is a second translation. It can lose precision,
  produce awkward code, or depend on SPIR-V extensions that DXC's HLSL path
  does not express.
- Two intermediate formats mean two sets of bugs and two version dependencies.
- The licensing of the reference projects must be checked before any code is
  ported; see section 9.

This is a reasonable research fallback if Option A's HLSL emission becomes the
bottleneck, but it is not the shortest path to a first correct shader.

### 6.5 Option C: RDNA2 -> DXIL directly

The translator would emit LLVM 3.7 bitcode with DXIL metadata and intrinsics,
assemble the DXBC container's parts, and run the external validator to write
the hash.

Why it is attractive:

- No HLSL round-trip; the translator controls the final code shape.
- Potentially better code for pathological programs.
- No dependence on DXC's HLSL front end.

Costs and limits:

- The translator must reproduce DXC's signature packing, `PSV0`, `SFI0`,
  resource metadata, type annotations and entry-point metadata. These are
  substantial and version-sensitive.
- LLVM 3.7 bitcode is old; the writer and the metadata schema must match the
  validator's expectations exactly.
- Debugging invalid DXIL is much harder than debugging HLSL.
- The validator is the gatekeeper; a small metadata mistake rejects the whole
  shader.
- The external validator (`dxil.dll`) is still needed to validate the module;
  the container hash can be computed with the algorithm Microsoft announced it
  would open-source (reference 5), but that is another implementation to
  maintain, and the release must be confirmed in the current DXC tree.

This is the highest-risk option. It should not be the first PoC. It may become
attractive later for specific hot shaders if Option A's output is measurably
worse.

### 6.6 Option D: re-sign an existing DXIL part

Some containers may carry a real DXIL module instead of `NOBC`. For those, the
fast path is:

1. parse the container and keep the `DXIL` part;
2. drop the Xbox-only payloads (`XDAT`, `XBCH`, `FSSM`) and any private parts
   the PC runtime does not understand;
3. rewrite `DxilProgramHeader.SizeInUint32`, `BitcodeOffset` and
   `BitcodeSize`, then rebuild the DXBC part table and container size;
4. run the external validator to write the hash;
5. create the PSO.

This is not a translator, but it is the correct first branch in any container
classifier. It is also the cheapest possible win for titles that ship DXIL.
The console containers described in this report do not take this path, because
their bitcode is `NOBC`.

### 6.7 Comparison and recommendation

| Option | Correctness risk | Effort | Debuggability | Recommended use |
|---|---|---|---|---|
| A: IR -> HLSL -> DXC | Medium | Medium | High | First PoC; default path |
| B: IR -> SPIR-V -> HLSL | Medium-high | High | Medium | Research fallback |
| C: IR -> DXIL directly | High | Very high | Low | Later, for measured hot spots |
| D: re-sign existing DXIL | Low | Low | High | First branch in the classifier |

Recommendation: build the container reader and the RDNA2 decoder first, then a
typed IR, then Option A. Keep Option D as a per-container fast path. Do not
start with Option C. Treat Option B as a fallback if the HLSL emission proves
to be the limiting factor.

### 6.8 Semantic mapping sketch

The following table is a design sketch, not a verified mapping. It shows the
kind of decisions the IR and the HLSL emitter must make.

| Console concept | DXIL/HLSL target | Note |
|---|---|---|
| SGPR (uniform scalar) | uniform variable / scalar expression | Must be uniform across the wave |
| VGPR (per-lane) | per-thread variable | Arrays and structs need careful indexing |
| EXEC mask | per-lane predicate + `WaveActiveBallot` | Writes are masked; control flow may diverge |
| VCC | ballot/carry mask | Usually a predicate or a ballot result |
| SCC | scalar condition | Uniform branch condition |
| `v_readlane`, DPP | `WaveReadLaneAt`, wave intrinsics | Dynamic or mask-based cross-lane reads |
| `ds_swizzle` | fixed-pattern LDS permutation or compatible `WaveReadLaneAt` masks | `ds_swizzle` uses a compile-time mask; `WaveReadLaneAt` takes a dynamic index, so only compatible masks map directly |
| `v_cmp` + ballot | `WaveActiveBallot` | Lane masks |
| LDS / `ds_*` | `groupshared` memory / atomics | Size and barrier limits |
| `buffer_load/store` | typed or structured buffer | Descriptor mapping |
| `tbuffer_*` | typed buffer | Format conversion |
| `image_*` | `Texture2D`/`Texture3D`/sampler | Derivatives and sampling modes |
| `exp pos/param/mrt` | `SV_Position` / `SV_Target` outputs | Signature and MRT mapping |
| `v_interp_*` | pixel-shader input semantics | Interpolation mode from the PS extension table |
| `s_sendmsg` GS_ALLOC_REQ | mesh shader `SetMeshOutputCounts` | Mesh/NGG path |
| `s_barrier` | `GroupMemoryBarrierWithGroupSync` | Workgroup synchronization |
| `s_endpgm` | `return` | Multiple exits are allowed |
| `s_swappc_b64` fetch shader | vertex input signature | The fetch shader is a separate program |
| `s_getpc_b64` constants | literal constants / cbuffer | Embedded constants |
| `s_setpc_b64` trampoline | dispatcher loop / switch | Preserve the target mapping |

## 7. Risks

| Risk | Why it matters | Mitigation |
|---|---|---|
| Wave-size mismatch | Console wave32/64; PC VS/PS wave size is driver-chosen | Emit wave-size-independent code; use `WaveSize` only where legal; test on 32-lane and 64-lane hardware |
| EXEC/divergence | HLSL has no EXEC register | Model masks explicitly; use ballots and per-lane predicates; validate against the console result |
| Irreducible CFG | DXIL validator rejects irreducible control flow | Dispatcher loop with a uniform program counter; CFG restructuring; validator in the loop |
| FP semantics | Legacy multiply, non-fused MAD, denormals, contraction | Explicit precision flags; emulate legacy operations; compare bit patterns |
| LDS size and barriers | Console LDS can exceed the D3D12 groupshared limit | Check the limit; split workgroups; UAV fallback |
| Resource model | V#/T#/S# descriptors versus root signatures and heaps | Map the FSSM root layout to a host root signature; bindless SM 6.6 with a fixed-table fallback |
| Signatures and interpolation | PS inputs, fp16 packing, MRT formats | Reconstruct from `ISG1`/`OSG1`/`PSG1` and the stage extensions; test each mode |
| Geometry, tessellation and mesh | NGG, GS copy shaders, HS/DS, mesh pipelines | Stage-specific lowering; mesh shader path; compute prepass fallback |
| Ray tracing | State objects, libraries, shader binding tables | Separate workstream; DXIL libraries; not in the first PoC |
| Shader model support | Not every PC GPU/driver supports SM 6.6 features | Target an SM 6.0/6.5 baseline; feature-gate 6.6 |
| Performance | Translated code may be slower; DXC compile time | Cache by input hash and translator version; measure; optimise hot shaders |
| Legal and licensing | Public references may be GPL, GPL-incompatible or taken down | No code copying without a licence review; use specs and clean-room descriptions |

## 8. Verification plan

The translator should be verified in stages, with a pass/fail gate at each one.
The plan below is deliberately independent of any particular title. V0-V2 are
reader and decoder gates; V3-V5 belong to the stage-2 PoC and are listed for
completeness. All of it is future work: it requires separate authorization and
lawful access to containers, the containers stay outside this repository, and
only synthetic fixtures and aggregate results go in the repo.

### V0 - Container reader

- Parse a lawfully obtained container; re-emit the parts that are preserved.
- Check every offset, size and count against the part bounds.
- Reject malformed inputs with a precise error, not a panic.
- Pass criterion: no out-of-bounds read, panic or infinite loop on a fuzzed and
  truncated corpus; every parsed field matches an explicit expected value in a
  hand-checked fixture or an independent implementation, not merely the
  reader's own format description.

### V1 - Decoder coverage

- Decode every dword of each program's declared code range, treating embedded
  literal blocks as data per the ISA.
- Compare mnemonics and instruction lengths with LLVM's AMDGPU disassembler
  where the target overlaps; record and explain every mismatch.
- Pass criterion: every dword is covered by a decoded instruction or a declared
  data block, or is reported as a named unknown; no silent skips.

### V2 - Instruction semantics

- Run translated instruction sequences in a compute-kernel harness on a PC GPU.
- Compare against a CPU model or a recorded console result.
- Use bit-exact comparison for integer operations and a defined tolerance for
  floating point; test legacy multiply, FMA, denormals, masks and cross-lane
  reads explicitly.
- Pass criterion: the agreed test set passes on at least one AMD and one NVIDIA
  GPU.

### V3 - Shader-level correctness

- Translate simple vertex and pixel shaders first (a blit, a textured quad, a
  constant-colour triangle).
- Compile with DXC, validate and sign, create a PSO, render, and compare the
  image with a reference.
- Pass criterion: pixel-exact or within a stated tolerance; no validation
  errors; no driver warnings.

### V4 - Corpus coverage

- Translate a representative corpus; record the percentage that translate,
  validate, compile and render correctly.
- Record compile time, DXIL size and runtime cost.
- Pass criterion: a stated coverage and correctness threshold, agreed before
  the run.

### V5 - End-to-end title frame

- Only after V0-V4: run a title's frame with translated shaders and compare
  against a reference.
- This is outside the stage-1 study and outside the first PoC.

## 9. Data handling and licensing

**Data.** This report contains no game data, no shader bytes, no captures and
no offsets from a private build. The offsets above are quoted from public
format descriptions. Any future verification must keep test containers outside
the repository and record only aggregate results in the repo.

**Licensing.** The repository is GPL-3.0-or-later, and the rules in `AGENTS.md`
record XSEmu, XCL and the VIctory forks as GPL-3.0. A public XCL design note
says XCL is GPL-2.0-only; that is incompatible with GPL-3.0-or-later. The
licence of the exact commit used must therefore be checked before any code is
ported. This report copies no code. Public projects that have been taken down
(for example after a DMCA notice) must not be used as a source of code; their
published format descriptions can still inform a clean-room implementation,
but the legal risk should be reviewed before relying on them.

**Clean-room.** The safe pattern is: read the public specification and the
public format descriptions, write the implementation from the specification,
and keep the test data and the derived code separate. A code review should
confirm that no game data and no copied source entered the repository.

## 10. References

1. Microsoft, *DirectX Intermediate Language (DXIL)*, `docs/DXIL.rst`,
   DirectXShaderCompiler.
   <https://github.com/microsoft/DirectXShaderCompiler/blob/main/docs/DXIL.rst>
2. LLVM, *DirectX Container*.
   <https://llvm.org/docs/DirectX/DXContainer.html>
3. Microsoft, *D3D12_SHADER_BYTECODE* (Windows).
   <https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_shader_bytecode>
4. Microsoft, *ID3D12Device::CreateGraphicsPipelineState* (Windows).
   <https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-creategraphicspipelinestate>
5. Microsoft, *Open Sourcing DXIL Validator Hash*, DirectX Developer Blog,
   2024-07-10.
   <https://devblogs.microsoft.com/directx/open-sourcing-dxil-validator-hash/>
6. Microsoft, *D3D12_SHADER_BYTECODE* (Xbox).
   <https://docs.xbox.com/reference/graphics/d3d12/structs/d3d12_shader_bytecode_public.md>
7. Microsoft, *CreateGraphicsPipelineState* (Xbox).
   <https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12device/methods/id3d12device_creategraphicspipelinestate_public.md>
8. Microsoft, *D3D12_PIPELINE_STATE_STREAM_DESC* (Xbox).
   <https://docs.xbox.com/reference/graphics/d3d12/structs/d3d12_pipeline_state_stream_desc_public.md>
9. Microsoft, *CreatePipelineLibrary* (Xbox).
   <https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12device1/methods/id3d12device1_createpipelinelibrary_public.md>
10. Microsoft, *Mesh Shader pipeline API overview* (Xbox).
    <https://docs.xbox.com/build/core-features/graphics/newfeatures/ms/ms-api-design.md>
11. Microsoft, *D3D12_STATE_OBJECT_DESC* (Xbox).
    <https://docs.xbox.com/reference/graphics/d3d12/structs/d3d12_state_object_desc_public.md>
12. AMD, *RDNA2 Shader Instruction Set Architecture Reference Guide*.
    <https://gpuopen.com/download/rdna2-shader-instruction-set-architecture.pdf>
13. Xbox, *Xbox Series X: tech specs*, 2020-03-16.
    <https://news.xbox.com/en-us/2020/03/16/xbox-series-x-tech/>
14. XSEmu/XCL, `crates/xcl/src/gpu/xbox.rs`, commit `987651c`.
    <https://github.com/zortos293/XSEmu/blob/987651c/crates/xcl/src/gpu/xbox.rs>
15. XSEmu/XCL, `docs/specs/2026-11-20-xcl-design.md`, commit `987651c`.
    <https://github.com/zortos293/XSEmu/blob/987651c/docs/specs/2026-11-20-xcl-design.md>
16. PercyStar, `docs/FSSM.md`, commit `39b6085`.
    <https://github.com/rpatty-dev/PercyStar/blob/39b6085fdc65e2e3a9007765ca9ade17196bb268/docs/FSSM.md>
17. XSEmu/XCL, `crates/xcl/src/gpu/recomp/mod.rs` (RDNA2-to-HLSL recompiler
    notes), commit `987651c`.
    <https://github.com/zortos293/XSEmu/blob/987651c/crates/xcl/src/gpu/recomp/mod.rs>
18. XSEmu/XCL, `docs/wave64-on-wave32.md` and `docs/mesh-shaders.md` (design
    notes), commit `987651c`.
    <https://github.com/zortos293/XSEmu/blob/987651c/docs/wave64-on-wave32.md>
    <https://github.com/zortos293/XSEmu/blob/987651c/docs/mesh-shaders.md>
19. AnyPS5, RDNA2-to-SPIR-V recompiler (GPL-2.0).
    <https://github.com/boykopovar/AnyPS5>

## 11. Evidence level

**Overall: C.**

The container chain is reported consistently by two public projects, but this
study did not examine a container, and the two projects may share a common
origin. The DXIL and RDNA2 sections rest on primary vendor specifications, but
those specifications are evidence about the formats, not about the title's
actual containers. The load-path section is an inference from public API
documentation. No translator was implemented or measured.

The levels follow `docs/plan/re/README.md`, where **A** requires a first-hand
reproduction. No claim in this study was reproduced, so no row is A. **B**
means several independent public sources agree; **C** means one public analysis
or an inference. The source-authority column is separate: it records whether
the underlying source is a primary vendor specification, a public analysis or
this study's inference.

The overall level would rise to **B** with at least one first-hand reproduction:
parse a lawfully obtained container, check the offsets and counts, and show that
an independent implementation agrees on the fields. It would rise to **A** with
a recorded, repeatable experiment: for example, translate a shader, validate
and sign the DXIL, render with it, and compare the result against a reference.

| Section | Claim | Level | Source authority | Basis |
|---|---|---|---|---|
| 3.1 | Xbox Series X uses a custom RDNA2 GPU, 52 CUs, 12 TFLOPS | B | Primary vendor announcement | Microsoft announcement and public GPU documentation |
| 3.2 | DXIL is LLVM 3.7 bitcode with metadata; validator enforces reducible CFG | B | Primary vendor specification | Microsoft DXIL specification and LLVM documentation |
| 4.1 | Outer container is DXBC with named parts | B | Primary vendor specification | LLVM container documentation and DXIL specification |
| 4.2 | The DXIL part carries `NOBC`, not bitcode | C | Public analysis | Public analyses; not reproduced here |
| 4.3 | `XDAT` layout and the `0x07`/`0x0D`/`0x12` ids | C | Public analysis | One detailed note plus one implementation |
| 4.4 | `XBCH` v3 layout | C | Public analysis | Field-width disagreement (`u32` vs `u64`) |
| 4.5 | `FSSM` header, code pointer and wave flag | C | Public analysis | Payload-size width disagreement (`u32` vs `u64`) |
| 4.6 | Stage descriptors, root layout and used-resource tables | C | Public analysis | One detailed public analysis, partly cross-checked by an implementation |
| 4.7 | Stage extension tables | C | Public analysis | One detailed public analysis |
| 5.1 | The compiler emits native code and DXIL-side metadata together | C | Inference | Inference from the container contents |
| 5.2 | The D3D12.X PSO creation path | B | Primary vendor reference | Several Xbox D3D12 reference pages |
| 5.3 | The runtime uses the FSSM metadata to launch the program | C | Inference | Inference from the container contents and the API |
| 6 | Translation options and recommendation | N/A | Analysis | Design proposals, not findings |
| 7 | Risk analysis | N/A | Analysis | Analysis |
| 8 | Verification plan | N/A | Plan | Plan |

A finding without a level is a rumour. This report is a level-C finding: useful,
consistent with the public material, and not yet trusted as a description of a
particular title's containers.
