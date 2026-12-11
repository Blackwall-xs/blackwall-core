// F57 (issue #204) - per-program scoped shader cache keys. A pass that changes
// retires only the keys of the programs that invoke it; a program that invokes
// none of the passes that changed keeps its entry.
#include "sx_check.h"

#include <cstdint>
#include <iostream>
#include <vector>

#include "blackwall/gpu/rdna2_lifter.h"

using namespace blackwall;
using blackwall::rdna2::InvokedLiftPasses;
using blackwall::rdna2::kLiftPassAbiVersion;
using blackwall::rdna2::kLiftPassCount;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftPass;
using blackwall::rdna2::LiftPassBit;
using blackwall::rdna2::LiftOptionsDigest;
using blackwall::rdna2::MakeLiftKey;
using blackwall::rdna2::NativeProgram;

namespace {

void PushU32(std::vector<uint8_t>& bytes, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        bytes.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFFu));
    }
}

// A program of the shape test_shader_pipeline lifts: one ray query, or none,
// and an end. The MIMG word is the same encoding that test carries.
NativeProgram ProgramWithRayQuery(bool with_ray_query) {
    NativeProgram program{};
    program.stage = blackwall::rdna2::HwStage::Cs;
    program.threads = {8u, 1u, 1u};
    program.wave64 = false;
    program.vgprs = 16;
    program.sgprs = 16;
    if (with_ray_query) {
        // image_bvh_intersect_ray (MIMG op 0xE6: bit7=1 at bit 0, op[6:0]=0x66
        // at bits 24:18), then its operand word, then the end.
        PushU32(program.code, (0x3Cu << 26) | (0x66u << 18) | (0xFu << 8) | 1u);
        PushU32(program.code, (4u << 21) | (0u << 8) | 0u);
    }
    PushU32(program.code, (0x17Fu << 23) | (1u << 16));
    return program;
}

void PassVersionsWith(std::array<uint64_t, kLiftPassCount>* versions, size_t pass,
                      uint64_t version) {
    (*versions)[pass] = version;
}

// A program whose options name no pass at all: no optimization, a wave32
// program on 32-lane host waves, no ray query in its instructions.
void NoPasses(LiftOptions* options) {
    options->optimize = false;
    options->host_wave_size = 32;
}

}  // namespace

int main() {
    // Which passes a lift invokes, read from the program and the options.
    {
        NativeProgram program = ProgramWithRayQuery(/*with_ray_query=*/false);
        LiftOptions options{};
        NoPasses(&options);
        SX_REQUIRE(InvokedLiftPasses(program, options) == 0);

        options.optimize = true;
        SX_REQUIRE(InvokedLiftPasses(program, options) == LiftPassBit(LiftPass::kOptimizer));

        options.optimize = false;
        options.host_wave_size = 0;  // follows the wave32 program: no emulation
        SX_REQUIRE(InvokedLiftPasses(program, options) == 0);

        program.wave64 = true;  // a 64-lane program lowered onto 32-lane host waves
        options.host_wave_size = 32;
        SX_REQUIRE(InvokedLiftPasses(program, options) == LiftPassBit(LiftPass::kWave64LightLoop));

        options.host_wave_size = 64;  // a 64-lane program kept at 64 lanes
        SX_REQUIRE(InvokedLiftPasses(program, options) == 0);

        options.host_wave_size = 0;  // follows the program: 64 lanes, no emulation
        SX_REQUIRE(InvokedLiftPasses(program, options) == 0);
    }

    // The RayQuery answer is read from the program's own instructions, and the
    // same program without them names no pass.
    {
        NativeProgram plain = ProgramWithRayQuery(false);
        NativeProgram ray = ProgramWithRayQuery(true);
        LiftOptions options{};
        NoPasses(&options);
        SX_REQUIRE(InvokedLiftPasses(plain, options) == 0);
        SX_REQUIRE(InvokedLiftPasses(ray, options) == LiftPassBit(LiftPass::kRayQueryLowering));
        // The memo answers the same question the second time it is asked.
        SX_REQUIRE(InvokedLiftPasses(ray, options) == LiftPassBit(LiftPass::kRayQueryLowering));
    }

    // A pass whose version changes moves only the keys of the programs that
    // invoke it. The RayQuery version is bumped behind a program that carries
    // no ray query and behind one that does.
    {
        NativeProgram plain = ProgramWithRayQuery(false);
        NativeProgram ray = ProgramWithRayQuery(true);
        LiftOptions options{};
        NoPasses(&options);

        std::array<uint64_t, kLiftPassCount> versions = kLiftPassAbiVersion;
        const uint64_t plain_before = LiftOptionsDigest(plain, options, versions);
        const uint64_t ray_before = LiftOptionsDigest(ray, options, versions);
        PassVersionsWith(&versions, static_cast<size_t>(LiftPass::kRayQueryLowering), 2);
        const uint64_t plain_after = LiftOptionsDigest(plain, options, versions);
        const uint64_t ray_after = LiftOptionsDigest(ray, options, versions);
        SX_REQUIRE(plain_before == plain_after);
        SX_REQUIRE(ray_before != ray_after);

        // The same for the wave64-on-wave32 lowering: a wave32 program is
        // untouched, a 64-lane program on 32-lane host waves is not.
        std::array<uint64_t, kLiftPassCount> loop_versions = kLiftPassAbiVersion;
        const uint64_t plain_loop_before = LiftOptionsDigest(plain, options, loop_versions);
        PassVersionsWith(&loop_versions, static_cast<size_t>(LiftPass::kWave64LightLoop), 7);
        const uint64_t plain_loop_after = LiftOptionsDigest(plain, options, loop_versions);
        SX_REQUIRE(plain_loop_before == plain_loop_after);

        NativeProgram wave64 = ProgramWithRayQuery(false);
        wave64.wave64 = true;
        options.host_wave_size = 32;
        const uint64_t wave_before = LiftOptionsDigest(wave64, options, loop_versions);
        PassVersionsWith(&loop_versions, static_cast<size_t>(LiftPass::kWave64LightLoop), 8);
        const uint64_t wave_after = LiftOptionsDigest(wave64, options, loop_versions);
        SX_REQUIRE(wave_before != wave_after);
    }

    // The published digest and the key agree: the key's options digest is the
    // one the built-in pass versions produce.
    {
        NativeProgram ray = ProgramWithRayQuery(true);
        LiftOptions options{};
        options.optimize = true;
        options.host_wave_size = 32;
        const blackwall::rdna2::LiftKey key = MakeLiftKey(ray, options, 0);
        SX_REQUIRE(key.options_digest == LiftOptionsDigest(ray, options, kLiftPassAbiVersion));
        // And an option that changes the module still changes the key.
        LiftOptions without{};
        without.optimize = false;
        without.host_wave_size = 32;
        SX_REQUIRE(MakeLiftKey(ray, options, 0).combined !=
                   MakeLiftKey(ray, without, 0).combined);
    }

    std::cout << "[test_f57_scoped_cache_keys] all checks passed\n";
    return 0;
}
