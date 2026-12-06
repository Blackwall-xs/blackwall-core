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
// the PSV0 the runtime reads, and validated with the system `dxil.dll` before
// a pipeline state is created from them, exactly as the shader lifter does for
// the titles' own programs.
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

#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "blackwall/gpu/dxil_bitcode.h"
#include "blackwall/gpu/dxil_validator.h"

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

// The registers of the one root signature both programs share: four root
// constants (`b0`: the element count, the pass's limit or words per vertex,
// the byte the geometry starts at, and how many dwords of a vertex are its
// position), one root SRV (`t0`) and one root UAV (`u0`).
inline constexpr uint32_t kRootConstantCount = 4;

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
    const V thread = mod.EmitCall(entry, thread_id_fn, {mod.I32(93), mod.I32(0)});
    // The pass's two counts, as the one constant row the root signature holds.
    const V params = mod.EmitCall(entry, cbuf_load_fn, {mod.I32(59), cbv, mod.I32(0)});
    const V count = mod.EmitExtract(entry, params, 0);
    const V extra = mod.EmitExtract(entry, params, 1);
    const V source_base = mod.EmitExtract(entry, params, 2);
    const V position_words = mod.EmitExtract(entry, params, 3);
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
        // stride moves. The first three dwords of a vertex are its position in
        // floats, and one that is a NaN or an infinity is zeroed here.
        const V component = mod.EmitBin(body, Bin::URem, thread, extra);
        const V in_position = mod.EmitCmp(body, dxil::pred::kUltI, component, position_words);
        // A NaN or an infinity is not a position: the magnitude of either is at
        // least the infinity's own bit pattern.
        const V magnitude = mod.EmitBin(body, Bin::And, value, mod.I32(0x7FFFFFFFu));
        const V not_finite = mod.EmitCmp(body, dxil::pred::kUgeI, magnitude, mod.I32(0x7F800000u));
        const V scrub = mod.EmitBin(body, Bin::And, in_position, not_finite);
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
// four-byte alignment every raw access here uses.
inline uint64_t BufferBytesFor(uint64_t elements) { return (elements * 4ull + 3ull) & ~3ull; }

}  // namespace detail

// A geometry the title keeps where the CPU cannot read it, recorded by the
// address the builder was given. The builder cannot ask the device which
// resource an address belongs to, so the resource is recorded here when the
// geometry is created: `clamp_ib` and `copy_vb` then have something to read.
//
// `vertex_count` is the number of vertices the geometry indexes. An indexed
// geometry that the CPU cannot read gives the builder no way to learn it by
// looking at the largest index, so the count recorded here is the one the
// clamp holds the indices to; a geometry recorded without it is copied, and
// its indices are left as they are.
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

// The GPU passes of the console builder's geometry sanitization. One of these
// per device: the root signature and the three pipeline states are created
// once, and every geometry of that device reuses them.
class Sanitizer {
public:
    explicit Sanitizer(ID3D12Device5* device) : device_(device) {}
    ~Sanitizer() { Reset(); }
    Sanitizer(const Sanitizer&) = delete;
    Sanitizer& operator=(const Sanitizer&) = delete;

    void Reset() { pipelines_.reset(); }

    bool prepared() const { return pipelines_ != nullptr && pipelines_->root != nullptr; }

    // Whether the system dxil.dll was there to judge the containers.
    bool validation_available() const { return validation_available_; }
    // Whether dxil.dll accepted both containers (false when it was absent).
    bool validation_passed() const { return validation_passed_; }
    const std::string& validation_error() const { return validation_error_; }

    // True when the device can dispatch the programs: every device can run a
    // compute shader, so this is a statement about the pipelines being built.
    bool supported() const { return device_ != nullptr; }

    // Builds the two programs, validates them, and creates the root signature
    // and the pipeline states. Idempotent; a failure is reported in `error`.
    bool Prepare(std::string* error) {
        if (prepared()) return true;
        if (device_ == nullptr) {
            if (error) *error = "no device";
            return false;
        }

        // One root signature for both programs: two root constants, one root
        // SRV and one root UAV. Root descriptors name whole buffers, which is
        // all a raw access needs, and they keep the dispatches free of a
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
            if (error) {
                *error = "D3D12SerializeRootSignature failed";
                if (sig_error) {
                    *error += ": ";
                    *error += static_cast<const char*>(sig_error->GetBufferPointer());
                }
            }
            if (sig_error) sig_error->Release();
            return false;
        }
        auto pipelines = std::make_unique<detail::Pipelines>();
        const HRESULT root_hr =
            device_->CreateRootSignature(0, signature->GetBufferPointer(),
                                         signature->GetBufferSize(),
                                         __uuidof(ID3D12RootSignature),
                                         reinterpret_cast<void**>(&pipelines->root));
        signature->Release();
        if (sig_error) sig_error->Release();
        if (FAILED(root_hr) || pipelines->root == nullptr) {
            if (error) *error = "CreateRootSignature failed";
            return false;
        }

        // The two programs, each validated by dxil.dll when it is installed
        // before a pipeline state is created from it.
        validation_available_ = false;
        validation_passed_ = false;
        validation_error_.clear();
        for (uint32_t k = 0; k < 3; ++k) {
            const Program program = static_cast<Program>(k);
            std::vector<uint8_t> dxbc;
            std::string build_error;
            if (!detail::BuildProgramDxbc(program, &dxbc, &build_error)) {
                if (error) *error = build_error;
                return false;
            }
            const dxil::DxilValidationResult validation = dxil::ValidateDxbcContainer(dxbc);
            if (validation.available) {
                validation_available_ = true;
                if (!validation.passed) {
                    validation_passed_ = false;
                    validation_error_ = validation.error;
                    if (error) {
                        *error = "dxil.dll rejected the ";
                        *error += (k == 0u ? "clamp_ib (u16)" : k == 1u ? "clamp_ib (u32)"
                                                       : "copy_vb");
                        *error += " program: " + validation.error;
                    }
                    return false;
                }
                validation_passed_ = true;
            }

            D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
            pso_desc.pRootSignature = pipelines->root;
            pso_desc.CS.pShaderBytecode = dxbc.data();
            pso_desc.CS.BytecodeLength = dxbc.size();
            const HRESULT pso_hr = device_->CreateComputePipelineState(
                &pso_desc, __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(&pipelines->programs[k]));
            if (FAILED(pso_hr) || pipelines->programs[k] == nullptr) {
                if (error) *error = "CreateComputePipelineState failed for the sanitize program";
                return false;
            }
        }

        pipelines_ = std::move(pipelines);
        return true;
    }

    // The console's `clamp_ib`, on the GPU. Reads `index_count` indices of
    // `width` bytes from `source` and writes them to a DEFAULT-heap buffer of
    // the caller's ownership, each clamped to `vertex_count - 1`, as four-byte
    // indices. `source` must be in NON_PIXEL_SHADER_RESOURCE on entry and is
    // left in that state; the returned buffer is in NON_PIXEL_SHADER_RESOURCE,
    // which is what a structure build reads its geometry from.
    BufferView ClampIndices(ID3D12GraphicsCommandList4* list, const BufferView& source,
                            IndexWidth width, uint32_t index_count, uint32_t vertex_count,
                            PassStats* stats, std::string* error) {
        BufferView out{};
        if (stats) *stats = PassStats{};
        if (width == IndexWidth::kNone || index_count == 0) {
            // Nothing to clamp: a geometry without indices is read as its own
            // vertex list, and there is no index a build could walk past.
            if (stats) stats->executed = true;
            return out;
        }
        if (width == IndexWidth::kU16 && (source.offset % 4ull) != 0ull) {
            // The two-byte program reads the dword that holds two indices, so
            // the index buffer it reads has to start dword aligned.
            if (error) *error = "the two-byte index buffer is not dword aligned";
            return out;
        }
        const Program program =
            (width == IndexWidth::kU16) ? Program::kClampU16 : Program::kClampU32;
        const uint32_t limit = vertex_count ? vertex_count - 1u : 0u;
        return Dispatch(list, program, source, detail::BufferBytesFor(index_count), index_count,
                        limit, index_count, 0u, stats, error);
    }

    // The console's `copy_vb`, on the GPU. `stride` is the vertex stride in
    // bytes; the first `position_words` dwords of every vertex are its
    // position in floats, and one that is not finite is zeroed. A vertex
    // format whose position is not three floats (`2` for a two-component one)
    // says how many dwords to look at, and `0` moves the vertex untouched.
    // The source must be in NON_PIXEL_SHADER_RESOURCE; the copy comes back in
    // that state.
    BufferView CopyVertices(ID3D12GraphicsCommandList4* list, const BufferView& source,
                            uint32_t stride, uint32_t vertex_count, uint32_t position_words,
                            PassStats* stats, std::string* error) {
        BufferView out{};
        if (stats) *stats = PassStats{};
        if (stride == 0 || vertex_count == 0) {
            if (stats) stats->executed = true;
            return out;
        }
        if ((stride % 4u) != 0u) {
            // The access granularity of the program is a dword, and a vertex
            // stride D3D12 accepts is a multiple of four anyway.
            if (error) *error = "the vertex stride is not a multiple of four";
            return out;
        }
        if (position_words > 4u) {
            if (error) *error = "a vertex cannot carry more than four position dwords";
            return out;
        }
        const uint64_t words = static_cast<uint64_t>(vertex_count) * (stride / 4u);
        return Dispatch(list, Program::kCopyVertices, source, detail::BufferBytesFor(words),
                        static_cast<uint32_t>(words), stride / 4u, static_cast<uint32_t>(words),
                        position_words, stats, error);
    }

private:
    // Records one dispatch: the source transition, the dispatch into a fresh
    // DEFAULT-heap buffer, the UAV barrier behind it, and the transition to
    // the state a structure build reads the geometry in.
    BufferView Dispatch(ID3D12GraphicsCommandList4* list, Program program,
                        const BufferView& source, uint64_t bytes, uint32_t elements,
                        uint32_t extra, uint32_t reported_elements, uint32_t position_words,
                        PassStats* stats, std::string* error) {
        BufferView out{};
        if (list == nullptr || !source.valid()) {
            if (error) *error = "no command list or no source buffer";
            return out;
        }
        if (source.offset > 0xFFFFFFFFull) {
            // The base is a root constant, and a geometry further into its
            // resource than a dword can address is not one this pass covers.
            if (error) *error = "the geometry starts past the addressable range";
            return out;
        }
        if (!Prepare(error)) {
            return out;
        }

        ID3D12Resource* destination = CreateDestination(bytes, error);
        if (destination == nullptr) {
            return out;
        }

        const uint32_t groups = (elements + 63u) / 64u;
        D3D12_RESOURCE_BARRIER to_srv{};
        to_srv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_srv.Transition.pResource = source.resource;
        to_srv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_srv.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        to_srv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        list->ResourceBarrier(1, &to_srv);

        list->SetComputeRootSignature(pipelines_->root);
        list->SetPipelineState(pipelines_->programs[static_cast<uint32_t>(program)]);
        const uint32_t constants[kRootConstantCount] = {
            elements, extra, static_cast<uint32_t>(source.offset), position_words};
        list->SetComputeRoot32BitConstants(0, kRootConstantCount, constants, 0);
        list->SetComputeRootShaderResourceView(1, source.resource->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, destination->GetGPUVirtualAddress());
        list->Dispatch(groups, 1, 1);

        // The dispatch's writes are visible to whatever reads the buffer next.
        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = destination;
        list->ResourceBarrier(1, &uav);

        D3D12_RESOURCE_BARRIER to_geometry{};
        to_geometry.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_geometry.Transition.pResource = destination;
        to_geometry.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_geometry.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        to_geometry.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        list->ResourceBarrier(1, &to_geometry);

        // The source goes back to where it was found, so a title that keeps
        // using it is not left with a resource in a state it did not record.
        D3D12_RESOURCE_BARRIER back{};
        back.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        back.Transition.pResource = source.resource;
        back.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        back.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        back.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        list->ResourceBarrier(1, &back);

        out.resource = destination;
        out.size = bytes;
        if (stats) {
            stats->executed = true;
            stats->dispatches = 1;
            stats->thread_groups = groups;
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
            if (error) *error = "CreateCommittedResource failed for the sanitized geometry";
            return nullptr;
        }
        return out;
    }

    ID3D12Device5* device_ = nullptr;
    std::unique_ptr<detail::Pipelines> pipelines_;
    bool validation_available_ = false;
    bool validation_passed_ = false;
    std::string validation_error_;
};

}  // namespace blackwall::bvh::gpu

#endif  // _WIN32
