// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #531 - view-heap limit probe before the first translation and the
// null-slot clamp of computed view indices.
//
// What is checked here, all device-free:
//  * the probe: the effective limit a published BLACKWALL_DESCRIPTOR_HOST_LIMIT
//    value names (default 1,000,000, floor 64, an unusable value keeps the
//    default), the null slot at limit - 1, the one log line naming the
//    effective limit, and that the process probe resolves once and moves when
//    the switch is republished;
//  * the clamp: a computed heap index (`dx.op.createHandleFromHeap`, the
//    waterfall path) is clamped to the heap's null slot and the module
//    validates with dxil.dll; a computed table index
//    (`dx.op.createHandleFromBinding`) is clamped to its range's last
//    descriptor and validates; a statically indexed program emits no clamp
//    and its module is byte for byte the same under two limits;
//  * the cache key: the probed limit is folded into LiftOptionsDigest and the
//    combined lift key, and an in-memory LiftCache entry written under one
//    limit is a miss under another.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#endif

#include "blackwall/gpu/descriptor_mirror.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"

#define I531_CHECK(cond)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "[test_i531_view_heap_clamp] FAILED: " #cond        \
                      << " at line " << __LINE__ << "\n";                    \
            return 1;                                                        \
        }                                                                    \
    } while (0)

namespace {

using blackwall::gpu::ClampViewIndexToNullSlot;
using blackwall::gpu::DescriptorViewHeapLimit;
using blackwall::gpu::DescriptorViewHeapLimitLine;
using blackwall::gpu::EffectiveHostDescriptorLimit;
using blackwall::gpu::ProbedDescriptorViewHeapLimit;
using blackwall::gpu::ReprobeDescriptorViewHeapLimit;
using blackwall::gpu::ResolveDescriptorViewHeapLimit;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::kLiftPassAbiVersion;
using blackwall::rdna2::LiftCache;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftOptionsDigest;
using blackwall::rdna2::LiftRdna2ToDxil;
using blackwall::rdna2::LiftReport;
using blackwall::rdna2::MakeLiftKey;
using blackwall::rdna2::NativeProgram;
using blackwall::rdna2::RootLayoutEntry;
using blackwall::rdna2::UsedResourceEntry;

constexpr const char* kLimitEnvVar = "BLACKWALL_DESCRIPTOR_HOST_LIMIT";

void SetLimitEnv(const char* value) {
#if defined(_WIN32)
    _putenv_s(kLimitEnvVar, value == nullptr ? "" : value);
#else
    if (value == nullptr || value[0] == '\0') {
        unsetenv(kLimitEnvVar);
    } else {
        setenv(kLimitEnvVar, value, 1);
    }
#endif
}

// Captures what the probe writes to stderr for the duration of one call, then
// hands the text back. Only the Windows CRT descriptor is redirected, so the
// non-Windows build writes and reads nothing.
class StderrCapture {
public:
    explicit StderrCapture(const char* path) {
#if defined(_WIN32)
        path_ = path;
        saved_fd_ = _dup(_fileno(stderr));
        if (fopen_s(&file_, path_.c_str(), "w+") != 0) file_ = nullptr;
        if (file_ != nullptr) _dup2(_fileno(file_), _fileno(stderr));
#else
        (void)path;
#endif
    }

    ~StderrCapture() {
#if defined(_WIN32)
        if (saved_fd_ >= 0) {
            std::fflush(stderr);
            _dup2(saved_fd_, _fileno(stderr));
            _close(saved_fd_);
        }
        if (file_ != nullptr) std::fclose(file_);
#endif
    }

    StderrCapture(const StderrCapture&) = delete;
    StderrCapture& operator=(const StderrCapture&) = delete;

    std::string Text() {
#if defined(_WIN32)
        std::fflush(stderr);
        if (file_ == nullptr) return {};
        std::fflush(file_);
        if (std::fseek(file_, 0, SEEK_SET) != 0) return {};
        std::string out;
        char buffer[256];
        size_t got = 0;
        while ((got = std::fread(buffer, 1, sizeof(buffer), file_)) > 0) {
            out.append(buffer, got);
        }
        return out;
#else
        return {};
#endif
    }

private:
#if defined(_WIN32)
    std::string path_;
    std::FILE* file_ = nullptr;
    int saved_fd_ = -1;
#endif
};

// --- GFX10 encodings the descriptor programs below are written in -----------

constexpr uint32_t kSmemLoadDwordx4 = 0x002u;
constexpr uint32_t kMubufLoadDword = 0x00Cu;
constexpr uint32_t kNullSoffset = 0x7Fu;
constexpr uint32_t kEndpgm = (0x17Fu << 23) | (1u << 16);
// The user-data dwords the table's base address is described by: s[6:7].
constexpr uint32_t kTableBase = 6u;

void PushWord(std::vector<uint8_t>& code, uint32_t w) {
    for (int i = 0; i < 4; ++i) {
        code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
    }
}

// `s_load_dwordx4 s[sdata..sdata+3], s[6:7], byte_offset`: one descriptor read
// out of the program's descriptor table.
void PushDescriptorFetch(std::vector<uint8_t>& code, uint32_t sdata, uint32_t byte_offset) {
    PushWord(code, (0x3Du << 26) | (kSmemLoadDwordx4 << 18) | ((sdata & 0x7Fu) << 6) |
                       ((kTableBase >> 1) & 0x3Fu));
    PushWord(code, (byte_offset & 0x1FFFFFu) | (kNullSoffset << 25));
}

// The same fetch at a run-time scalar offset: the shape whose index the lift
// computes from the scalar offset register.
void PushDescriptorFetchDynamic(std::vector<uint8_t>& code, uint32_t sdata, uint32_t soffset,
                                uint32_t byte_offset) {
    PushWord(code, (0x3Du << 26) | (kSmemLoadDwordx4 << 18) | ((sdata & 0x7Fu) << 6) |
                       ((kTableBase >> 1) & 0x3Fu));
    PushWord(code, (byte_offset & 0x1FFFFFu) | ((soffset & 0x7Fu) << 25));
}

// `buffer_load_dword vdata, vaddr, s[srsrc..], 0 offen`.
void PushBufferLoad(std::vector<uint8_t>& code, uint32_t vdata, uint32_t vaddr,
                    uint32_t srsrc) {
    PushWord(code, (0x38u << 26) | (kMubufLoadDword << 18) | (1u << 12));
    PushWord(code, (srsrc << 16) | (vdata << 8) | vaddr | (kNullSoffset << 24));
}

RootLayoutEntry TableRoot() {
    RootLayoutEntry e{};
    e.root_type = 0u;  // RootKind::kDescriptorTable
    e.table_offset = 0u;
    e.user_sgprs = 2u;
    e.base_register = kTableBase;
    e.first_user_data_dword = kTableBase;
    e.root_slot = 0u;
    e.register_space = 0u;
    return e;
}

// One used-resource row of the table, a raw buffer view at `lower`.
UsedResourceEntry UsedRawBuffer(uint32_t lower) {
    UsedResourceEntry e{};
    e.resource_type = 11u;  // ResourceKind::kRawBuffer
    e.root_type = 0u;       // RootKind::kDescriptorTable
    e.table_offset = lower * 4u;
    e.lower_bound = lower;
    e.stride = 0u;
    e.descriptor_dwords = 4u;
    e.first_user_data_dword = kTableBase;
    e.root_slot = 0u;
    e.value_type = 9u;  // ComponentType::kF32
    e.components = 4u;
    e.register_space = 0u;
    return e;
}

NativeProgram TableProgram(std::vector<uint8_t> code) {
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 16u;
    prog.sgprs = 32u;
    prog.layout_declared = true;
    prog.layout.push_back(TableRoot());
    PushWord(code, kEndpgm);
    prog.code = std::move(code);
    return prog;
}

// t0 and t1 are one two-descriptor range read through a constant fetch: the
// index the lift names is statically known, so no clamp is emitted.
NativeProgram StaticIndexProgram() {
    std::vector<uint8_t> code;
    PushDescriptorFetch(code, 8u, 0u);  // descriptor 0 (t0) at offset 0
    PushBufferLoad(code, 0u, 0u, 2u);   // v0 = buffer dword 0 through s[8:11]
    NativeProgram prog = TableProgram(std::move(code));
    prog.used.push_back(UsedRawBuffer(0u));
    prog.used.push_back(UsedRawBuffer(1u));
    return prog;
}

// The same two-descriptor range fetched at a run-time scalar offset: the index
// is computed, so the lift clamps it to the range's last descriptor.
NativeProgram DynamicIndexProgram() {
    std::vector<uint8_t> code;
    PushDescriptorFetchDynamic(code, 8u, 0u, 0u);  // descriptor 0 (t0) at s0
    PushBufferLoad(code, 0u, 0u, 2u);
    NativeProgram prog = TableProgram(std::move(code));
    prog.used.push_back(UsedRawBuffer(0u));
    prog.used.push_back(UsedRawBuffer(1u));
    return prog;
}

// --- The waterfall program whose heap index the lift computes ---------------

constexpr uint32_t kSop1OrSaveexecB64 = 0x025;
constexpr uint32_t kSop2Andn2B64 = 0x015;
constexpr uint32_t kSop2LshlB32 = 0x01E;
constexpr uint32_t kSoppCbranchExecnz = 0x009;
constexpr uint32_t kVop1ReadfirstlaneB32 = 0x002;
constexpr uint32_t kVop2AndB32 = 0x01B;
constexpr uint32_t kVop2LshlrevB32 = 0x01A;
constexpr uint32_t kVop3MbcntLoU32B32 = 0x365;
constexpr uint32_t kMubufLoadDwordOp = 0x00C;
constexpr uint32_t kExecRegister = 126;
constexpr uint32_t Inline(uint32_t n) { return 128u + n; }

struct Asm {
    std::vector<uint8_t> code;
    size_t pc() const { return code.size(); }
    void word(uint32_t w) { PushWord(code, w); }
    void sop1(uint32_t op, uint32_t sdst, uint32_t ssrc0) {
        word((0x17Du << 23) | (sdst << 16) | (op << 8) | ssrc0);
    }
    void sop2(uint32_t op, uint32_t sdst, uint32_t ssrc0, uint32_t ssrc1) {
        word((0x2u << 30) | (op << 23) | (sdst << 16) | (ssrc1 << 8) | ssrc0);
    }
    void vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
        word((0x3Fu << 25) | (vdst << 17) | (op << 9) | src0);
    }
    void vop2(uint32_t op, uint32_t vdst, uint32_t vsrc1, uint32_t src0) {
        word((op << 25) | (vdst << 17) | (vsrc1 << 9) | src0);
    }
    void lane_id(uint32_t vdst) {
        word((0x35u << 26) | (kVop3MbcntLoU32B32 << 16) | vdst);
        word((Inline(0) << 9) | 193u);
    }
    void smem_load_dwordx4(uint32_t sdata, uint32_t soffset) {
        word((0x3Du << 26) | (kSmemLoadDwordx4 << 18) | (sdata << 6) | (4u >> 1));
        word(soffset << 25);
    }
    void mubuf(uint32_t op, uint32_t vdata, uint32_t vaddr, uint32_t srsrc) {
        word((0x38u << 26) | (op << 18) | (1u << 12));
        word((srsrc << 16) | (vdata << 8) | vaddr | (kNullSoffset << 24));
    }
    void stop() { word((0x17Fu << 23) | (1u << 16)); }
    struct Branch {
        size_t at = 0;
        uint32_t op = 0;
    };
    Branch sopp(uint32_t op) {
        Branch branch{pc(), op};
        word(0);
        return branch;
    }
    void bind(const Branch& branch, size_t target) {
        const int64_t delta =
            (static_cast<int64_t>(target) - static_cast<int64_t>(branch.at) - 4) / 4;
        const uint32_t w = (0x17Fu << 23) | (branch.op << 16) |
                           (static_cast<uint32_t>(delta) & 0xFFFFu);
        for (int i = 0; i < 4; ++i) {
            code[branch.at + static_cast<size_t>(i)] =
                static_cast<uint8_t>((w >> (i * 8)) & 0xFFu);
        }
    }
};

// The scalarized waterfall walk over four buffers: the loop peels one lane's
// descriptor index and reads through it, which the lift collapses into one
// `dx.op.createHandleFromHeap` at the lane's own computed index.
std::vector<uint8_t> BufferWaterfallCode() {
    Asm a;
    a.lane_id(0u);
    a.vop2(kVop2AndB32, 2u, 0u, Inline(3));      // v2 = v0 & 3
    a.vop2(kVop2LshlrevB32, 5u, 0u, Inline(2));  // v5 = v0 * 4
    a.vop2(kVop2LshlrevB32, 6u, 0u, Inline(2));  // v6 = v0 * 4
    a.sop1(kSop1OrSaveexecB64, 0u, 193u);        // s[0:1] = EXEC, EXEC = -1
    const size_t header = a.pc();
    a.vop1(kVop1ReadfirstlaneB32, 2u, 0x100u);   // s2 = v_readfirstlane(v2)
    a.sop2(kSop2LshlB32, 3u, 2u, Inline(4));     // s3 = s2 * 16
    a.smem_load_dwordx4(16u, 3u);                // s[16:19] = the descriptor
    a.mubuf(kMubufLoadDwordOp, 4u, 5u, 4u);      // v4 = the buffer's dword
    a.sop2(kSop2Andn2B64, kExecRegister, kExecRegister, 8u);  // EXEC &= ~s[8:9]
    const Asm::Branch repeat = a.sopp(kSoppCbranchExecnz);
    a.mubuf(0x01Cu, 4u, 6u, 3u);                 // the fixed output binding
    a.stop();
    a.bind(repeat, header);
    return a.code;
}

NativeProgram WaterfallProgram() {
    NativeProgram program{};
    program.stage = HwStage::Cs;
    program.threads = {64u, 1u, 1u};
    program.wave64 = true;
    program.vgprs = 16;
    program.sgprs = 32;
    program.code = BufferWaterfallCode();
    return program;
}

bool Validates(const std::vector<uint8_t>& dxbc, const char* what) {
    const blackwall::dxil::DxilValidationResult vr =
        blackwall::dxil::ValidateDxbcContainer(dxbc);
    if (!vr.available) {
        std::cerr << "[test_i531_view_heap_clamp] dxil.dll unavailable for " << what << ": "
                  << vr.error << "\n";
        return false;
    }
    if (!vr.passed) {
        std::cerr << "[test_i531_view_heap_clamp] " << what << " DXIL validation error: "
                  << vr.error << "\n";
        return false;
    }
    return true;
}

}  // namespace

int main() {
    // 1. The probe, before anything else asks it: the first call resolves the
    //    published switch once and logs one line naming the effective limit.
    {
        SetLimitEnv("4096");
        DescriptorViewHeapLimit first{};
        std::string logged;
        {
            StderrCapture capture("i531_view_heap_probe.log");
            first = ProbedDescriptorViewHeapLimit();
            logged = capture.Text();
        }
        std::remove("i531_view_heap_probe.log");
        I531_CHECK(first.limit == 4096u);
        I531_CHECK(first.null_slot == 4095u);
        I531_CHECK(first.from_environment);
        const std::string expected = DescriptorViewHeapLimitLine(first) + "\n";
        I531_CHECK(expected.find("host_limit=4096") != std::string::npos);
        I531_CHECK(expected.find("null_slot=4095") != std::string::npos);
        I531_CHECK(expected.find("source=env") != std::string::npos);
#if defined(_WIN32)
        // The one line the probe logs is the line its own formatter states.
        I531_CHECK(logged == expected);
#else
        (void)logged;
#endif
    }

    // The probe has resolved: a second call answers the recorded value and
    // logs nothing.
    {
        std::string logged;
        DescriptorViewHeapLimit again{};
        {
            StderrCapture capture("i531_view_heap_probe2.log");
            again = ProbedDescriptorViewHeapLimit();
            logged = capture.Text();
        }
        std::remove("i531_view_heap_probe2.log");
        I531_CHECK(again.limit == 4096u);
#if defined(_WIN32)
        I531_CHECK(logged.empty());
#else
        (void)logged;
#endif
    }

    // 2. The pure resolution: the default, the floor, the null slot and the
    //    values that are not a limit at all.
    {
        const DescriptorViewHeapLimit fallback = ResolveDescriptorViewHeapLimit(nullptr);
        I531_CHECK(fallback.limit == blackwall::gpu::kDefaultHostDescriptorLimit);
        I531_CHECK(fallback.null_slot == blackwall::gpu::kDefaultHostDescriptorLimit - 1u);
        I531_CHECK(!fallback.from_environment);
        I531_CHECK(ResolveDescriptorViewHeapLimit("").limit ==
                   blackwall::gpu::kDefaultHostDescriptorLimit);
        I531_CHECK(ResolveDescriptorViewHeapLimit("0").limit ==
                   blackwall::gpu::kDefaultHostDescriptorLimit);
        I531_CHECK(ResolveDescriptorViewHeapLimit("12x").limit ==
                   blackwall::gpu::kDefaultHostDescriptorLimit);
        I531_CHECK(ResolveDescriptorViewHeapLimit("-8").limit ==
                   blackwall::gpu::kDefaultHostDescriptorLimit);
        I531_CHECK(ResolveDescriptorViewHeapLimit("99999999999999999999").limit ==
                   blackwall::gpu::kDefaultHostDescriptorLimit);
        I531_CHECK(!ResolveDescriptorViewHeapLimit("abc").from_environment);

        const DescriptorViewHeapLimit named = ResolveDescriptorViewHeapLimit("1000000");
        I531_CHECK(named.limit == 1000000u);
        I531_CHECK(named.null_slot == 999999u);
        I531_CHECK(named.from_environment);

        const DescriptorViewHeapLimit floored = ResolveDescriptorViewHeapLimit("16");
        I531_CHECK(floored.limit == blackwall::gpu::kMinHostDescriptorPool);
        I531_CHECK(floored.null_slot == blackwall::gpu::kMinHostDescriptorPool - 1u);
        I531_CHECK(floored.from_environment);

        I531_CHECK(EffectiveHostDescriptorLimit("2000000") == 2000000u);
        I531_CHECK(EffectiveHostDescriptorLimit("63") == blackwall::gpu::kMinHostDescriptorPool);
        I531_CHECK(EffectiveHostDescriptorLimit(nullptr) ==
                   blackwall::gpu::kDefaultHostDescriptorLimit);
    }

    // 3. The clamp arithmetic: an index inside the heap is unchanged, one at or
    //    past the null slot becomes the null slot.
    {
        I531_CHECK(ClampViewIndexToNullSlot(10u, 1000000u) == 10u);
        I531_CHECK(ClampViewIndexToNullSlot(999998u, 1000000u) == 999998u);
        I531_CHECK(ClampViewIndexToNullSlot(999999u, 1000000u) == 999999u);
        I531_CHECK(ClampViewIndexToNullSlot(1000000u, 1000000u) == 999999u);
        I531_CHECK(ClampViewIndexToNullSlot(0xFFFFFFFFu, 1000000u) == 999999u);
        I531_CHECK(ClampViewIndexToNullSlot(64u, 64u) == 63u);
    }

    LiftOptions options{};
    options.optimize = false;

    // 4. A statically indexed program: no clamp is emitted, the report says so,
    //    and the module is byte for byte the same under two limits.
    std::vector<uint8_t> static_default;
    {
        SetLimitEnv("");
        I531_CHECK(ReprobeDescriptorViewHeapLimit().limit ==
                   blackwall::gpu::kDefaultHostDescriptorLimit);
        const NativeProgram prog = StaticIndexProgram();
        LiftReport report{};
        I531_CHECK(LiftRdna2ToDxil(prog, static_default, options, &report).ok());
        I531_CHECK(report.view_index_clamps == 0u);
        I531_CHECK(Validates(static_default, "statically indexed program"));

        SetLimitEnv("64");
        I531_CHECK(ReprobeDescriptorViewHeapLimit().limit == 64u);
        std::vector<uint8_t> static_small;
        LiftReport small_report{};
        I531_CHECK(LiftRdna2ToDxil(prog, static_small, options, &small_report).ok());
        I531_CHECK(small_report.view_index_clamps == 0u);
        I531_CHECK(static_default == static_small);
    }

    // 5. A computed table index: the index is clamped to the range's last
    //    descriptor, counted in the report, and the module validates.
    {
        SetLimitEnv("");
        I531_CHECK(ReprobeDescriptorViewHeapLimit().limit ==
                   blackwall::gpu::kDefaultHostDescriptorLimit);
        const NativeProgram prog = DynamicIndexProgram();
        std::vector<uint8_t> dxbc;
        LiftReport report{};
        I531_CHECK(LiftRdna2ToDxil(prog, dxbc, options, &report).ok());
        I531_CHECK(report.view_index_clamps == 1u);
        I531_CHECK(Validates(dxbc, "computed table index"));
    }

    // 6. A computed heap index: the waterfall program's lane index is clamped
    //    to the heap's null slot. The clamp's bound moves with the switch, so
    //    the module differs between two limits, and both validate.
    std::vector<uint8_t> waterfall_default;
    {
        SetLimitEnv("");
        I531_CHECK(ReprobeDescriptorViewHeapLimit().null_slot == 999999u);
        const NativeProgram prog = WaterfallProgram();
        LiftReport report{};
        I531_CHECK(LiftRdna2ToDxil(prog, waterfall_default, options, &report).ok());
        I531_CHECK(report.view_index_clamps == 1u);
        I531_CHECK(Validates(waterfall_default, "computed heap index at the default limit"));

        SetLimitEnv("64");
        I531_CHECK(ReprobeDescriptorViewHeapLimit().null_slot == 63u);
        std::vector<uint8_t> waterfall_small;
        LiftReport small_report{};
        I531_CHECK(LiftRdna2ToDxil(prog, waterfall_small, options, &small_report).ok());
        I531_CHECK(small_report.view_index_clamps == 1u);
        I531_CHECK(waterfall_small != waterfall_default);
        I531_CHECK(Validates(waterfall_small, "computed heap index at the floor"));
    }

    // 7. The cache key: the probed limit is folded into the options digest and
    //    the combined key, and an entry written under one limit is a miss under
    //    another.
    {
        const NativeProgram prog = WaterfallProgram();
        SetLimitEnv("");
        I531_CHECK(ReprobeDescriptorViewHeapLimit().limit ==
                   blackwall::gpu::kDefaultHostDescriptorLimit);
        const uint64_t digest_default = LiftOptionsDigest(prog, options, kLiftPassAbiVersion);
        const blackwall::rdna2::LiftKey key_default = MakeLiftKey(prog, options, 0);

        LiftCache cache;
        std::vector<uint8_t> first_module;
        LiftReport first_report{};
        I531_CHECK(cache.Lift(prog, options, first_module, 0, &first_report).ok());
        I531_CHECK(first_report.view_index_clamps == 1u);
        I531_CHECK(first_module == waterfall_default);
        I531_CHECK(cache.Stats().misses == 1u);
        I531_CHECK(cache.Stats().hits == 0u);

        SetLimitEnv("64");
        I531_CHECK(ReprobeDescriptorViewHeapLimit().limit == 64u);
        const uint64_t digest_small = LiftOptionsDigest(prog, options, kLiftPassAbiVersion);
        const blackwall::rdna2::LiftKey key_small = MakeLiftKey(prog, options, 0);
        I531_CHECK(digest_small != digest_default);
        I531_CHECK(key_small.combined != key_default.combined);

        std::vector<uint8_t> second_module;
        LiftReport second_report{};
        I531_CHECK(cache.Lift(prog, options, second_module, 0, &second_report).ok());
        // The key moved with the switch, so the entry made at the default
        // limit was not answered for the smaller one: a second miss.
        I531_CHECK(cache.Stats().misses == 2u);
        I531_CHECK(cache.Stats().hits == 0u);
        I531_CHECK(second_report.view_index_clamps == 1u);
        I531_CHECK(second_module != first_module);
        I531_CHECK(cache.Lookup(key_small, second_module));

        SetLimitEnv("");
        (void)ReprobeDescriptorViewHeapLimit();
    }

    std::cout << "[test_i531_view_heap_clamp] probe, null-slot clamp and cache key passed\n";
    return 0;
}
