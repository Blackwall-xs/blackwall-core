// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tier 3, issue #96 - the per-device spill arena of a lifted compute program.
//
// The RDNA2 lifter gives the console's `scratch_*` register spills a UAV of
// their own, at register 1 of the UAV class, and nothing else: the buffer those
// accesses name only exists once the runtime allocates it and binds it at that
// register. This test is the live half of that work.
//
// Three synthetic devices run lifted console compute programs, on the discrete
// adapter (WARP with `BLACKWALL_PREFER_WARP=1`), with the debug layer on:
//
// A host that answers no 32-lane wave - the software adapter a CI runner has
// reports four - refuses a console compute program outright, so the live half
// below is skipped rather than failed there: the lowering half needs no device
// and runs everywhere.
//
//   A. stores a value into the spill arena, loads it back out of the arena and
//      writes it to the title's own UAV at register 0, which the CPU can read;
//   B. only loads from the arena and writes what it read to the same UAV;
//   C. the same store as A, against a root signature that already reaches UAV
//      register 1, where the arena has nowhere to go.
//
// A proves the arena is real memory the shader round-trips through, and A then B
// on the same device proves the arena keeps what one dispatch left for the next
// one. B alone on a second device proves the arena is per device: it starts from
// a zeroed buffer rather than seeing what the first device wrote. C is the
// negative control - a state that spills with nowhere to spill is a fault on the
// GPU, so the dispatch is refused and counted instead of run, and the title's
// UAV never sees the value. Every run that does go through must report the
// binding through `D3D12XboxGetSpillArenaStats` and leave `ID3D12InfoQueue`
// empty.

#define _CRT_SECURE_NO_WARNINGS

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <d3d12.h>

#include "skip_report.h"
#include "blackwall/gpu/d3d12_core_probe.h"
#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/shader_ir.h"

namespace {

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_d3d12_spill_arena] FAILED: " #cond " at line "  \
                      << __LINE__ << "\n";                                      \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#define SX_REQUIRE(cond)                                                        \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_d3d12_spill_arena] FAILED: " #cond " at line "  \
                      << __LINE__ << " (setup)\n";                              \
            return false;                                                       \
        }                                                                       \
    } while (0)

void PushU32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

// A FLAT-family access: segment 1 is the scratch space, 2 the global memory the
// lift gives UAV register 0.
void PushFlat(std::vector<uint8_t>& b, uint32_t segment, uint32_t op, uint32_t vdst,
              uint32_t saddr, uint32_t data, uint32_t vaddr, uint32_t offset) {
    PushU32(b, (0x37u << 26) | (segment << 14) | (op << 18) | (offset & 0xFFFu));
    PushU32(b, (vdst << 24) | (saddr << 16) | (data << 8) | vaddr);
}

constexpr uint32_t kScratchStoreDword = 0x01Cu;
constexpr uint32_t kScratchLoadDword = 0x00Cu;
constexpr uint32_t kGlobalStoreDword = 0x01Cu;
constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
constexpr uint32_t kInlineZero = 128u;

// v_mov_b32 <vdst>, <value> through a literal constant.
void PushMoveLiteral(std::vector<uint8_t>& b, uint32_t vdst, uint32_t value) {
    PushU32(b, (0x3Fu << 25) | (vdst << 17) | (1u << 9) | 255u);
    PushU32(b, value);
}

// v_mov_b32 <vdst>, 0 through the inline constant.
void PushMoveZero(std::vector<uint8_t>& b, uint32_t vdst) {
    PushU32(b, (0x3Fu << 25) | (vdst << 17) | (1u << 9) | kInlineZero);
}

// s_mov_b32 s0, 0: the spill base of this thread.
void PushScalarBaseZero(std::vector<uint8_t>& b) {
    PushU32(b, (0b10u << 30) | (0x17Du << 23) | (0x003u << 8) | kInlineZero);
}

constexpr uint32_t kSpilledValue = 0x5EED1234u;

// A: store the value through the spill arena, read it back out of the arena, and
// hand it to the title's UAV at register 0 so the CPU can see it.
std::vector<uint8_t> ProgramThatSpillsAndReports() {
    std::vector<uint8_t> code;
    PushMoveZero(code, 0);              // v0: the per-thread byte offset
    PushMoveLiteral(code, 1, kSpilledValue);
    PushScalarBaseZero(code);           // s0: the spill base
    // scratch_store_dword v1 -> the arena at byte 0
    PushFlat(code, 1u, kScratchStoreDword, 0u, 0u, 1u, 0u, 0u);
    // scratch_load_dword v2 <- the arena at byte 0
    PushFlat(code, 1u, kScratchLoadDword, 2u, 0u, 0u, 0u, 0u);
    // global_store_dword v2 -> the title's UAV register 0 at byte 0
    PushFlat(code, 2u, kGlobalStoreDword, 0u, 0u, 2u, 0u, 0u);
    PushU32(code, kEndpgm);
    return code;
}

// B: read the arena and report it, without ever writing the value into it.
std::vector<uint8_t> ProgramThatOnlyReadsTheArena() {
    std::vector<uint8_t> code;
    PushMoveZero(code, 0);
    PushScalarBaseZero(code);
    PushFlat(code, 1u, kScratchLoadDword, 2u, 0u, 0u, 0u, 0u);
    PushFlat(code, 2u, kGlobalStoreDword, 0u, 0u, 2u, 0u, 0u);
    PushU32(code, kEndpgm);
    return code;
}

// A console compute program in the container the translator reads: the `XS2\0`
// magic and then the native code.
std::vector<uint8_t> ConsoleContainer(const std::vector<uint8_t>& code) {
    std::vector<uint8_t> out = {'X', 'S', '2', '\0'};
    out.insert(out.end(), code.begin(), code.end());
    return out;
}

struct DebugMessages {
    bool available = false;
    uint32_t corruptions = 0;
    uint32_t errors = 0;
};

// Counts what the debug layer stored for this device, printing each one so a
// failure names the violation.
DebugMessages CountDebugMessages(uint64_t device_handle) {
    DebugMessages counts;
    void* native = nullptr;
    if (D3D12XboxGetNativeDevice(device_handle, &native) != 0 || native == nullptr) {
        return counts;
    }
    auto* device = static_cast<ID3D12Device*>(native);
    ID3D12InfoQueue* info = nullptr;
    const bool have_info = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&info))) && info;
    device->Release();
    if (!have_info) return counts;
    counts.available = true;
    const UINT64 stored = info->GetNumStoredMessages();
    for (UINT64 i = 0; i < stored; ++i) {
        SIZE_T size = 0;
        if (FAILED(info->GetMessage(i, nullptr, &size)) || size == 0) continue;
        std::vector<char> bytes(size);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
        if (FAILED(info->GetMessage(i, msg, &size))) continue;
        const bool corruption = msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION;
        if (corruption || msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            std::cerr << "[test_d3d12_spill_arena] debug layer: "
                      << (msg->pDescription ? msg->pDescription : "(no description)") << "\n";
        }
        if (corruption) {
            ++counts.corruptions;
        } else if (msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            ++counts.errors;
        }
    }
    info->Release();
    return counts;
}

// One dispatch: whether it was allowed to run, what the title's UAV holds, and
// what the runner's counters and the debug layer recorded for it.
struct Run {
    bool ok = false;
    int32_t rc = 0;
    uint32_t value = 0;
    D3D12XBOX_SPILL_ARENA_STATS stats{};
    DebugMessages debug{};
};

// Makes a device, a root signature with `uavs` root UAVs, and the state of
// `program`.
bool MakeDevice(const std::vector<uint8_t>& program, uint32_t uavs, uint64_t* out_device,
                uint64_t* out_root_sig, uint64_t* out_pso) {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    // The arena is checked on the real adapter: a wave64 console program declares
    // a 32-lane host wave, and the software adapter this machine exposes answers
    // a 4-lane range it would refuse. `BLACKWALL_PREFER_WARP=1` asks for WARP.
    params.PreferWarp = std::getenv("BLACKWALL_PREFER_WARP") != nullptr ? 1u : 0u;
    // The debug layer is what turns a barrier, a copy or an unbound register the
    // host refuses into a failed run instead of a warning scrolled past.
    params.ProcessDebugFlags = 1;
    uint64_t device = 0;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &device) == 0 && device != 0);
    *out_device = device;

    D3D12XBOX_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumRootConstants32Bit = 0;
    rs_desc.NumCbvs = 0;
    rs_desc.NumSrvs = 0;
    rs_desc.NumUavs = uavs;
    rs_desc.Flags = 0;
    uint64_t root_sig = 0;
    SX_REQUIRE(D3D12XboxCreateRootSignature(device, &rs_desc, &root_sig) == 0 && root_sig != 0);
    *out_root_sig = root_sig;

    D3D12XBOX_COMPUTE_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = root_sig;
    pso_desc.CS.Bytecode = program.data();
    pso_desc.CS.BytecodeLength = static_cast<uint32_t>(program.size());
    uint64_t pso = 0;
    SX_REQUIRE(D3D12XboxCreateComputePipelineState(device, &pso_desc, &pso) == 0 && pso != 0);
    *out_pso = pso;
    return true;
}

// Makes the state of a second program on a device that already holds one.
bool AddState(uint64_t device, uint64_t root_sig, const std::vector<uint8_t>& program,
              uint64_t* out_pso) {
    D3D12XBOX_COMPUTE_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = root_sig;
    pso_desc.CS.Bytecode = program.data();
    pso_desc.CS.BytecodeLength = static_cast<uint32_t>(program.size());
    return D3D12XboxCreateComputePipelineState(device, &pso_desc, out_pso) == 0 && *out_pso != 0;
}

void DispatchOnce(uint64_t device, uint64_t pso, Run* out) {
    std::vector<uint8_t> values(256, 0);
    out->rc = D3D12XboxDispatchCompute(device, pso, 1u, 1u, 1u, nullptr, 0u, values.data(),
                                       static_cast<uint32_t>(values.size()));
    out->ok = out->rc == 0;
    if (out->ok) std::memcpy(&out->value, values.data(), sizeof(out->value));
    D3D12XboxGetSpillArenaStats(&out->stats);
    out->debug = CountDebugMessages(device);
}

void Destroy(uint64_t device, uint64_t pso, uint64_t root_sig) {
    D3D12XboxDestroyPipelineState(device, pso);
    D3D12XboxDestroyRootSignature(device, root_sig);
    D3D12XboxDestroyDevice(device);
}

// A run the debug layer recorded nothing against.
bool Clean(const Run& run) {
    if (!run.debug.available) {
        std::cout << "[test_d3d12_spill_arena] no debug layer available, the run reports the "
                     "bindings only\n";
        return true;
    }
    return run.debug.corruptions == 0 && run.debug.errors == 0;
}

// Every dispatch below runs a console compute program, which the runner only
// accepts on a device that answers a 32-lane wave: the console's programs
// declare one and a host with a narrower wave refuses the state instead of
// lowering it to a wave it does not have.  The software adapter CI has reports
// four lanes, so a host that cannot run one skips the live half rather than
// failing it - the lowering half above needs no device and has already run.
bool HostCanRunTheArena() {
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = std::getenv("BLACKWALL_PREFER_WARP") != nullptr ? 1u : 0u;
    params.ProcessDebugFlags = 1;
    uint64_t device = 0;
    if (D3D12XboxCreateSyntheticDevice(&params, &device) != 0 || device == 0) return false;
    // The shim's handle is not the capability probe: ask the device it made.
    void* native = nullptr;
    const bool have_native = D3D12XboxGetNativeDevice(device, &native) == 0 && native != nullptr;
    blackwall::D3D12CoreCapabilities caps{};
    const bool probed = have_native && blackwall::ProbeD3D12Capabilities(native, caps).ok();
    if (native != nullptr) static_cast<ID3D12Device*>(native)->Release();
    D3D12XboxDestroyDevice(device);
    if (!probed) {
        std::cout << "[dbg] probe failed\n";
        return false;
    }
    blackwall::D3D12CoreRequirements needs{};
    needs.wave_lane_min = 32;
    // The arena is a UAV bound at register 1: no ray-tracing tier is asked for.
    needs.raytracing_tier = 0;
    const auto missing =
        blackwall::MissingD3D12Capabilities(caps, needs);
    for (const auto& m : missing) std::cout << "[dbg] missing: " << m << "\n";
    return missing.empty();
}

}  // namespace

int main() {
    // The arena is a class B change: the run arms it. It is read when a signature
    // or a state that needs it is made, so setting it here is enough.
    _putenv_s("BLACKWALL_SPILL_ARENA", "1");

    // The lift's own half first, with no device: the program names the arena, and
    // a program that only reads it names it too.
    {
        blackwall::rdna2::NativeProgram prog{};
        prog.stage = blackwall::rdna2::HwStage::Cs;
        prog.threads = {1u, 1u, 1u};
        prog.code = ProgramThatSpillsAndReports();
        std::vector<uint8_t> dxbc;
        blackwall::rdna2::LiftReport report{};
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(prog, dxbc, blackwall::rdna2::LiftOptions{},
                                                   &report)
                     .ok());
        SX_CHECK(report.uses_spill_arena);
        SX_CHECK(blackwall::dxil::ValidateDxbcContainer(dxbc).passed);

        blackwall::rdna2::NativeProgram only_reads = prog;
        only_reads.code = ProgramThatOnlyReadsTheArena();
        std::vector<uint8_t> dxbc_read;
        blackwall::rdna2::LiftReport read_report{};
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(only_reads, dxbc_read,
                                                  blackwall::rdna2::LiftOptions{}, &read_report)
                     .ok());
        SX_CHECK(read_report.uses_spill_arena);
        SX_CHECK(blackwall::dxil::ValidateDxbcContainer(dxbc_read).passed);

        // A program that keeps everything in registers names no arena at all.
        blackwall::rdna2::NativeProgram plain = prog;
        plain.code.clear();
        PushMoveZero(plain.code, 0);
        PushMoveLiteral(plain.code, 2, 7u);
        PushScalarBaseZero(plain.code);
        PushFlat(plain.code, 2u, kGlobalStoreDword, 0u, 0u, 2u, 0u, 0u);
        PushU32(plain.code, kEndpgm);
        std::vector<uint8_t> dxbc_plain;
        blackwall::rdna2::LiftReport plain_report{};
        SX_CHECK(blackwall::rdna2::LiftRdna2ToDxil(plain, dxbc_plain,
                                                   blackwall::rdna2::LiftOptions{}, &plain_report)
                     .ok());
        SX_CHECK(!plain_report.uses_spill_arena);

        // The translation the shim makes carries the report through, which is
        // what a runtime that has to bind the arena reads.
        blackwall::ShaderTranslationResult translated{};
        SX_CHECK(blackwall::TranslateXboxShaderToPc(
                     ConsoleContainer(ProgramThatSpillsAndReports()), translated)
                     .ok());
        SX_CHECK(translated.uses_spill_arena);
    }

    // The counters are the process's, so each run is judged by how far it moved
    // them.
    if (!HostCanRunTheArena()) {
        blackwall::test::ReportSkippedPart("test_d3d12_spill_arena", "live-arena",
                                           "this host answers no 32-lane wave, so it refuses a "
                                           "console compute program; the lowering half passed");
        blackwall::test::ReportSkipSummary("test_d3d12_spill_arena", 1u, 1u);
        std::cout << "[PASS] test_d3d12_spill_arena (lowering half)\n";
        return 0;
    }

    D3D12XBOX_SPILL_ARENA_STATS before{};
    SX_CHECK(D3D12XboxGetSpillArenaStats(&before) == 0);

    // 1 and 2 share one device. The first state stores the value in the arena and
    // reports what it read back out of it; the second only reads the arena, so
    // what it reports is what the first one left in the buffer rather than
    // anything a register kept.
    {
        uint64_t device = 0, root_sig = 0, pso_store = 0, pso_read = 0;
        SX_CHECK(MakeDevice(ConsoleContainer(ProgramThatSpillsAndReports()), 1u, &device,
                            &root_sig, &pso_store));
        SX_CHECK(AddState(device, root_sig, ConsoleContainer(ProgramThatOnlyReadsTheArena()),
                          &pso_read));

        Run stored;
        DispatchOnce(device, pso_store, &stored);
        SX_CHECK(stored.ok);
        SX_CHECK(stored.value == kSpilledValue);
        SX_CHECK(stored.stats.Bound == before.Bound + 1u);
        SX_CHECK(stored.stats.ArenaBytes == (1ull << 20));
        SX_CHECK(Clean(stored));

        Run reread;
        DispatchOnce(device, pso_read, &reread);
        SX_CHECK(reread.ok);
        SX_CHECK(reread.value == kSpilledValue);
        SX_CHECK(reread.stats.Bound == before.Bound + 2u);
        SX_CHECK(Clean(reread));

        D3D12XboxDestroyPipelineState(device, pso_read);
        Destroy(device, pso_store, root_sig);
    }

    // 3. A device of its own that only reads its arena reports zero: the arena is
    //    the device's own buffer, and nothing the first device wrote is in it.
    {
        uint64_t device = 0, root_sig = 0, pso = 0;
        SX_CHECK(MakeDevice(ConsoleContainer(ProgramThatOnlyReadsTheArena()), 1u, &device,
                            &root_sig, &pso));
        Run run;
        DispatchOnce(device, pso, &run);
        SX_CHECK(run.ok);
        SX_CHECK(run.value == 0u);
        SX_CHECK(run.stats.Bound == before.Bound + 3u);
        SX_CHECK(Clean(run));
        Destroy(device, pso, root_sig);
    }

    // 4. Negative control: a signature that already reaches register 1 has no
    //    room for the arena, so the dispatch is refused and counted as unbound
    //    rather than run against a register nothing named. The device survives it
    //    and the spill's value never reaches the title's UAV.
    {
        uint64_t device = 0, root_sig = 0, pso = 0;
        SX_CHECK(MakeDevice(ConsoleContainer(ProgramThatSpillsAndReports()), 2u, &device,
                            &root_sig, &pso));
        Run run;
        DispatchOnce(device, pso, &run);
        SX_CHECK(!run.ok);
        SX_CHECK(run.rc == -5);
        SX_CHECK(run.value == 0u);
        SX_CHECK(run.stats.Unbound == before.Unbound + 1u);
        SX_CHECK(run.stats.Bound == before.Bound + 3u);
        SX_CHECK(Clean(run));
        Destroy(device, pso, root_sig);
    }

    std::cout << "[PASS] test_d3d12_spill_arena (a lifted compute program's spills read and "
                 "write the runtime-bound arena)\n";
    return 0;
}
