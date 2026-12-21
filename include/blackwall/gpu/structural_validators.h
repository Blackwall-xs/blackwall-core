// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace blackwall::gpu {

// Issue #347: table-driven structural validators.
//
// dxil.dll is the last judge of a container, and it answers a malformed module
// or cache record with one sentence that names no row.  These validators walk
// the structures this tree emits and parses - DXIL bitcode records and metadata
// tables, DXBC container parts, and the pipeline-cache record blocks the shader
// decode chain reads - against small rule tables, so a defect is reported with
// the rule that fired.  Issue #622 calls them ahead of the driver pipeline
// compile: every translated module, console DXBC container and pipeline-cache
// record is walked before the driver sees it, under
// BLACKWALL_STRUCTURAL_POLICY=diagnose (the default) or reject.
//
// A validator never mutates its input and never throws.  An empty findings
// list means every listed invariant held; it does not mean dxil.dll will accept
// the bytes.

// One failed rule. `rule` is a stable dotted identifier naming the table row
// (`dxil.type.integer.width`, `dxbc.part.overlap`, ...); `detail` states what
// the input carried at that row.
struct StructuralFinding {
    std::string rule;
    std::string detail;
};

struct StructuralReport {
    std::vector<StructuralFinding> findings;

    bool ok() const noexcept { return findings.empty(); }
    void Add(const char* rule, std::string detail);
};

// DXIL bitstream framing and metadata invariants:
//  - bitcode magic, block ids, block length words inside their enclosing block;
//  - type table rows: operand counts, integer widths, referenced type ids, and
//    the type count word agreeing with the id-bearing records;
//  - module function declarations: at least three operands, and the type id
//    resolves to a FUNCTION type;
//  - constants block: SETTYPE type ids and per-code operand counts;
//  - metadata records: reference bounds for VALUE and NODE operands, named node
//    operand bounds, and the record codes this tree emits;
//  - `dx.shaderModel`: one node, known tag, major 6, minor 0..9;
//  - `dx.entryPoints`: five operand rows, function operand naming a declared
//    function, signature element tuples of eleven operands with component and
//    semantic tables, even property tag/value pairs with known tags, and
//    non-empty index lists;
//  - `dx.resources`: four class lists, record ids consecutive, address ranges
//    that do not wrap, and resource kinds inside the known table per class;
//  - `dx.typeAnnotations`: type table pairs naming struct types with member
//    offsets ascending inside the stated size, and function table parameter
//    records carrying the known parameter tags.
StructuralReport ValidateDxilModuleStructure(const std::vector<uint8_t>& bitcode);

// DXBC container shape: 32-byte header, declared length equal to the buffer,
// part table inside the container, every part inside the container and not
// overlapping the table or another part, no duplicate FourCC, exactly one code
// part, PSV0 beside DXIL, RDAT for a library module, and the PSV0 stage byte
// inside the stage table (0..14: the pipeline stages, library, the ray-tracing
// export kinds, MS and AS; 0xFF none) and agreeing with the DXIL program type
// token.  The "DXIL" part payload is read only for its 24-byte program header
// (`WrapDxilProgram` shape).
StructuralReport ValidateDxbcContainerStructure(const std::vector<uint8_t>& container);

// Pipeline-cache stage metadata block, the row grammar DecodePipelineCacheStageMetadata
// reads: a 16-byte tag-2 header whose second word is the block size minus 12,
// 32-byte entries (tag 0x41 binding rows with a known kind word, tag 0x42 kind
// rows naming a declared binding, tag 0x43 code digest), a digest that closes
// the block, zero padding or a whole DXBC root signature behind it, and no
// duplicate (register, kind) bindings.
StructuralReport ValidatePipelineCacheStageMetadataStructure(const uint8_t* rows,
                                                             size_t bytes);

// Pipeline-cache input-signature blob, the shape DecodePipelineCacheInputSignature
// reads: an 80-byte header, an element count word at 0x4C bounded by the blob,
// length-prefixed names of 1..64 bytes that are not empty, a 24-byte tail per
// element, and a size word at 0x38 that lands the element walk exactly at the
// walk's end (with or without trailing pad bytes).
StructuralReport ValidatePipelineCacheInputSignatureStructure(const uint8_t* data,
                                                              size_t bytes);

// Issue #831: the pipeline-cache fixed-function block, the shape
// DecodePipelineCacheFixedFunction reads.  A 16-byte header names the block
// (tag 0x46465742, the block's own byte size, version 1 and a group mask of
// six defined bits), followed by fixed-offset groups the mask names: the
// rasterizer words, the depth-stencil words, the blend words (one entry per
// render target), the render-target count and formats, the sample description
// and the primitive topology type.  A group the mask names has to end inside
// the block; no reserved mask bit is defined.  The layout is this tree's
// reading, not a measurement of a title binary.
inline constexpr uint32_t kCacheFixedFunctionTag = 0x46465742u;  // 'B','W','F','F'
inline constexpr uint32_t kCacheFixedFunctionVersion = 1u;
inline constexpr uint32_t kCacheFixedFunctionGroupRasterizer = 1u << 0;
inline constexpr uint32_t kCacheFixedFunctionGroupDepthStencil = 1u << 1;
inline constexpr uint32_t kCacheFixedFunctionGroupBlend = 1u << 2;
inline constexpr uint32_t kCacheFixedFunctionGroupRenderTargets = 1u << 3;
inline constexpr uint32_t kCacheFixedFunctionGroupSample = 1u << 4;
inline constexpr uint32_t kCacheFixedFunctionGroupTopology = 1u << 5;
inline constexpr uint32_t kCacheFixedFunctionGroupMask = 0x3Fu;
inline constexpr size_t kCacheFixedFunctionHeaderBytes = 0x10u;
inline constexpr size_t kCacheFixedFunctionRasterizerOffset = 0x10u;
inline constexpr size_t kCacheFixedFunctionDepthStencilOffset = 0x30u;
inline constexpr size_t kCacheFixedFunctionBlendOffset = 0x68u;
inline constexpr size_t kCacheFixedFunctionRenderTargetsOffset = 0x16Cu;
inline constexpr size_t kCacheFixedFunctionSampleOffset = 0x194u;
inline constexpr size_t kCacheFixedFunctionTopologyOffset = 0x19Cu;
inline constexpr size_t kCacheFixedFunctionBytes = 0x1A0u;
inline constexpr size_t kCacheFixedFunctionMaxBytes = 0x400u;
inline constexpr uint32_t kCacheFixedFunctionRenderTargetCount = 8u;

StructuralReport ValidatePipelineCacheFixedFunctionStructure(const uint8_t* data,
                                                              size_t bytes);

}  // namespace blackwall::gpu
