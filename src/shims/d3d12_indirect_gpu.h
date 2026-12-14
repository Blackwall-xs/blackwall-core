// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The GPU side of the indirect argument clamping (stage D3).
//
// The console's arguments are in memory both sides see, so a call to
// `ExecuteIndirect` can have its records bounded by the CPU where they lie
// (`blackwall::gpu::ClampIndirectArguments`). A title that has a compute shader
// write its arguments keeps them in a heap the host's CPU cannot map: mapping
// that memory is exactly what D3D12 refuses, and forwarding the records
// unbounded leaves a count the driver will act on, which is a device removal
// rather than a bad frame. This header holds the same bounds as a compute
// dispatch instead: the record set is copied into a DEFAULT-heap scratch of our
// own, a dispatch rewrites the words that are counts to what
// `blackwall::gpu::PlanIndirectClamp` says they may hold, and the clamped copy
// is what `ExecuteIndirect` is then handed.
//
// Only the words the plan names are written. The copy carries everything else -
// the root constants a title puts ahead of a draw, a vertex buffer view, the
// start index a draw reads - so a multi-argument command signature passes
// through the pass with its constant words exactly as the title's shader wrote
// them.
//
// The program is not compiled from a source language. It is assembled as DXIL
// bitcode by the module builder this tree already has
// (`include/blackwall/gpu/dxil_bitcode.h`), wrapped into a DXBC container with
// the PSV0 the runtime reads, and validated with the system `dxil.dll` before a
// pipeline state is created from it, exactly as the shader lifter and the
// geometry sanitizer do.
//
// Why a header and not a source file: two builds need this code. The shim DLL
// runs the pass for a title, and `tests/test_d3d12_gpu_indirect_clamp.cpp`
// drives it against a live device to prove the dispatch runs and the bounds
// hold, so the definitions are inline here and included by both rather than
// duplicated or exported across a DLL boundary that the console's own
// `ExecuteIndirect` slot does not have.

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
#include <vector>

#include "blackwall/gpu/coherence.h"
#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"

namespace blackwall::indirect::gpu {

// The root constants the program reads, in dwords. Four rows of four:
//
//   row 0: the records to clamp, the bytes of one record, the byte the source
//          set starts at, the byte the copy of it sits at;
//   row 1: how many words are clamped, and the record this dispatch starts at;
//   row 2: where each clamped word sits, in dwords from the start of a record;
//   row 3: the largest value each of those words may hold.
//
// The row split is the one `dx.types.CBufRet.i32` reads: a program loads one
// four-dword row at a time.
inline constexpr uint32_t kRootConstantDwords = 16;
inline constexpr uint32_t kRootConstantRow0 = 0;
inline constexpr uint32_t kRootConstantRow1 = 1;
inline constexpr uint32_t kRootConstantRow2 = 2;
inline constexpr uint32_t kRootConstantRow3 = 3;

// The threads one group of the program runs (`numthreads(64, 1, 1)`). The
// record a thread clamps is its place in the dispatch, so this is the unit a
// dispatch's coverage is measured in.
inline constexpr uint32_t kThreadsPerGroup = blackwall::gpu::kIndirectClampThreadsPerGroup;

// What one clamping pass did, so a caller - and a test - can tell a pass that
// ran from a pass that was skipped.
struct PassStats {
    bool executed = false;   // a dispatch was recorded
    uint32_t dispatches = 0; // compute dispatches issued
    uint32_t thread_groups = 0;
    uint32_t records = 0;  // command records covered
    bool count_clamped = false;
    uint64_t scratch_bytes = 0;
};

// A scratch the passes write and `ExecuteIndirect` then reads.
//
// It is grown rather than reallocated per call, and a buffer that is replaced is
// freed only once nothing can be reading it. `state` is the state the last pass
// left the resource in, so the next pass knows what to transition from.
struct Scratch {
    ID3D12Resource* resource = nullptr;
    uint64_t size = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

// What one call has to clamp. The source states are the ones the caller found
// the resources in; they are put back the same way, so a title that keeps using
// its buffers is not left with a resource in a state it did not record.
struct ClampRequest {
    ID3D12Resource* arguments = nullptr;
    uint64_t argument_offset = 0;
    D3D12_RESOURCE_STATES argument_state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;

    // The count word, when the call clamps one. A null `count` is a call whose
    // command count is the `MaxCommandCount` the title passed, which needs no
    // bound of its own.
    ID3D12Resource* count = nullptr;
    uint64_t count_offset = 0;
    D3D12_RESOURCE_STATES count_state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    uint32_t count_limit = 0;
};

// Where in the scratch the clamped count word sits: straight after the clamped
// records, which is the byte `ExecuteIndirect` is given as the count offset.
inline uint64_t CountScratchOffset(const blackwall::gpu::IndirectClampPlan& plan) {
    return plan.argument_bytes;
}

// The arguments one command signature names, as the pass reads them. A signature
// naming more arguments than `max_arguments`, or one naming an argument kind this
// walk has no rule for, is not recorded in part: `out_count` is left at zero, so
// the command list forwards the call whole rather than bounding the arguments it
// happened to read before the walk stopped.
inline bool RecordSignatureArguments(const D3D12_INDIRECT_ARGUMENT_DESC* descs,
                                     uint32_t count,
                                     blackwall::gpu::IndirectArgumentDesc* out,
                                     uint32_t max_arguments,
                                     uint32_t* out_count) {
    if (out_count) *out_count = 0;
    if (descs == nullptr || out == nullptr || max_arguments == 0) return false;
    if (count > max_arguments) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const D3D12_INDIRECT_ARGUMENT_DESC& arg = descs[i];
        blackwall::gpu::IndirectArgumentDesc desc{};
        switch (arg.Type) {
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
                desc.type = blackwall::gpu::IndirectArgument::kDraw;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
                desc.type = blackwall::gpu::IndirectArgument::kDrawIndexed;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
                desc.type = blackwall::gpu::IndirectArgument::kDispatch;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
                desc.type = blackwall::gpu::IndirectArgument::kDispatchMesh;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                desc.type = blackwall::gpu::IndirectArgument::kVertexBufferView;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
                desc.type = blackwall::gpu::IndirectArgument::kIndexBufferView;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
                desc.type = blackwall::gpu::IndirectArgument::kConstant;
                desc.constant_dwords = arg.Constant.Num32BitValuesToSet;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
                desc.type = blackwall::gpu::IndirectArgument::kConstantBufferView;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
                desc.type = blackwall::gpu::IndirectArgument::kShaderResourceView;
                break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
                desc.type = blackwall::gpu::IndirectArgument::kUnorderedAccessView;
                break;
            default:
                // A kind the pass has no rule for: the whole signature is refused
                // rather than bounded by a rule written for another one.
                return false;
        }
        out[i] = desc;
    }
    if (out_count) *out_count = count;
    return true;
}

namespace detail {

// The clamp program's DXIL, assembled from the module builder. One thread
// clamps one record: it reads each word the plan names out of the source and
// writes the bounded value into the copy, leaving every other word of the
// record to the copy that was made before it ran.
inline bool BuildClampProgramDxbc(std::vector<uint8_t>* out_dxbc, std::string* error) {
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
    const Ty res_ret_ty =
        mod.NamedStruct("dx.types.ResRet.i32", {i32_t, i32_t, i32_t, i32_t, i32_t});
    const Ty cbuf_ret_ty = mod.NamedStruct("dx.types.CBufRet.i32", {i32_t, i32_t, i32_t, i32_t});

    // The integer and handle intrinsics of DXIL 1.2: the thread's place in the
    // dispatch (its group and its lane), the three handles the root signature
    // hands the program, the constant rows that carry the plan, and the raw
    // accesses the record is read and written with.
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
    const V group_id_fn = mod.Function("dx.op.groupId.i32", thread_id_ty, Attr::ReadNone, false);
    const V create_handle_fn =
        mod.Function("dx.op.createHandle", create_handle_ty, Attr::ReadOnly, false);
    const V cbuf_load_fn =
        mod.Function("dx.op.cbufferLoadLegacy.i32", cbuf_load_ty, Attr::ReadOnly, false);
    const V raw_load_fn =
        mod.Function("dx.op.rawBufferLoad.i32", raw_load_ty, Attr::ReadOnly, false);
    const V raw_store_fn =
        mod.Function("dx.op.rawBufferStore.i32", raw_store_ty, Attr::NoUnwind, false);

    const V undef_i32 = mod.Undef(i32_t);

    // The entry block reads the plan and decides whether this thread's record is
    // inside the set at all. A thread past the end of the set writes nothing,
    // which is what keeps the last dispatch's tail harmless.
    const size_t entry = mod.NewBlock();
    const size_t exit = mod.NewBlock();

    const V uav = mod.EmitCall(entry, create_handle_fn,
                               {mod.I32(57), mod.I8(1), mod.I32(0), mod.I32(0), mod.Bool(false)});
    const V srv = mod.EmitCall(entry, create_handle_fn,
                               {mod.I32(57), mod.I8(0), mod.I32(0), mod.I32(0), mod.Bool(false)});
    const V cbv = mod.EmitCall(entry, create_handle_fn,
                               {mod.I32(57), mod.I8(2), mod.I32(0), mod.I32(0), mod.Bool(false)});

    const V lane = mod.EmitCall(entry, thread_id_fn, {mod.I32(93), mod.I32(0)});
    const V group = mod.EmitCall(entry, group_id_fn, {mod.I32(94), mod.I32(0)});

    const V row0 = mod.EmitCall(entry, cbuf_load_fn, {mod.I32(59), cbv, mod.I32(kRootConstantRow0)});
    const V record_count = mod.EmitExtract(entry, row0, 0);
    const V stride = mod.EmitExtract(entry, row0, 1);
    const V source_base = mod.EmitExtract(entry, row0, 2);
    const V dest_base = mod.EmitExtract(entry, row0, 3);

    const V row1 = mod.EmitCall(entry, cbuf_load_fn, {mod.I32(59), cbv, mod.I32(kRootConstantRow1)});
    const V site_count = mod.EmitExtract(entry, row1, 0);
    const V record_base = mod.EmitExtract(entry, row1, 1);

    // The record this thread owns: its place in the dispatch, moved forward by
    // what the dispatches before it covered.
    const V flat = mod.EmitBin(
        entry, Bin::Add, mod.EmitBin(entry, Bin::Mul, group, mod.I32(kThreadsPerGroup)), lane);
    const V record = mod.EmitBin(entry, Bin::Add, flat, record_base);
    const V in_range = mod.EmitCmp(entry, dxil::pred::kUltI, record, record_count);

    // The two rows the sites come from are read once, outside any guard: an
    // unused site's offset and limit are still well defined values, so the
    // blocks below are control flow and not a test of what a constant holds.
    const V row2 = mod.EmitCall(entry, cbuf_load_fn, {mod.I32(59), cbv, mod.I32(kRootConstantRow2)});
    const V row3 = mod.EmitCall(entry, cbuf_load_fn, {mod.I32(59), cbv, mod.I32(kRootConstantRow3)});

    // The byte a dword of this record sits at, in the source and in the copy.
    const V record_bytes = mod.EmitBin(entry, Bin::Mul, record, stride);
    const V source_record = mod.EmitBin(entry, Bin::Add, source_base, record_bytes);
    const V dest_record = mod.EmitBin(entry, Bin::Add, dest_base, record_bytes);

    // Only the words the plan names are bounded; every other byte of the copy is
    // what the copy already put there, or what the title's own commands gave it.
    constexpr uint32_t kSites = blackwall::gpu::kIndirectClampSiteCount;
    size_t test_blocks[kSites];
    size_t body_blocks[kSites];
    for (uint32_t k = 0; k < kSites; ++k) {
        test_blocks[k] = mod.NewBlock();
        body_blocks[k] = mod.NewBlock();
    }

    mod.Terminate(entry, dxil::Term::CondBr(in_range, test_blocks[0], exit));

    for (uint32_t k = 0; k < kSites; ++k) {
        const size_t test = test_blocks[k];
        const size_t body = body_blocks[k];
        // The next block of the chain: the next site's test, or the exit when
        // this was the last one the program can serve.
        const size_t next = (k + 1u < kSites) ? test_blocks[k + 1u] : exit;

        // A site the plan does not name is skipped: a record of a draw has two
        // and a record of a mesh dispatch three, and the rest of the chain is
        // not part of either.
        const V has_site = mod.EmitCmp(test, dxil::pred::kUltI, mod.I32(k), site_count);
        mod.Terminate(test, dxil::Term::CondBr(has_site, body, next));

        const V offset = mod.EmitExtract(body, row2, k);
        const V limit = mod.EmitExtract(body, row3, k);
        const V word_at = mod.EmitBin(body, Bin::Shl, offset, mod.I32(2));

        const V loaded =
            mod.EmitCall(body, raw_load_fn,
                         {mod.I32(139), srv, mod.EmitBin(body, Bin::Add, source_record, word_at),
                          undef_i32, mod.I8(0xF), mod.I32(4)});
        const V value = mod.EmitExtract(body, loaded, 0);
        // A count past its bound would have the hardware read past the buffer it
        // names, so it is written as the bound itself.
        const V in_bounds = mod.EmitCmp(body, dxil::pred::kUleI, value, limit);
        const V clamped = mod.EmitSelect(body, in_bounds, value, limit);
        // One dword is stored: the mask selects the low dword and the other
        // three values stay undefined, which is the pair dxil.dll insists on.
        mod.EmitCall(body, raw_store_fn,
                     {mod.I32(140), uav, mod.EmitBin(body, Bin::Add, dest_record, word_at),
                      undef_i32, clamped, undef_i32, undef_i32, undef_i32, mod.I8(1), mod.I32(4)});
        mod.Terminate(body, dxil::Term::Br(next));
    }

    mod.Terminate(exit, dxil::Term::Ret());

    // ---- The module metadata the runtime and dxil.dll read ----
    //
    // Shader model 6.2 is the lowest that has the raw buffer accesses above.
    const Md version = mod.MdNode({mod.MdValue(mod.I32(1)), mod.MdValue(mod.I32(2))});
    mod.NamedMd("dx.version", {version});
    const Md valver = mod.MdNode({mod.MdValue(mod.I32(1)), mod.MdValue(mod.I32(8))});
    mod.NamedMd("dx.valver", {valver});
    const Md sm =
        mod.MdNode({mod.MdStr("cs"), mod.MdValue(mod.I32(6)), mod.MdValue(mod.I32(2))});
    mod.NamedMd("dx.shaderModel", {sm});

    auto md_i32 = [&](uint32_t v) -> Md { return mod.MdValue(mod.I32(v)); };
    auto md_bool = [&](bool v) -> Md { return mod.MdValue(mod.Bool(v)); };
    const Md empty_str = mod.MdStr("");

    // `dx.resources` names the three bindings by their place in their class
    // list: one raw SRV, one raw UAV, and the constant buffer the plan comes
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
                                   md_i32(4u * kRootConstantDwords), std::nullopt});
    const Md res_node =
        mod.MdNode({mod.MdNode({srv_rec}), mod.MdNode({uav_rec}), mod.MdNode({cbv_rec}),
                    std::nullopt});
    mod.NamedMd("dx.resources", {res_node});

    // The entry's properties: the shader writes a UAV (feature bit 4) and runs
    // 64 threads to a group.
    const Md props = mod.MdNode({md_i32(0), md_i32(1u << 4), md_i32(4),
                                 mod.MdNode({md_i32(kThreadsPerGroup), md_i32(1), md_i32(1)})});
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
    psv.threads = {kThreadsPerGroup, 1u, 1u};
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

// The resources one prepared clamping pass is built from.
struct Pipelines {
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* program = nullptr;

    ~Pipelines() {
        if (program) program->Release();
        program = nullptr;
        if (root) root->Release();
        root = nullptr;
    }
};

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

// The GPU clamping pass of one device.
//
// One of these per `ID3D12Device`: the root signature and the pipeline state are
// created once for the device that made them and every `ExecuteIndirect` of that
// device reuses them. D3D12 objects belong to the device that created them, so a
// second device needs a second one of these, and `Prepare` takes the class's
// lock so two threads of one title can ask the same device for its pipelines at
// once without building them twice.
class Clamper {
public:
    explicit Clamper(ID3D12Device* device) : device_(device) {}
    ~Clamper() { Reset(); }
    Clamper(const Clamper&) = delete;
    Clamper& operator=(const Clamper&) = delete;

    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        pipelines_.reset();
    }

    bool prepared() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return pipelines_ != nullptr && pipelines_->root != nullptr;
    }

    bool supported() const { return device_ != nullptr; }

    // Whether the system dxil.dll was there to judge the container, and whether
    // it accepted it. Meaningful once `Prepare` has returned true.
    bool validation_available() const { return validation_available_; }
    bool validation_passed() const { return validation_passed_; }
    const std::string& validation_error() const { return validation_error_; }

    // Why the last `Prepare` or pass failed: the HRESULT and the system's own
    // description of it, the dxil.dll rejection, or the plan the pass refused.
    std::string last_error() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_error_;
    }

    // Builds the program, validates it, and creates the root signature and the
    // pipeline state. Idempotent, and safe to call from more than one thread:
    // the first caller builds them, the others wait and take its result.
    bool Prepare(std::string* error) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pipelines_ != nullptr && pipelines_->root != nullptr) return true;
        if (device_ == nullptr) return FailLocked(error, "no device");

        // One root signature: four root constant rows, one root SRV and one root
        // UAV. Root descriptors name whole buffers, which is all a raw access
        // needs, and they keep the pass free of a descriptor heap - the title's
        // own heaps are not ours to disturb.
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = kRootConstantDwords;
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
        // The clamping is compute work: no graphics stage reads a root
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
            return FailLocked(error, "CreateRootSignature failed: " +
                                         detail::HResultText(static_cast<long>(root_hr)));
        }

        // The program, validated by dxil.dll when it is installed before a
        // pipeline state is created from it.
        validation_available_ = false;
        validation_passed_ = false;
        validation_error_.clear();
        std::vector<uint8_t> dxbc;
        std::string build_error;
        if (!detail::BuildClampProgramDxbc(&dxbc, &build_error)) {
            return FailLocked(error, build_error);
        }
        // #356: no validator on this path by default.  The program is one this
        // shim emitted, and the runtime contract is its container hash; the
        // offline batch (dxil_batch.h) is where dxil.dll judges such a module.
        // `BLACKWALL_DXIL_VALIDATE=on` puts the in-process verdict back.
        if (dxil::RuntimeDxilValidationEnabled()) {
            const dxil::DxilValidationResult validation = dxil::ValidateDxbcContainer(dxbc);
            if (validation.available) {
                validation_available_ = true;
                if (!validation.passed) {
                    validation_error_ = validation.error;
                    return FailLocked(error, "dxil.dll rejected the indirect clamp program: " +
                                                 validation.error);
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
            reinterpret_cast<void**>(&pipelines->program));
        if (FAILED(pso_hr) || pipelines->program == nullptr) {
            return FailLocked(
                error, "CreateComputePipelineState failed for the indirect clamp program: " +
                           detail::HResultText(static_cast<long>(pso_hr)));
        }

        pipelines_ = std::move(pipelines);
        return true;
    }

    // Grows `scratch` to hold `bytes`, creating a DEFAULT-heap buffer the first
    // time and reusing it while it is large enough. A buffer replaced here is
    // never freed: the caller keeps it until the last command list that wrote it
    // has run, which is what makes the reuse safe.
    ID3D12Resource* EnsureScratch(Scratch* scratch, uint64_t bytes, ID3D12Resource** out_replaced,
                                  std::string* error) {
        if (out_replaced) *out_replaced = nullptr;
        if (scratch == nullptr) return nullptr;
        if (scratch->resource != nullptr && scratch->size >= bytes) return scratch->resource;
        if (device_ == nullptr) {
            Fail(error, "no device");
            return nullptr;
        }
        // The bytes of one record set and the count word, rounded up so the
        // count's dword is inside the buffer.
        const uint64_t width = (bytes + 3ull) & ~3ull;
        if (width == 0) {
            Fail(error, "a clamping pass needs a scratch of at least one dword");
            return nullptr;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = width;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ID3D12Resource* created = nullptr;
        const HRESULT hr = device_->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(&created));
        if (FAILED(hr) || created == nullptr) {
            Fail(error, "CreateCommittedResource failed for the indirect scratch: " +
                            detail::HResultText(static_cast<long>(hr)));
            return nullptr;
        }
        // The buffer it replaces is handed back rather than freed: a recorded
        // pass may still be reading it, and the caller owns it until no command
        // list can be.
        if (out_replaced) *out_replaced = scratch->resource;
        scratch->resource = created;
        scratch->size = width;
        scratch->state = D3D12_RESOURCE_STATE_COMMON;
        return created;
    }

    // Records one clamping pass: the copy of the record set into `scratch`, the
    // dispatch that rewrites its counts, the UAV barrier behind that dispatch,
    // and the transitions that leave the scratch where `ExecuteIndirect` reads
    // it and the title's own resources where the title left them.
    //
    // The caller states the state it found the argument and count buffers in;
    // the pass puts them back exactly there. A buffer already in
    // NON_PIXEL_SHADER_RESOURCE is not transitioned at all.
    bool Clamp(ID3D12GraphicsCommandList* list, const ClampRequest& request,
               const blackwall::gpu::IndirectClampPlan& plan, Scratch* scratch,
               ID3D12Resource** out_replaced, PassStats* stats, std::string* error) {
        if (stats) *stats = PassStats{};
        if (list == nullptr || request.arguments == nullptr) {
            Fail(error, "no command list or no argument buffer");
            return false;
        }
        if (plan.site_count == 0 || plan.commands == 0 || plan.argument_bytes == 0) {
            Fail(error, "the plan names nothing to clamp");
            return false;
        }
        if (plan.site_count > blackwall::gpu::kIndirectClampSiteCount) {
            Fail(error, "the plan names more clamped words than the program serves");
            return false;
        }
        // Every address the program is given is a root constant, which is a
        // dword, so a buffer or a copy further into its resource than that can
        // address is refused rather than truncated into the wrong record.
        if (request.argument_offset > 0xFFFFFFFFull || request.count_offset > 0xFFFFFFFFull ||
            plan.argument_bytes > 0xFFFFFFFFull) {
            Fail(error, "an indirect argument offset is past the addressable range");
            return false;
        }
        if (request.count != nullptr && request.count_limit == 0) {
            Fail(error, "a clamped count buffer needs a bound");
            return false;
        }
        // The pass copies out of the title's own buffers, so each one has to hold
        // what is read from it. A record set or a count word that runs past the
        // end of its buffer is refused here, before a barrier or a copy is
        // recorded, rather than left for the debug layer to report as a corrupt
        // copy or the GPU to read out of bounds. The differences are taken the
        // overflow-safe way round, and the count word is held to a dword boundary
        // because a copy of it starts where it lies.
        {
            const D3D12_RESOURCE_DESC argument_desc = request.arguments->GetDesc();
            if (argument_desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                request.argument_offset > argument_desc.Width ||
                plan.argument_bytes > argument_desc.Width - request.argument_offset) {
                Fail(error, "the argument buffer does not hold the record set");
                return false;
            }
            if (request.count != nullptr) {
                const D3D12_RESOURCE_DESC count_desc = request.count->GetDesc();
                if (count_desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                    (request.count_offset & 3ull) != 0ull ||
                    request.count_offset > count_desc.Width ||
                    4ull > count_desc.Width - request.count_offset) {
                    Fail(error, "the count buffer does not hold the count word");
                    return false;
                }
            }
        }
        // The count word, when there is one, is copied behind the records it
        // belongs to so one scratch holds everything the call needs.
        const uint64_t count_scratch_offset = CountScratchOffset(plan);
        const uint64_t needed = plan.argument_bytes + (request.count != nullptr ? 4ull : 0ull);
        if (EnsureScratch(scratch, needed, out_replaced, error) == nullptr) {
            return false;
        }
        if (!Prepare(error)) {
            return false;
        }
        ID3D12RootSignature* root = nullptr;
        ID3D12PipelineState* program = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pipelines_ == nullptr) {
                FailLocked(error, "the pipelines are not prepared");
                return false;
            }
            root = pipelines_->root;
            program = pipelines_->program;
        }

        const bool clamp_count = request.count != nullptr;

        // 1. The record set and the count word are read as copy sources, and the
        //    scratch becomes the copy destination.
        D3D12_RESOURCE_BARRIER to_copy[3]{};
        UINT to_copy_count = 0;
        const D3D12_RESOURCE_STATES argument_state = request.argument_state;
        const bool move_arguments = argument_state != D3D12_RESOURCE_STATE_COPY_SOURCE;
        if (move_arguments) {
            to_copy[to_copy_count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            to_copy[to_copy_count].Transition.pResource = request.arguments;
            to_copy[to_copy_count].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            to_copy[to_copy_count].Transition.StateBefore = argument_state;
            to_copy[to_copy_count].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            ++to_copy_count;
        }
        const D3D12_RESOURCE_STATES count_state = request.count_state;
        const bool move_count =
            clamp_count && count_state != D3D12_RESOURCE_STATE_COPY_SOURCE;
        if (clamp_count) {
            to_copy[to_copy_count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            to_copy[to_copy_count].Transition.pResource = request.count;
            to_copy[to_copy_count].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            if (move_count) {
                to_copy[to_copy_count].Transition.StateBefore = count_state;
            } else {
                to_copy[to_copy_count].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            }
            to_copy[to_copy_count].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            ++to_copy_count;
        }
        to_copy[to_copy_count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy[to_copy_count].Transition.pResource = scratch->resource;
        to_copy[to_copy_count].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_copy[to_copy_count].Transition.StateBefore = scratch->state;
        to_copy[to_copy_count].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        ++to_copy_count;
        // A barrier whose before and after are the same is one the debug layer
        // refuses, so the list is built without one.
        std::vector<D3D12_RESOURCE_BARRIER> barriers;
        barriers.reserve(to_copy_count);
        for (UINT i = 0; i < to_copy_count; ++i) {
            if (to_copy[i].Transition.StateBefore != to_copy[i].Transition.StateAfter) {
                barriers.push_back(to_copy[i]);
            }
        }
        if (!barriers.empty()) list->ResourceBarrier(static_cast<UINT>(barriers.size()),
                                                    barriers.data());

        // 2. The copy itself. It carries every byte of every record, which is
        //    what keeps the words the plan does not name exactly as the title's
        //    shader wrote them.
        list->CopyBufferRegion(scratch->resource, 0, request.arguments, request.argument_offset,
                               plan.argument_bytes);
        if (clamp_count) {
            list->CopyBufferRegion(scratch->resource, count_scratch_offset, request.count,
                                   request.count_offset, 4u);
        }

        // 3. The reads become shader reads and the scratch becomes a UAV.
        barriers.clear();
        auto add_transition = [&barriers](ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                          D3D12_RESOURCE_STATES after) {
            if (before == after || resource == nullptr) return;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = resource;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = before;
            b.Transition.StateAfter = after;
            barriers.push_back(b);
        };
        add_transition(request.arguments, D3D12_RESOURCE_STATE_COPY_SOURCE,
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (clamp_count) {
            add_transition(request.count, D3D12_RESOURCE_STATE_COPY_SOURCE,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        add_transition(scratch->resource, D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!barriers.empty()) list->ResourceBarrier(static_cast<UINT>(barriers.size()),
                                                    barriers.data());
        scratch->state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        // 4. The dispatch over the records, and then the count word after them.
        const blackwall::gpu::IndirectClampDispatches dispatch_plan =
            blackwall::gpu::PlanIndirectClampDispatches(plan.commands);
        if (dispatch_plan.dispatches == 0) {
            Fail(error, "no dispatch covers the records");
            return false;
        }
        list->SetComputeRootSignature(root);
        list->SetPipelineState(program);
        list->SetComputeRootShaderResourceView(1, request.arguments->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, scratch->resource->GetGPUVirtualAddress());

        uint32_t constants[kRootConstantDwords] = {};
        constants[0] = plan.commands;
        constants[1] = plan.stride;
        constants[2] = static_cast<uint32_t>(request.argument_offset);
        constants[3] = 0u;
        constants[4] = plan.site_count;
        for (uint32_t k = 0; k < blackwall::gpu::kIndirectClampSiteCount; ++k) {
            constants[8u + k] = plan.sites[k].offset_dwords;
            constants[12u + k] = plan.sites[k].limit;
        }
        for (uint32_t d = 0; d < dispatch_plan.dispatches; ++d) {
            const uint32_t base = d * dispatch_plan.records_per_dispatch;
            constants[5] = base;
            list->SetComputeRoot32BitConstants(0, kRootConstantDwords, constants, 0);
            list->Dispatch(dispatch_plan.thread_groups, 1u, 1u);
        }

        // 5. The count word, when the call reads one. It is one record of one
        //    dword, so one group of one thread covers it.
        uint32_t count_dispatches = 0;
        if (clamp_count) {
            blackwall::gpu::IndirectCountClampPlan count_plan{};
            const blackwall::Status st =
                blackwall::gpu::PlanIndirectCountClamp(plan.commands, count_plan);
            if (!st.ok()) {
                Fail(error, st.message);
                return false;
            }
            list->SetComputeRootShaderResourceView(1, request.count->GetGPUVirtualAddress());
            uint32_t count_constants[kRootConstantDwords] = {};
            count_constants[0] = 1u;
            count_constants[1] = 4u;
            count_constants[2] = static_cast<uint32_t>(request.count_offset);
            count_constants[3] = static_cast<uint32_t>(count_scratch_offset);
            count_constants[4] = 1u;
            count_constants[8] = 0u;
            count_constants[12] = count_plan.limit;
            list->SetComputeRoot32BitConstants(0, kRootConstantDwords, count_constants, 0);
            list->Dispatch(1u, 1u, 1u);
            ++count_dispatches;
        }

        // 6. The writes are visible to whatever reads the scratch next, and the
        //    scratch is left in the state `ExecuteIndirect` reads a record set
        //    from.
        D3D12_RESOURCE_BARRIER after{};
        after.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        after.UAV.pResource = scratch->resource;
        list->ResourceBarrier(1, &after);

        barriers.clear();
        add_transition(scratch->resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        // The title's buffers go back to the states the caller found them in.
        add_transition(request.arguments, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       argument_state);
        if (clamp_count) {
            add_transition(request.count, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                           count_state);
        }
        if (!barriers.empty()) list->ResourceBarrier(static_cast<UINT>(barriers.size()),
                                                    barriers.data());
        scratch->state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;

        if (stats) {
            stats->executed = true;
            stats->dispatches = dispatch_plan.dispatches + count_dispatches;
            stats->thread_groups = dispatch_plan.thread_groups;
            stats->records = plan.commands;
            stats->count_clamped = clamp_count;
            stats->scratch_bytes = scratch->size;
        }
        return true;
    }

private:
    bool FailLocked(std::string* error, const std::string& text) {
        last_error_ = text;
        if (error) *error = text;
        return false;
    }

    bool Fail(std::string* error, const std::string& text) {
        std::lock_guard<std::mutex> lock(mutex_);
        return FailLocked(error, text);
    }

    ID3D12Device* device_ = nullptr;
    mutable std::mutex mutex_;
    std::unique_ptr<detail::Pipelines> pipelines_;
    std::string last_error_;
    bool validation_available_ = false;
    bool validation_passed_ = false;
    std::string validation_error_;
};

}  // namespace blackwall::indirect::gpu

#endif  // _WIN32
