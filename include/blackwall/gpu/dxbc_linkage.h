// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef BLACKWALL_GPU_DXBC_LINKAGE_H
#define BLACKWALL_GPU_DXBC_LINKAGE_H

#include <cstdint>
#include <string>
#include <vector>

// Issue #314: the VS-PS linkage repair. The console's shader compiler ships
// stage pairs whose container metadata disagrees: the pixel stage's input
// signature (ISG1) declares an input row the vertex stage's output signature
// (OSG1) never provides. The console runtime never validated that pairing, so
// the title runs it as compiled; the host refuses the state with E_INVALIDARG
// at CreateGraphicsPipelineState ("Signatures between stages are
// incompatible ... not provided by the output stage") before anything
// compiles, and the guest runs on with null states.
//
// The repair is metadata-only: it parses the two containers' signature parts,
// checks every non-generated pixel input row against the vertex output rows,
// and, when coverage is missing, widens or adds OSG1 rows so the declared
// interface covers every consumer input row. Shader code is never touched.
// The rule is vkd3d-proton's own linkage validation
// (libs/vkd3d/state.c:5176-5209 at 91320c71): same semantic name
// (case-insensitive), same semantic index, same stream, same register, same
// component type and minimum precision, and an input mask that is a subset of
// the output mask. The system values the rasterizer generates between the
// stages (state.c:5118-5162: SV_PrimitiveID, SV_IsFrontFace, SV_SampleIndex,
// SV_Barycentrics, SV_ShadingRate to a pixel stage) are left alone.
//
// The repair is refused, not attempted, when the pixel stage's SFI0 feature
// flags set D3D_SHADER_REQUIRES_BARYCENTRICS, mirroring larp-amd's
// zero_gs_rect_eligible (crates/larp-gpu/src/pipeline/host.rs:527-534 at
// 3b762b7): a stage that depends on rasterizer-generated barycentric data is
// left failing with the host's own refusal instead of being handed a widened
// interface. Every other failure of this module - a container that does not
// parse, a signature part that is truncated, a repaired register map that
// would collide - is also a refusal: the caller keeps the original containers
// and the state fails exactly as it did before this module existed.

namespace blackwall::gpu {

// One row of an ISG1/OSG1 (or ISGN/OSGN) signature part, as the container
// spells it. `mask` is the low byte of the row's mask dword - the components
// an input row reads or an output row writes, which is the byte the linkage
// rule compares - and `rw_mask` the second byte, which nothing in the rule
// reads but which is carried so a rebuilt part keeps the rows' own shape.
struct DxbcSignatureRow {
    uint32_t stream = 0;
    std::string name;
    uint32_t semantic_index = 0;
    uint32_t sysval = 0;
    uint32_t component_type = 0;
    uint32_t register_index = 0;
    uint8_t mask = 0;
    uint8_t rw_mask = 0;
    uint32_t min_precision = 0;
};

// What one repair attempt decided, for the trace and for the report.
struct DxbcLinkageReport {
    // The pixel stage's input rows were read; without them nothing can be
    // checked and the caller keeps its own bytes.
    bool ps_signature_parsed = false;
    // The pixel input rows the vertex output did not cover, as the pixel
    // stage's own container declares them: name, index, register, component
    // type (the DXBC signature encoding) and mask. This is what a caller that
    // fixes the linkage at the lift level - declaring the missing rows on the
    // lifted vertex module instead of editing a container the module's own
    // metadata contradicts (issue #322) - hands the lifter.
    std::vector<DxbcSignatureRow> missing_rows;
    // The vertex stage's output rows were read; a vertex container without a
    // signature part is still repairable (rows are added from scratch).
    bool vs_signature_parsed = false;
    // Every non-generated pixel input row is covered already; the caller's
    // bytes are correct as they are.
    bool coverage_complete = false;
    // The pixel stage requires barycentrics; the repair is refused.
    bool barycentrics_required = false;
    // Input rows the vertex output did not cover, added rows, and existing
    // rows the repair widened or re-pointed.
    uint32_t uncovered_rows = 0;
    uint32_t added_rows = 0;
    uint32_t widened_rows = 0;
    // The first uncovered input row, named the way the host's refusal names
    // it ("TEXCOORD5"), so a trace can match this report to a refusal line.
    std::string first_uncovered;
    // Why the repair was refused; empty when it was not.
    std::string refusal_reason;
};

// Whether the container carries a DXIL part, i.e. a shader model 6 module a
// DXIL validator judges. The container-level linkage repair's edited output
// signature is refused for such a module - dxil.dll compares the signature
// parts against the module's own metadata ("Container part 'Program Output
// Signature' does not match expected for module") - and accepted for an SM5
// module, which carries no DXIL part to judge it against (issue #322).
bool DxbcContainerHasDxilProgram(const std::vector<uint8_t>& container);

// Checks the pixel stage's input coverage against the vertex stage's output
// signature and, when coverage is missing and barycentrics are not required,
// writes a repaired vertex container to `repaired_vs`. The repaired container
// names rows the module's own metadata does not state, so a host that
// validates the container against the module refuses it (issue #322): a
// caller that needs a state the host builds declares the missing rows on the
// lift instead (`LiftOptions::extra_outputs`) and keeps this container edit
// for the callers that only need the linkage decided. Returns true when the
// caller must hand `repaired_vs` to the host instead of `vs_container`.
// Returns false with the report filled in when coverage already holds, when
// the pair cannot be parsed or patched (the caller keeps its own bytes and
// the state fails as it did), or when barycentrics are required.
//
// Both containers may be DXBC SM5 (ISGN/OSGN, 24-byte rows) or DXBC SM6
// (ISG1/OSG1, 32-byte rows with stream and minimum precision); the repair
// keeps each row's own shape. The repaired container keeps every part of the
// original in its original order, rebuilds the part offset table and
// recomputes the DXBC modified-MD5 digest over bytes [20..size), the recipe
// scarlett-layer's shader stripper uses (src/shims/d3d12_xs/
// shader_stripper.hpp:260-268 at 0e436b3).
bool RepairGraphicsVsPsLinkage(const std::vector<uint8_t>& vs_container,
                               const std::vector<uint8_t>& ps_container,
                               std::vector<uint8_t>* repaired_vs,
                               DxbcLinkageReport* report);

// The same repair, with its answer cached per shader pair: a title that asks
// for the same state twice, or asks for many states built from the same two
// modules, pays for one parse and one rebuild. Both positive answers (the
// repaired bytes) and negative ones (coverage already holds, or the pair
// cannot be parsed or patched) are cached, each with the report its decision
// produced, so a hit reports the same answer a fresh run would.
bool RepairGraphicsVsPsLinkageCached(const std::vector<uint8_t>& vs_container,
                                     const std::vector<uint8_t>& ps_container,
                                     std::vector<uint8_t>* repaired_vs,
                                     DxbcLinkageReport* report);

// The coverage check alone, for callers that must know whether a pair is
// linked without repairing anything. Same parsing rules, no container built.
bool GraphicsPsInputsCoveredByVs(const std::vector<uint8_t>& vs_container,
                                 const std::vector<uint8_t>& ps_container,
                                 DxbcLinkageReport* report);

// Reads one container's output signature rows (OSG1, or OSGN on an SM5
// container): the target interface a caller that declares rows on the module
// itself must match.  False when the container or the part does not parse.
bool DxbcOutputSignatureRows(const std::vector<uint8_t>& container,
                             std::vector<DxbcSignatureRow>* rows);

}  // namespace blackwall::gpu

#endif  // BLACKWALL_GPU_DXBC_LINKAGE_H
