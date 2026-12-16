// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The GPU side of the console BVH builder's geometry sanitization (stage D4).
//
// The console's builder rewrites a geometry before it builds a structure:
// `clamp_ib` keeps every index inside the vertex buffer and `copy_vb` scrubs
// the positions that are not finite. `xbox_bvh_builder_shim.cpp` runs both as
// CPU passes over the title's memory, which serves every geometry the host can
// read. A geometry the title keeps in a heap the CPU cannot read (a DEFAULT
// heap, GPU resident) cannot be served that way: reading it would mean mapping
// memory the host must not map, and the positions and indices would never be
// seen by the sanitization at all. This header holds the same two passes as
// compute dispatches instead: the source stays where the title put it, the
// clamped indices and the scrubbed vertices are produced by a dispatch into
// DEFAULT-heap buffers of our own, and a UAV barrier plus the transitions the
// geometry needs are recorded around it.
//
// The two programs are not compiled from a source language here. They are
// assembled as DXIL bitcode by the module builder this tree already has
// (`include/blackwall/gpu/dxil_bitcode.h`), wrapped into a DXBC container with
// the PSV0 the runtime reads, and turned into a pipeline state.  #356: the
// system `dxil.dll` no longer judges them on this path - the offline batch
// (`include/blackwall/gpu/dxil_batch.h`) is where a container is validated,
// and `BLACKWALL_DXIL_VALIDATE=on` puts the in-process verdict back for one
// boot while an emitter defect is studied.
//
// Why a header and not a source file: two builds need this code. The shim DLL
// calls it for a title, and `tests/test_dxr_gpu_sanitize.cpp` drives it against
// a live device to prove the dispatches run, so the definitions are inline here
// and included by both rather than duplicated or exported across a DLL
// boundary that the console's own 12-entry builder ABI does not have.

#pragma once

#if defined(_WIN32)

#include <d3d12.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"
#include "xbox_bvh_builder_lifetimes.h"

// The barrier plan's state words are the host's D3D12_RESOURCE_STATES values;
// every emitter casts them back, so the two spellings must stay equal.
static_assert(blackwall::bvh::rt::states::kCommon == static_cast<uint32_t>(D3D12_RESOURCE_STATE_COMMON),
              "the plan's COMMON word is the host's");
static_assert(blackwall::bvh::rt::states::kUnorderedAccess ==
                  static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
              "the plan's UNORDERED_ACCESS word is the host's");
static_assert(blackwall::bvh::rt::states::kNonPixelShaderResource ==
                  static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
              "the plan's NON_PIXEL_SHADER_RESOURCE word is the host's");
static_assert(blackwall::bvh::rt::states::kCopyDest == static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST),
              "the plan's COPY_DEST word is the host's");
static_assert(blackwall::bvh::rt::states::kCopySource == static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE),
              "the plan's COPY_SOURCE word is the host's");
static_assert(blackwall::bvh::rt::states::kRaytracingAccelerationStructure ==
                  static_cast<uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE),
              "the plan's acceleration-structure word is the host's");
static_assert(blackwall::bvh::rt::states::kGenericRead == static_cast<uint32_t>(D3D12_RESOURCE_STATE_GENERIC_READ),
              "the plan's GENERIC_READ word is the host's");

namespace blackwall::bvh::gpu {

// The width of one index in the title's index buffer. `kNone` is a geometry
// that carries its vertices only, which has no index buffer to clamp.
enum class IndexWidth : uint32_t { kNone = 0, kU16 = 2, kU32 = 4 };

// What one sanitization pass did, so a caller (and a test) can tell a pass
// that ran from a pass that was skipped.
struct PassStats {
    bool executed = false;      // a dispatch was recorded and completed
    uint32_t dispatches = 0;    // compute dispatches issued
    uint32_t thread_groups = 1; // thread groups per dispatch
    uint32_t elements = 0;      // indices, or vertex dwords, covered
};

// One geometry buffer as the GPU sees it: the host resource behind the
// title's address, and the byte range the geometry occupies in it. A title
// allocates many geometries from one heap, so the range of a geometry rarely
// starts at the beginning of the resource: `offset` is added to every access
// the sanitization makes.
struct BufferView {
    ID3D12Resource* resource = nullptr;
    uint64_t offset = 0;
    uint64_t size = 0;

    bool valid() const { return resource != nullptr && size != 0; }
};

// The programs the sanitizer dispatches.
enum class Program : uint32_t {
    kClampU16 = 0,    // clamp two-byte indices into a four-byte index buffer
    kClampU32 = 1,    // clamp four-byte indices
    kCopyVertices = 2,
};

// The registers of the one root signature both programs share: six root
// constants (`b0`, two whole constant rows: the element count, the pass's
// limit or words per vertex, the byte the geometry starts at, how many dwords
// of a vertex are its position, the element this dispatch starts at, and a
// pad), one root SRV (`t0`) and one root UAV (`u0`). The element a dispatch
// starts at is what lets a pass larger than one dispatch may cover be split
// across several.
inline constexpr uint32_t kRootConstantCount = 6;
// The index of the constant row that holds the first four of them, and of the
// one that holds the dispatch's starting element. `dx.types.CBufRet.i32` is
// four dwords wide, so a program loads the row it needs.
inline constexpr uint32_t kRootConstantRow0 = 0;
inline constexpr uint32_t kRootConstantRow1 = 1;

// The largest magnitude a position component may have: everything past it in
// magnitude is not a position, and is zeroed by both sanitizers. It is the bit
// pattern of `3.0e38f`, which is also the largest finite float the console's
// own `copy_vb` keeps, so the CPU pass and the GPU program agree exactly.
inline constexpr uint32_t kLargestPositionBits = 0x7F61B1E6u;  // 3.0e38f

namespace detail {

// One program's DXIL, assembled from the module builder. `program` picks the
// index read (a two-byte read of the word pair, or a four-byte read) and the
// position scrub of the vertex copy.
inline bool BuildProgramDxbc(Program program, std::vector<uint8_t>* out_dxbc, std::string* error) {
    using dxil::Attr;
    using dxil::Bin;
    using dxil::BitcodeModule;
    using dxil::Md;
    using dxil::Ty;
    using dxil::V;

    out_dxbc->clear();
    BitcodeModule mod;

    const Ty void_t = mod.Void();
    const Ty i1_t = mod.Int(1);
    const Ty i8_t = mod.Int(8);
    const Ty i32_t = mod.Int(32);
    const Ty handle_ty = mod.NamedStruct("dx.types.Handle", {mod.Ptr(i8_t)});
    const Ty res_ret_ty = mod.NamedStruct("dx.types.ResRet.i32", {i32_t, i32_t, i32_t, i32_t, i32_t});
    const Ty cbuf_ret_ty = mod.NamedStruct("dx.types.CBufRet.i32", {i32_t, i32_t, i32_t, i32_t});

    // The integer and handle intrinsics of DXIL 1.2: the thread's place in the
    // dispatch, the three handles the root signature hands the program, the
    // constant row that carries the pass's two counts, and the raw accesses.
    const Ty thread_id_ty = mod.FuncTy(i32_t, {i32_t, i32_t});
    const Ty create_handle_ty = mod.FuncTy(handle_ty, {i32_t, i8_t, i32_t, i32_t, i1_t});
    const Ty cbuf_load_ty = mod.FuncTy(cbuf_ret_ty, {i32_t, handle_ty, i32_t});
    const Ty raw_load_ty = mod.FuncTy(res_ret_ty, {i32_t, handle_ty, i32_t, i32_t, i8_t, i32_t});
    const Ty raw_store_ty =
        mod.FuncTy(void_t, {i32_t, handle_ty, i32_t, i32_t, i32_t, i32_t, i32_t, i32_t, i8_t, i32_t});

    const Ty main_ty = mod.FuncTy(void_t, {});
    (void)mod.Ptr(main_ty);
    const V main_fn = mod.Function("main", main_ty, Attr::NoUnwind, true);
    const V thread_id_fn = mod.Function("dx.op.threadId.i32", thread_id_ty, Attr::ReadNone, false);
    const V create_handle_fn =
        mod.Function("dx.op.createHandle", create_handle_ty, Attr::ReadOnly, false);
    const V cbuf_load_fn =
        mod.Function("dx.op.cbufferLoadLegacy.i32", cbuf_load_ty, Attr::ReadOnly, false);
    const V raw_load_fn =
        mod.Function("dx.op.rawBufferLoad.i32", raw_load_ty, Attr::ReadOnly, false);
    const V raw_store_fn =
        mod.Function("dx.op.rawBufferStore.i32", raw_store_ty, Attr::NoUnwind, false);

    // Three blocks: the entry test, the body one thread runs, and the exit
    // both paths reach. The test is what keeps a thread past the end of the
    // geometry from writing there.
    const size_t entry = mod.NewBlock();
    const size_t body = mod.NewBlock();
    const size_t exit = mod.NewBlock();

    const V undef_i32 = mod.Undef(i32_t);
    const V uav = mod.EmitCall(entry, create_handle_fn,
                               {mod.I32(57), mod.I8(1), mod.I32(0), mod.I32(0), mod.Bool(false)});
    const V srv = mod.EmitCall(entry, create_handle_fn,
                               {mod.I32(57), mod.I8(0), mod.I32(0), mod.I32(0), mod.Bool(false)});
    const V cbv = mod.EmitCall(entry, create_handle_fn,
                               {mod.I32(57), mod.I8(2), mod.I32(0), mod.I32(0), mod.Bool(false)});
    const V thread_id = mod.EmitCall(entry, thread_id_fn, {mod.I32(93), mod.I32(0)});
    // The pass's counts, as the two constant rows the root signature holds.
    const V params = mod.EmitCall(entry, cbuf_load_fn, {mod.I32(59), cbv, mod.I32(kRootConstantRow0)});
    const V count = mod.EmitExtract(entry, params, 0);
    const V extra = mod.EmitExtract(entry, params, 1);
    const V source_base = mod.EmitExtract(entry, params, 2);
    const V position_words = mod.EmitExtract(entry, params, 3);
    // The second row holds the element this dispatch starts at: the thread's
    // element is its place in the dispatch plus that base, so a pass over more
    // elements than one dispatch may cover runs as several dispatches over the
    // same buffers.
    const V params2 = mod.EmitCall(entry, cbuf_load_fn, {mod.I32(59), cbv, mod.I32(kRootConstantRow1)});
    const V thread_base = mod.EmitExtract(entry, params2, 0);
    const V thread = mod.EmitBin(entry, Bin::Add, thread_id, thread_base);
    const V in_range = mod.EmitCmp(entry, dxil::pred::kUltI, thread, count);
    mod.Terminate(entry, dxil::Term::CondBr(in_range, body, exit));

    // The byte this thread writes: four bytes per index or vertex dword, from
    // the start of the buffer the pass fills. The read address depends on the
    // width of the source, and is built from where the geometry sits in its
    // resource.
    const V at = mod.EmitBin(body, Bin::Shl, thread, mod.I32(2));
    V value{};
    if (program == Program::kClampU16) {
        // Two-byte indices: the dword at (index >> 1) * 4 holds this index in
        // its low or its high half, and the clamped value is written out as a
        // four-byte index, so the buffer the build reads is one width. The
        // index buffer starts dword aligned (ClampIndices says so), which is
        // what makes the half's word addressable from the base.
        const V word_index = mod.EmitBin(body, Bin::LShr, thread, mod.I32(1));
        const V word_at = mod.EmitBin(body, Bin::Add, source_base,
                                      mod.EmitBin(body, Bin::Shl, word_index, mod.I32(2)));
        const V odd = mod.EmitBin(body, Bin::And, thread, mod.I32(1));
        const V shift = mod.EmitBin(body, Bin::Shl, odd, mod.I32(4));
        const V loaded = mod.EmitCall(body, raw_load_fn,
                                      {mod.I32(139), srv, word_at, undef_i32, mod.I8(0xF),
                                       mod.I32(4)});
        const V word = mod.EmitExtract(body, loaded, 0);
        value = mod.EmitBin(body, Bin::And, mod.EmitBin(body, Bin::LShr, word, shift),
                            mod.I32(0xFFFFu));
    } else {
        const V source_at = mod.EmitBin(body, Bin::Add, source_base, at);
        const V loaded = mod.EmitCall(body, raw_load_fn,
                                      {mod.I32(139), srv, source_at, undef_i32, mod.I8(0xF),
                                       mod.I32(4)});
        value = mod.EmitExtract(body, loaded, 0);
    }

    V written{};
    if (program == Program::kCopyVertices) {
        // A vertex copy: one thread per dword of the vertex, so the whole
        // stride moves. The first `position_words` dwords of a vertex are its
        // position in floats, and one that is not a position is zeroed here.
        const V component = mod.EmitBin(body, Bin::URem, thread, extra);
        const V in_position = mod.EmitCmp(body, dxil::pred::kUltI, component, position_words);
        // A NaN, an infinity, or a finite magnitude past kLargestPositionBits is
        // not a position. Comparing the magnitude as an integer works because a
        // float's bit pattern orders the same way its value does, and every NaN
        // and every infinity is past that threshold. The CPU pass uses the same
        // threshold, so the two sanitizers scrub exactly the same components.
        const V magnitude = mod.EmitBin(body, Bin::And, value, mod.I32(0x7FFFFFFFu));
        const V not_a_position =
            mod.EmitCmp(body, dxil::pred::kUgtI, magnitude, mod.I32(kLargestPositionBits));
        const V scrub = mod.EmitBin(body, Bin::And, in_position, not_a_position);
        written = mod.EmitSelect(body, scrub, mod.I32(0), value);
    } else {
        // The clamp: an index past the last vertex would make the hardware
        // read past the vertex buffer the build walks.
        const V in_bounds = mod.EmitCmp(body, dxil::pred::kUltI, value, extra);
        written = mod.EmitSelect(body, in_bounds, value, extra);
    }
    // One dword is stored: the mask selects the low dword and the other three
    // values stay undefined, which is the pair dxil.dll insists on.
    mod.EmitCall(body, raw_store_fn,
                 {mod.I32(140), uav, at, undef_i32, written, undef_i32, undef_i32, undef_i32,
                  mod.I8(1), mod.I32(4)});
    mod.Terminate(body, dxil::Term::Br(exit));
    mod.Terminate(exit, dxil::Term::Ret());

    // ---- The module metadata the runtime and dxil.dll read ----
    //
    // Shader model 6.2 is the lowest that has the raw buffer accesses above.
    const Md version = mod.MdNode({mod.MdValue(mod.I32(1)), mod.MdValue(mod.I32(2))});
    mod.NamedMd("dx.version", {version});
    const Md valver = mod.MdNode({mod.MdValue(mod.I32(1)), mod.MdValue(mod.I32(8))});
    mod.NamedMd("dx.valver", {valver});
    const Md sm = mod.MdNode(
        {mod.MdStr("cs"), mod.MdValue(mod.I32(6)), mod.MdValue(mod.I32(2))});
    mod.NamedMd("dx.shaderModel", {sm});

    auto md_i32 = [&](uint32_t v) -> Md { return mod.MdValue(mod.I32(v)); };
    auto md_bool = [&](bool v) -> Md { return mod.MdValue(mod.Bool(v)); };
    const Md empty_str = mod.MdStr("");

    // `dx.resources` names the three bindings by their place in their class
    // list: one raw SRV, one raw UAV, and the constant buffer the counts come
    // from.
    const Ty srv_struct = mod.NamedStruct("struct.ByteAddressBuffer", {i32_t});
    const Ty uav_struct = mod.NamedStruct("struct.RWByteAddressBuffer", {i32_t});
    const Ty cbv_struct = mod.NamedStruct("struct.ConstantBuffer", {i32_t});
    const Md srv_rec = mod.MdNode({md_i32(0), mod.MdValue(mod.Undef(mod.Ptr(srv_struct))),
                                   empty_str, md_i32(0), md_i32(0), md_i32(1), md_i32(11),
                                   md_i32(0), std::nullopt});
    const Md uav_rec = mod.MdNode({md_i32(0), mod.MdValue(mod.Undef(mod.Ptr(uav_struct))),
                                   empty_str, md_i32(0), md_i32(0), md_i32(1), md_i32(11),
                                   md_bool(false), md_bool(false), md_bool(false), std::nullopt});
    const Md cbv_rec = mod.MdNode({md_i32(0), mod.MdValue(mod.Undef(mod.Ptr(cbv_struct))),
                                   empty_str, md_i32(0), md_i32(0), md_i32(1),
                                   md_i32(4u * kRootConstantCount), std::nullopt});
    const Md res_node = mod.MdNode({mod.MdNode({srv_rec}), mod.MdNode({uav_rec}),
                                    mod.MdNode({cbv_rec}), std::nullopt});
    mod.NamedMd("dx.resources", {res_node});

    // The entry's properties: the shader writes a UAV (feature bit 4) and runs
    // 64 threads to a group.
    const Md props = mod.MdNode({md_i32(0), md_i32(1u << 4),
                                 md_i32(4), mod.MdNode({md_i32(64), md_i32(1), md_i32(1)})});
    const Md entry_md = mod.MdNode({mod.MdValue(main_fn), mod.MdStr("main"), std::nullopt,
                                    res_node, props});
    mod.NamedMd("dx.entryPoints", {entry_md});
    const Md ident = mod.MdNode({mod.MdStr("blackwall")});
    mod.NamedMd("llvm.ident", {ident});

    // ---- The container ----
    const std::vector<uint8_t> bitcode = mod.Write();
    if (bitcode.empty()) {
        if (error) *error = "the bitcode module wrote no code";
        return false;
    }
    const std::vector<uint8_t> dxil_chunk = dxil::WrapDxilProgram(5u, 6, 2, 0x100u, bitcode);
    // The file features, an empty input and output signature, the runtime
    // information (a compute stage that runs 64x1x1) and the program itself.
    std::vector<uint8_t> sfi0(8u, 0u);
    dxil::PsvInfo psv{};
    psv.stage = 5u;  // compute
    psv.threads = {64u, 1u, 1u};
    psv.entry_name = "main";
    psv.bindings = {{2u, 0u, 0u, 13u}, {4u, 0u, 0u, 11u}, {7u, 0u, 0u, 11u}};
    const std::vector<uint8_t> psv0 = dxil::BuildPsv0Part(psv);
    *out_dxbc = dxil::BuildDxbcContainer({
        {"SFI0", sfi0},
        {"ISG1", dxil::BuildSignaturePart({}, true)},
        {"OSG1", dxil::BuildSignaturePart({}, false)},
        {"PSV0", psv0},
        {"DXIL", dxil_chunk},
    });
    if (out_dxbc->empty()) {
        if (error) *error = "the DXBC container could not be written";
        return false;
    }
    return true;
}

// The resources the sanitizer builds its pipelines from.
struct Pipelines {
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* programs[3] = {nullptr, nullptr, nullptr};

    ~Pipelines() {
        for (auto*& pso : programs) {
            if (pso) pso->Release();
            pso = nullptr;
        }
        if (root) root->Release();
        root = nullptr;
    }
};

// The byte size a dispatch of `elements` threads needs, rounded to the
// four-byte alignment every raw access here uses. The count is taken in 64
// bits, so an element count near the top of the range cannot wrap.
inline uint64_t BufferBytesFor(uint64_t elements) { return (elements * 4ull + 3ull) & ~3ull; }

// D3D12 accepts at most this many thread groups in one dimension of one
// dispatch. A pass over more elements than that is split across dispatches
// rather than recorded as a dispatch the runtime would reject.
inline constexpr uint32_t kMaxThreadGroupsPerDispatch = 65535u;
// The threads one group of every program here runs (`numthreads(64, 1, 1)`).
inline constexpr uint32_t kThreadsPerGroup = 64u;

// How one pass's elements are covered: one dispatch when they fit, several
// when they do not. `threads_per_dispatch` is how far the next dispatch's
// starting element moves.
struct DispatchPlan {
    uint32_t dispatches = 0;
    uint32_t thread_groups = 0;         // groups in one full dispatch
    uint32_t threads_per_dispatch = 0;  // elements one full dispatch covers
};

inline DispatchPlan PlanDispatches(uint32_t elements) {
    DispatchPlan plan{};
    if (elements == 0) return plan;
    const uint64_t groups =
        (static_cast<uint64_t>(elements) + kThreadsPerGroup - 1u) / kThreadsPerGroup;
    const uint64_t limit = kMaxThreadGroupsPerDispatch;
    plan.dispatches = static_cast<uint32_t>((groups + limit - 1u) / limit);
    plan.thread_groups = static_cast<uint32_t>((std::min)(groups, limit));
    plan.threads_per_dispatch = plan.thread_groups * kThreadsPerGroup;
    return plan;
}

// An HRESULT as the text a trace can carry: the code and the system's own
// description of it, so a failure is not just `false`.
inline std::string HResultText(long hr) {
    char code[16] = {};
    std::snprintf(code, sizeof(code), "0x%08lX", static_cast<unsigned long>(hr));
    std::string text = code;
    LPSTR buffer = nullptr;
    const DWORD length = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(hr), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPSTR>(&buffer), 0, nullptr);
    if (length != 0 && buffer != nullptr) {
        text += ": ";
        text += std::string(buffer, length);
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    }
    if (buffer != nullptr) LocalFree(buffer);
    return text;
}

}  // namespace detail

// Records the barriers of one phase that sit on the requested side of the
// phase's commands, from the plan the lifetime layer computed. `targets` is
// indexed by `BarrierTarget` and must name a resource for every target the
// plan carries. A plan `PlanIsScoped` refuses (an unscoped UAV barrier, a
// transition that changes nothing, a barrier before its write) is refused here
// and nothing is recorded.
inline bool EmitPlannedBarriers(ID3D12GraphicsCommandList4* list, const rt::BarrierPlan& plan,
                                bool after_commands, ID3D12Resource* const* targets,
                                size_t target_count, std::string* error) {
    if (list == nullptr || !rt::PlanIsScoped(plan)) {
        if (error) *error = "the barrier plan is not scoped";
        return false;
    }
    const size_t roles = static_cast<size_t>(rt::BarrierTarget::kCount);
    for (const rt::PlannedBarrier& planned : plan.barriers) {
        if (planned.after_commands != after_commands) continue;
        const size_t index = static_cast<size_t>(planned.target);
        if (index >= roles || index >= target_count || targets[index] == nullptr) {
            if (error) *error = "a planned barrier names no resource";
            return false;
        }
        D3D12_RESOURCE_BARRIER barrier{};
        if (planned.uav) {
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = targets[index];
        } else {
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = targets[index];
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore =
                static_cast<D3D12_RESOURCE_STATES>(planned.state_before);
            barrier.Transition.StateAfter =
                static_cast<D3D12_RESOURCE_STATES>(planned.state_after);
        }
        list->ResourceBarrier(1, &barrier);
    }
    return true;
}

// A geometry the title keeps where the CPU cannot read it, recorded by the
// address the builder was given. The builder cannot ask the device which
// resource an address belongs to, so the resource is recorded here when the
// geometry is created: `clamp_ib` and `copy_vb` then have something to read.
//
// `vertex_count` is the number of vertices the geometry indexes. An indexed
// geometry that the CPU cannot read gives the builder no way to learn it by
// looking at the largest index, so the count recorded here is the one the
// clamp holds the indices to. An indexed geometry recorded without it is
// refused rather than served: a clamp to nothing would rewrite every index
// into a degenerate list, and freeing the indices from the clamp would build a
// structure over the title's unsanitized ones.
struct GeometryEntry {
    ID3D12Resource* resource = nullptr;
    uint64_t offset = 0;        // where the geometry starts in the resource
    uint64_t bytes = 0;         // the bytes the geometry occupies
    uint32_t vertex_count = 0;  // the vertices it indexes, when they are known

    bool valid() const { return resource != nullptr && bytes != 0; }
    BufferView view() const { return BufferView{resource, offset, bytes}; }
};

// The registry holds no reference: the title owns the resource, the same way
// it owns every other buffer it creates.
class GeometryRegistry {
public:
    void Add(uint64_t gpu_va, ID3D12Resource* resource, uint64_t bytes,
             uint32_t vertex_count = 0) {
        if (gpu_va == 0 || resource == nullptr || bytes == 0) return;
        const uint64_t base = resource->GetGPUVirtualAddress();
        if (gpu_va < base) return;
        std::lock_guard<std::mutex> lock(mutex_);
        GeometryEntry entry;
        entry.resource = resource;
        entry.offset = gpu_va - base;
        entry.bytes = bytes;
        entry.vertex_count = vertex_count;
        entries_[gpu_va] = entry;
    }

    // The geometry at `gpu_va` that is at least `needed` bytes long.
    bool Find(uint64_t gpu_va, uint64_t needed, GeometryEntry* out) const {
        if (out == nullptr) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(gpu_va);
        if (it == entries_.end() || !it->second.valid()) return false;
        if (needed != 0 && needed > it->second.bytes) return false;
        *out = it->second;
        return true;
    }

    void Remove(uint64_t gpu_va) {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.erase(gpu_va);
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

private:
    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, GeometryEntry> entries_;
};

// The process's registry, which a title's resources are recorded in and the
// builder reads. Process lifetime: it holds no reference to anything.
inline GeometryRegistry& Geometry() {
    static GeometryRegistry registry;
    return registry;
}

// The device the GPU side of the builder runs on, when the process already has
// one it must reuse. The shim asks the title's own device through
// `d3d12_xs.dll` and opens one of its own when it cannot; a process that drives
// the builder itself (tests/test_dxr_gpu_sanitize.cpp) sets the device its own
// resources live on here, because a resource of one device cannot be read by a
// command list of another. Never owned: whatever set it keeps the reference.
inline ID3D12Device5*& HostDeviceOverride() {
    static ID3D12Device5* device = nullptr;
    return device;
}

// How the last geometry a builder was handed was served, and why it was not
// when it was not. The console's builder ABI answers with a status and nothing
// else, so this is where the reason a geometry was refused goes: the shim
// traces it, and a process that drives the builder itself reads it back.
struct GeometryReport {
    uint32_t index_format = 0;   // the DXGI_FORMAT the build was handed
    uint32_t vertex_count = 0;   // the vertices its indices were clamped to
    uint32_t gpu_passes = 0;     // dispatches that served it, when any did
    bool served = false;         // the geometry was sanitized and built
    std::string error;           // why it was not, when it was not
};

namespace detail {

struct GeometryReportSlot {
    std::mutex mutex;
    GeometryReport report;
};

inline GeometryReportSlot& LastGeometrySlot() {
    static GeometryReportSlot slot;
    return slot;
}

}  // namespace detail

// Records what one geometry decision did. An empty `error` is a served
// geometry.
inline void RecordGeometry(uint32_t index_format, uint32_t vertex_count, uint32_t gpu_passes,
                           const std::string& error) {
    detail::GeometryReportSlot& slot = detail::LastGeometrySlot();
    std::lock_guard<std::mutex> lock(slot.mutex);
    slot.report.index_format = index_format;
    slot.report.vertex_count = vertex_count;
    slot.report.gpu_passes = gpu_passes;
    slot.report.served = error.empty();
    slot.report.error = error;
}

// The last geometry decision, copied so the caller does not hold the lock.
inline GeometryReport LastGeometry() {
    detail::GeometryReportSlot& slot = detail::LastGeometrySlot();
    std::lock_guard<std::mutex> lock(slot.mutex);
    return slot.report;
}

// The GPU passes of the console builder's geometry sanitization. One of these
// per device: the root signature and the three pipeline states are created
// once for the device that made them, and every geometry of that device reuses
// them. D3D12 objects belong to the device that created them, so a second
// device needs a second one of these (the shim's `SanitizerFor` keeps exactly
// one per device), and `Prepare` takes the class's lock so two threads of one
// title can ask the same device for its pipelines at once without building
// them twice.
class Sanitizer {
public:
    explicit Sanitizer(ID3D12Device5* device) : device_(device) {}
    ~Sanitizer() { Reset(); }
    Sanitizer(const Sanitizer&) = delete;
    Sanitizer& operator=(const Sanitizer&) = delete;

    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        pipelines_.reset();
    }

    bool prepared() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return pipelines_ != nullptr && pipelines_->root != nullptr;
    }

    // Whether the system dxil.dll was there to judge the containers, and
    // whether it accepted them. Meaningful once `Prepare` has returned true.
    bool validation_available() const { return validation_available_; }
    bool validation_passed() const { return validation_passed_; }
    const std::string& validation_error() const { return validation_error_; }

    // Why the last `Prepare` or dispatch failed: the HRESULT and the system's
    // own description of it, the dxil.dll rejection, or the geometry that
    // could not be served. The builder's ABI has nowhere to return this, so
    // the shim traces it from here.
    std::string last_error() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_error_;
    }

    // True when the device can dispatch the programs: every device can run a
    // compute shader, so this is a statement about the pipelines being built.
    bool supported() const { return device_ != nullptr; }

    // Builds the two programs, validates them, and creates the root signature
    // and the pipeline states. Idempotent, and safe to call from more than one
    // thread: the first caller builds them, the others wait and take its
    // result. A failure is reported in `error` and in `last_error()`.
    bool Prepare(std::string* error) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pipelines_ != nullptr && pipelines_->root != nullptr) return true;
        if (device_ == nullptr) return FailLocked(error, "no device");

        // One root signature for both programs: two root constant rows, one
        // root SRV and one root UAV. Root descriptors name whole buffers, which
        // is all a raw access needs, and they keep the dispatches free of a
        // descriptor heap.
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = kRootConstantCount;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor.ShaderRegister = 0;
        params[1].Descriptor.RegisterSpace = 0;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].Descriptor.ShaderRegister = 0;
        params[2].Descriptor.RegisterSpace = 0;
        D3D12_ROOT_SIGNATURE_DESC rs_desc{};
        rs_desc.NumParameters = 3;
        rs_desc.pParameters = params;
        rs_desc.NumStaticSamplers = 0;
        rs_desc.pStaticSamplers = nullptr;
        // The sanitization is compute work: no graphics stage reads a root
        // descriptor here, and nothing of the title's is bound to it.
        rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ID3DBlob* signature = nullptr;
        ID3DBlob* sig_error = nullptr;
        const HRESULT hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0,
                                                       &signature, &sig_error);
        if (FAILED(hr) || signature == nullptr) {
            std::string text = "D3D12SerializeRootSignature failed: ";
            text += detail::HResultText(static_cast<long>(hr));
            if (sig_error != nullptr) {
                text += ": ";
                text += static_cast<const char*>(sig_error->GetBufferPointer());
                sig_error->Release();
            }
            return FailLocked(error, text);
        }
        auto pipelines = std::make_unique<detail::Pipelines>();
        const HRESULT root_hr = device_->CreateRootSignature(
            0, signature->GetBufferPointer(), signature->GetBufferSize(),
            __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&pipelines->root));
        signature->Release();
        if (sig_error != nullptr) sig_error->Release();
        if (FAILED(root_hr) || pipelines->root == nullptr) {
            return FailLocked(error,
                              "CreateRootSignature failed: " +
                                  detail::HResultText(static_cast<long>(root_hr)));
        }

        // The three programs.  #356: no validator runs here by default - the
        // runtime contract is each program's container hash and the offline
        // batch (dxil_batch.h) is where dxil.dll judges these containers.
        // `BLACKWALL_DXIL_VALIDATE=on` puts the in-process verdict back for one
        // boot while an emitter defect is studied.
        validation_available_ = false;
        validation_passed_ = false;
        validation_error_.clear();
        const bool runtime_validate = dxil::RuntimeDxilValidationEnabled();
        for (uint32_t k = 0; k < 3; ++k) {
            const Program program = static_cast<Program>(k);
            std::vector<uint8_t> dxbc;
            std::string build_error;
            if (!detail::BuildProgramDxbc(program, &dxbc, &build_error)) {
                return FailLocked(error, build_error);
            }
            if (runtime_validate) {
                const dxil::DxilValidationResult validation = dxil::ValidateDxbcContainer(dxbc);
                if (validation.available) {
                    validation_available_ = true;
                    if (!validation.passed) {
                        validation_passed_ = false;
                        validation_error_ = validation.error;
                        std::string text = "dxil.dll rejected the ";
                        text += (k == 0u ? "clamp_ib (u16)"
                                         : k == 1u ? "clamp_ib (u32)" : "copy_vb");
                        text += " program: " + validation.error;
                        return FailLocked(error, text);
                    }
                    validation_passed_ = true;
                }
            }

            D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
            pso_desc.pRootSignature = pipelines->root;
            pso_desc.CS.pShaderBytecode = dxbc.data();
            pso_desc.CS.BytecodeLength = dxbc.size();
            const HRESULT pso_hr = device_->CreateComputePipelineState(
                &pso_desc, __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(&pipelines->programs[k]));
            if (FAILED(pso_hr) || pipelines->programs[k] == nullptr) {
                std::string text = "CreateComputePipelineState failed for the sanitize program: ";
                text += detail::HResultText(static_cast<long>(pso_hr));
                return FailLocked(error, text);
            }
        }

        pipelines_ = std::move(pipelines);
        return true;
    }

    // The console's `clamp_ib`, on the GPU. Reads `index_count` indices of
    // `width` bytes from `source` and writes them to a DEFAULT-heap buffer of
    // the caller's ownership, each clamped to `vertex_count - 1`, as four-byte
    // indices: the width the pass writes is the one the structure build then
    // reads, whatever the source held.
    //
    // `source_state` is the state the caller found the source resource in. It
    // is read as a shader resource and put back in that state afterwards, and a
    // source the caller already has in NON_PIXEL_SHADER_RESOURCE is not
    // transitioned at all. The builder only knows the resource's address, so it
    // cannot verify the state itself: the caller states it. The returned buffer
    // is left in NON_PIXEL_SHADER_RESOURCE, which is a state a structure build
    // may read its geometry from.
    //
    // `vertex_count` must be known. A geometry whose count nobody recorded is
    // refused rather than clamped to a vertex that is not there.
    BufferView ClampIndices(ID3D12GraphicsCommandList4* list, const BufferView& source,
                            IndexWidth width, uint32_t index_count, uint32_t vertex_count,
                            PassStats* stats, std::string* error,
                            D3D12_RESOURCE_STATES source_state = D3D12_RESOURCE_STATE_COMMON) {
        BufferView out{};
        if (stats) *stats = PassStats{};
        if (width == IndexWidth::kNone || index_count == 0) {
            // Nothing to clamp: a geometry without indices is read as its own
            // vertex list, and there is no index a build could walk past.
            if (stats) stats->executed = true;
            return out;
        }
        if (vertex_count == 0) {
            // Clamping to `vertex_count - 1` with no count recorded would write
            // zero for every index: a degenerate triangle list over the title's
            // own, still unsanitized, vertex buffer. Refuse instead, which is
            // what the CPU path does with the same input.
            Fail(error, "the geometry's vertex count is unknown");
            return out;
        }
        // The two-byte program reads the dword that holds two indices, so an
        // odd count reads its last index out of the dword it starts in. A
        // source that ends inside that dword is refused rather than read past
        // the end of the geometry (and possibly past the end of its resource).
        const uint64_t needed =
            (width == IndexWidth::kU16)
                ? ((static_cast<uint64_t>(index_count) * 2ull + 3ull) & ~3ull)
                : static_cast<uint64_t>(index_count) * 4ull;
        if (needed > source.size) {
            Fail(error, "the index buffer ends before the last index's dword");
            return out;
        }
        const Program program =
            (width == IndexWidth::kU16) ? Program::kClampU16 : Program::kClampU32;
        const uint32_t limit = vertex_count - 1u;
        return Dispatch(list, program, source, detail::BufferBytesFor(index_count), index_count,
                        limit, index_count, 0u, source_state, stats, error);
    }

    // The console's `copy_vb`, on the GPU. `stride` is the vertex stride in
    // bytes; the first `position_words` dwords of every vertex are its
    // position in floats, and one whose magnitude is past
    // `kLargestPositionBits` is zeroed. A vertex format whose position is not
    // three floats (`2` for a two-component one) says how many dwords to look
    // at, and `0` moves the vertex untouched. The state contract is the one
    // `ClampIndices` documents, and the copy comes back in
    // NON_PIXEL_SHADER_RESOURCE.
    BufferView CopyVertices(ID3D12GraphicsCommandList4* list, const BufferView& source,
                            uint32_t stride, uint32_t vertex_count, uint32_t position_words,
                            PassStats* stats, std::string* error,
                            D3D12_RESOURCE_STATES source_state = D3D12_RESOURCE_STATE_COMMON) {
        BufferView out{};
        if (stats) *stats = PassStats{};
        if (stride == 0 || vertex_count == 0) {
            if (stats) stats->executed = true;
            return out;
        }
        if ((stride % 4u) != 0u) {
            // The access granularity of the program is a dword, and a vertex
            // stride D3D12 accepts is a multiple of four anyway.
            Fail(error, "the vertex stride is not a multiple of four");
            return out;
        }
        if (position_words > 4u) {
            Fail(error, "a vertex cannot carry more than four position dwords");
            return out;
        }
        const uint64_t words = static_cast<uint64_t>(vertex_count) * (stride / 4u);
        if (words > 0xFFFFFFFFull) {
            // One pass addresses its elements with a dword, so a copy longer
            // than that is split by the caller or refused here.
            Fail(error, "the vertex copy is longer than one pass can address");
            return out;
        }
        if (words * 4ull > source.size) {
            Fail(error, "the vertex buffer is shorter than the copy of it");
            return out;
        }
        return Dispatch(list, Program::kCopyVertices, source, detail::BufferBytesFor(words),
                        static_cast<uint32_t>(words), stride / 4u, static_cast<uint32_t>(words),
                        position_words, source_state, stats, error);
    }

private:
    // Records a failure and answers false; the caller already holds the lock.
    bool FailLocked(std::string* error, const std::string& text) {
        last_error_ = text;
        if (error) *error = text;
        return false;
    }

    // The same, taking the lock: a dispatch reports its failures through here.
    bool Fail(std::string* error, const std::string& text) {
        std::lock_guard<std::mutex> lock(mutex_);
        return FailLocked(error, text);
    }

    // Records one pass: the source transition, the dispatches into a fresh
    // DEFAULT-heap buffer, the UAV barrier behind them, and the transition to
    // the state a structure build reads the geometry in. A pass over more
    // elements than one dispatch may cover runs as several dispatches.
    BufferView Dispatch(ID3D12GraphicsCommandList4* list, Program program,
                        const BufferView& source, uint64_t bytes, uint32_t elements,
                        uint32_t extra, uint32_t reported_elements, uint32_t position_words,
                        D3D12_RESOURCE_STATES source_state, PassStats* stats,
                        std::string* error) {
        BufferView out{};
        if (list == nullptr || !source.valid()) {
            Fail(error, "no command list or no source buffer");
            return out;
        }
        if ((source.offset % 4ull) != 0ull) {
            // Every access here is a dword access from the geometry's base.
            Fail(error, "the geometry does not start dword aligned");
            return out;
        }
        if (source.offset > 0xFFFFFFFFull) {
            // The base is a root constant, and a geometry further into its
            // resource than a dword can address is not one this pass covers.
            Fail(error, "the geometry starts past the addressable range");
            return out;
        }
        if (elements == 0) {
            // A pass over no element has nothing to sanitize and no buffer to
            // write; it is not a failure.
            if (stats) stats->executed = true;
            return out;
        }
        const detail::DispatchPlan plan = detail::PlanDispatches(elements);
        if (plan.dispatches == 0u || plan.thread_groups == 0u) {
            Fail(error, "no dispatch covers the elements");
            return out;
        }
        if (!Prepare(error)) {
            return out;
        }

        ID3D12Resource* destination = CreateDestination(bytes, error);
        if (destination == nullptr) {
            return out;
        }
        ID3D12RootSignature* root = nullptr;
        ID3D12PipelineState* program_state = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pipelines_ == nullptr) {
                FailLocked(error, "the pipelines are not prepared");
                destination->Release();
                return out;
            }
            root = pipelines_->root;
            program_state = pipelines_->programs[static_cast<uint32_t>(program)];
        }

        // The source is read as a shader resource. A source the caller already
        // has in that state needs no barrier at all, and one in any other state
        // is transitioned from the state the caller named and put back in it
        // afterwards, so a title that keeps using the buffer is not left with a
        // resource in a state it did not record. The barriers around the
        // dispatch come from the lifetime layer's plan: the source transition
        // before the commands, then the scoped UAV barrier on the decoded
        // buffer and its transition to the build-read state after them.
        const bool move_source = source_state != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const rt::BarrierPlan barrier_plan =
            rt::PlanBarriers(rt::BarrierPhase::kGeometryDecode, move_source,
                             static_cast<uint32_t>(source_state));
        ID3D12Resource* const barrier_targets[static_cast<size_t>(rt::BarrierTarget::kCount)] = {
            source.resource, destination, nullptr, nullptr};
        if (!EmitPlannedBarriers(list, barrier_plan, false, barrier_targets,
                                 static_cast<size_t>(rt::BarrierTarget::kCount), error)) {
            destination->Release();
            return out;
        }

        list->SetComputeRootSignature(root);
        list->SetPipelineState(program_state);
        list->SetComputeRootShaderResourceView(1, source.resource->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, destination->GetGPUVirtualAddress());
        // No dispatch asks for more thread groups than D3D12 accepts in one
        // dimension, whatever the geometry's size, and each one starts where the
        // one before it stopped. A thread whose element is past the end of the
        // geometry writes nothing, which is what keeps the last dispatch's tail
        // harmless. The dispatches write disjoint dwords and none of them reads
        // the destination, so no barrier is needed between them.
        for (uint32_t d = 0; d < plan.dispatches; ++d) {
            const uint32_t base = d * plan.threads_per_dispatch;
            const uint32_t remaining = elements - base;
            uint32_t groups =
                (remaining + detail::kThreadsPerGroup - 1u) / detail::kThreadsPerGroup;
            if (groups > detail::kMaxThreadGroupsPerDispatch) {
                groups = detail::kMaxThreadGroupsPerDispatch;
            }
            const uint32_t constants[kRootConstantCount] = {
                elements, extra, static_cast<uint32_t>(source.offset), position_words, base, 0u};
            list->SetComputeRoot32BitConstants(0, kRootConstantCount, constants, 0);
            list->Dispatch(groups, 1u, 1u);
        }

        // The decoded buffer's writes are visible to whatever reads it next,
        // and the source goes back to where it was found. Both come from the
        // same plan as the entry barrier.
        if (!EmitPlannedBarriers(list, barrier_plan, true, barrier_targets,
                                 static_cast<size_t>(rt::BarrierTarget::kCount), error)) {
            destination->Release();
            return out;
        }

        out.resource = destination;
        out.size = bytes;
        if (stats) {
            stats->executed = true;
            stats->dispatches = plan.dispatches;
            stats->thread_groups = plan.thread_groups;
            stats->elements = reported_elements;
        }
        return out;
    }

    // A DEFAULT-heap buffer the dispatch writes and the build reads. The
    // caller owns the reference.
    ID3D12Resource* CreateDestination(uint64_t bytes, std::string* error) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ID3D12Resource* out = nullptr;
        const HRESULT hr = device_->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(&out));
        if (FAILED(hr) || out == nullptr) {
            if (out != nullptr) out->Release();
            Fail(error, "CreateCommittedResource failed for the sanitized geometry: " +
                            detail::HResultText(static_cast<long>(hr)));
            return nullptr;
        }
        return out;
    }

    ID3D12Device5* device_ = nullptr;
    mutable std::mutex mutex_;
    std::unique_ptr<detail::Pipelines> pipelines_;
    std::string last_error_;
    bool validation_available_ = false;
    bool validation_passed_ = false;
    std::string validation_error_;
};

}  // namespace blackwall::bvh::gpu

#endif  // _WIN32
