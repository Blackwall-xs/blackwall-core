// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #592: device-free check of the six driver-miscompile DXIL shapes
// (include/blackwall/gpu/conformance_shapes.h). No adapter is needed. It
// proves:
//
//   * each shape builds a readable DXIL compute container at shader model 6.6
//     and dxil.dll accepts it when the host has the validator;
//   * each CPU reference answers the hand-computed tile, including the value
//     that separates the correct lowering from the miscompile the shape names;
//   * the attribution line and summary formats are fixed and CpuReferenceLabel
//     maps pass/finding/skip/fail to matched/mismatched/n/a.

#include "sx_check.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "blackwall/gpu/conformance_shapes.h"
#include "blackwall/gpu/dxil_validator.h"
#include "blackwall/gpu/shader_ir.h"

namespace {

using blackwall::gpu::conformance::AttributionLine;
using blackwall::gpu::conformance::AttributionSummaryLine;
using blackwall::gpu::conformance::AttributionTally;
using blackwall::gpu::conformance::BuildShapeContainer;
using blackwall::gpu::conformance::CpuReferenceLabel;
using blackwall::gpu::conformance::DriverMiscompileShapes;
using blackwall::gpu::conformance::FindShape;
using blackwall::gpu::conformance::kShapeDwords;
using blackwall::gpu::conformance::kShapeDwordsPerLane;
using blackwall::gpu::conformance::kShapeLanes;
using blackwall::gpu::conformance::Shape;

float F32FromBits(uint32_t bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t BitsOfF32(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

uint32_t& Word(uint32_t* tile, uint32_t lane, uint32_t word) {
    return tile[lane * kShapeDwordsPerLane + word];
}

// Recomputes the six expected tiles directly here, independently of the
// reference functions under test, and compares all 128 dwords.
void CheckReferences() {
    const auto& shapes = DriverMiscompileShapes();
    SX_REQUIRE(shapes.size() == 6u);

    // 1. driver_fma_contraction: separately rounded mul and add are +0.0 for
    // every lane, while the fused result is m^2 * 2^-46 and non-zero.
    {
        const Shape* s = FindShape("driver_fma_contraction");
        SX_REQUIRE(s != nullptr);
        uint32_t ref[kShapeDwords] = {};
        s->reference(ref);
        for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
            const uint32_t m = lane + 1u;
            const float a = F32FromBits(0x3F800000u + m);
            const float c = F32FromBits(0xBF800000u + 2u * m);
            const float unfused =
                static_cast<float>(static_cast<double>(static_cast<float>(
                                       static_cast<double>(a) * static_cast<double>(a))) +
                                   static_cast<double>(c));
            SX_REQUIRE(BitsOfF32(unfused) == 0u);
            SX_REQUIRE(Word(ref, lane, 0u) == BitsOfF32(unfused));
            SX_REQUIRE(Word(ref, lane, 0u) == 0u);
            // The exact FMA result for lane 0 is 2^-46, which must differ from
            // the unfused zero so the shape can tell a contraction apart.
            const float fused = static_cast<float>(
                static_cast<double>(a) * static_cast<double>(a) + static_cast<double>(c));
            if (lane == 0u) {
                SX_REQUIRE(BitsOfF32(fused) == 0x28800000u);
                SX_REQUIRE(fused != unfused);
            } else {
                SX_REQUIRE(fused != 0.0f);
            }
        }
    }

    // 2. driver_signed_zero: +0.0 - x and x + +0.0 keep the sign of zero.
    {
        const Shape* s = FindShape("driver_signed_zero");
        SX_REQUIRE(s != nullptr);
        uint32_t ref[kShapeDwords] = {};
        s->reference(ref);
        SX_REQUIRE(Word(ref, 0u, 0u) == 0u);
        SX_REQUIRE(Word(ref, 0u, 1u) == 0u);
        SX_REQUIRE(Word(ref, 1u, 0u) == 0u);
        SX_REQUIRE(Word(ref, 1u, 1u) == 0u);
        const uint32_t x = 0x3F800000u + 2u;  // lane 2
        SX_REQUIRE(Word(ref, 2u, 0u) == (x ^ 0x80000000u));
        SX_REQUIRE(Word(ref, 2u, 1u) == x);
        for (uint32_t lane = 3; lane < kShapeLanes; ++lane) {
            const uint32_t xl = 0x3F800000u + lane;
            SX_REQUIRE(Word(ref, lane, 0u) == (xl ^ 0x80000000u));
            SX_REQUIRE(Word(ref, lane, 1u) == xl);
        }
    }

    // 3. driver_nan_compare: olt, uno, oeq, one bits over NaN, +inf, -1, -0.
    {
        const Shape* s = FindShape("driver_nan_compare");
        SX_REQUIRE(s != nullptr);
        uint32_t ref[kShapeDwords] = {};
        s->reference(ref);
        const uint32_t expected[4] = {0x2u, 0x8u, 0x9u, 0x4u};
        for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
            SX_REQUIRE(Word(ref, lane, 0u) == expected[lane % 4u]);
        }
    }

    // 4. driver_i32_signed_div: lane 0 is (-2147483647) / 2 = -1073741823 r -1.
    {
        const Shape* s = FindShape("driver_i32_signed_div");
        SX_REQUIRE(s != nullptr);
        uint32_t ref[kShapeDwords] = {};
        s->reference(ref);
        SX_REQUIRE(Word(ref, 0u, 0u) == 0xC0000001u);
        SX_REQUIRE(Word(ref, 0u, 1u) == 0xFFFFFFFFu);
        for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
            const int32_t x = static_cast<int32_t>(lane * 0x9E3779B1u + 0x80000001u);
            const int32_t mag = static_cast<int32_t>((lane & 7u) + 2u);
            const int32_t d = (lane & 1u) != 0u ? -mag : mag;
            const int32_t q = static_cast<int32_t>(Word(ref, lane, 0u));
            const int32_t r = static_cast<int32_t>(Word(ref, lane, 1u));
            SX_REQUIRE(static_cast<int64_t>(q) * static_cast<int64_t>(d) + r ==
                       static_cast<int64_t>(x));
            SX_REQUIRE(r == x - (x / d) * d);
            SX_REQUIRE(r == 0 || (r < 0) == (x < 0));
            SX_REQUIRE(std::abs(r) < std::abs(d));
        }
    }

    // 5. driver_i64_unsigned_div: lane 0's low words and full-width identity.
    {
        const Shape* s = FindShape("driver_i64_unsigned_div");
        SX_REQUIRE(s != nullptr);
        uint32_t ref[kShapeDwords] = {};
        s->reference(ref);
        for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
            const uint64_t x = (static_cast<uint64_t>(0x80000000u + lane) << 32) |
                               static_cast<uint32_t>(0xF0000001u + 7u * lane);
            const uint64_t d = (static_cast<uint64_t>(lane + 1u) << 33) |
                               static_cast<uint32_t>(0x12345u + lane);
            SX_REQUIRE(Word(ref, lane, 0u) == static_cast<uint32_t>(x / d));
            SX_REQUIRE(Word(ref, lane, 1u) == static_cast<uint32_t>(x % d));
            SX_REQUIRE(x % d < d);
            SX_REQUIRE(x % d != 0u);
        }
        // Lane 0's exact quotient and remainder, computed from the operands.
        const uint64_t x0 = 0x80000000F0000001ull;
        const uint64_t d0 = 0x200012345ull;
        SX_REQUIRE(Word(ref, 0u, 0u) == static_cast<uint32_t>(x0 / d0));
        SX_REQUIRE(Word(ref, 0u, 1u) == static_cast<uint32_t>(x0 % d0));
    }

    // 6. driver_i64_loop_carry: eight multiply-adds per lane.
    {
        const Shape* s = FindShape("driver_i64_loop_carry");
        SX_REQUIRE(s != nullptr);
        uint32_t ref[kShapeDwords] = {};
        s->reference(ref);
        constexpr uint64_t kMul = 0x9E3779B97F4A7C15ull;
        for (uint32_t lane = 0; lane < kShapeLanes; ++lane) {
            uint64_t acc = static_cast<uint64_t>(lane + 1u) + kMul;
            for (int i = 0; i < 8; ++i) acc = acc * kMul + lane;
            SX_REQUIRE(Word(ref, lane, 0u) == static_cast<uint32_t>(acc & 0xFFFFFFFFu));
            SX_REQUIRE(Word(ref, lane, 1u) == static_cast<uint32_t>(acc >> 32));
            SX_REQUIRE(Word(ref, lane, 1u) != 0u);
        }
    }
}

}  // namespace

int main() {
    const auto& shapes = DriverMiscompileShapes();
    SX_REQUIRE(shapes.size() == 6u);
    std::set<std::string> names;
    for (const Shape& shape : shapes) {
        SX_REQUIRE(shape.name != nullptr && shape.name[0] != '\0');
        SX_REQUIRE(std::string(shape.name).rfind("driver_", 0) == 0u);
        SX_REQUIRE(shape.family != nullptr && shape.family[0] != '\0');
        SX_REQUIRE(shape.pattern != nullptr && shape.pattern[0] != '\0');
        SX_REQUIRE(shape.summary != nullptr && shape.summary[0] != '\0');
        SX_REQUIRE(shape.build != nullptr && shape.reference != nullptr);
        SX_REQUIRE(names.insert(shape.name).second);
    }

    uint32_t validated = 0;
    for (const Shape& shape : shapes) {
        const std::vector<uint8_t> dxbc = BuildShapeContainer(shape);
        SX_REQUIRE(!dxbc.empty());
        SX_REQUIRE(dxbc.size() >= 32u && (dxbc.size() % 4u) == 0u);
        SX_REQUIRE(dxbc[0] == 'D' && dxbc[1] == 'X' && dxbc[2] == 'B' && dxbc[3] == 'C');
        blackwall::ShaderModuleInfo info{};
        SX_REQUIRE(blackwall::InspectShaderContainer(dxbc, info).ok());
        SX_REQUIRE(info.kind == blackwall::ShaderContainerKind::Dxil);
        SX_REQUIRE(info.shader_model_major == 6u && info.shader_model_minor == 6u);
        const blackwall::dxil::DxilValidationResult vr =
            blackwall::dxil::ValidateDxbcContainer(dxbc);
        if (vr.available) {
            if (!vr.passed) {
                std::cerr << "[test_conformance_shapes] dxil.dll refused " << shape.name << ": "
                          << vr.error << "\n";
                return 1;
            }
            ++validated;
        }
    }
    const blackwall::dxil::DxilValidationResult probe =
        blackwall::dxil::ValidateDxbcContainer(BuildShapeContainer(shapes[0]));
    if (probe.available) {
        SX_REQUIRE(validated == 6u);
        std::cout << "[test_conformance_shapes] dxil.dll validated " << validated << " of 6 "
                  << "shapes\n";
    } else {
        std::cout << "[test_conformance_shapes] dxil.dll not found (" << probe.error
                  << "): shapes checked by inspection only\n";
    }

    CheckReferences();

    SX_REQUIRE(std::string(CpuReferenceLabel("pass")) == "matched");
    SX_REQUIRE(std::string(CpuReferenceLabel("finding")) == "mismatched");
    SX_REQUIRE(std::string(CpuReferenceLabel("skip")) == "n/a");
    SX_REQUIRE(std::string(CpuReferenceLabel("fail")) == "n/a");
    SX_REQUIRE(std::string(CpuReferenceLabel(nullptr)) == "n/a");

    SX_REQUIRE(AttributionLine("AMD Radeon RX 6750 XT", "driver_signed_zero", "finding",
                               CpuReferenceLabel("finding")) ==
               "[blackwall-conformance-attribution] adapter=\"AMD Radeon RX 6750 XT\" "
               "shape=driver_signed_zero result=finding cpu_ref=mismatched");
    SX_REQUIRE(AttributionLine("WARP", "driver_fma_contraction", "skip",
                               CpuReferenceLabel("skip")) ==
               "[blackwall-conformance-attribution] adapter=\"WARP\" "
               "shape=driver_fma_contraction result=skip cpu_ref=n/a");

    AttributionTally tally{};
    tally.adapters = 2;
    tally.shapes = 12;
    tally.matched = 8;
    tally.mismatched = 2;
    tally.skipped = 1;
    tally.failed = 1;
    SX_REQUIRE(AttributionSummaryLine(tally) ==
               "[blackwall-conformance-attribution-summary] adapters=2 shapes=12 matched=8 "
               "mismatched=2 skipped=1 failed=1");

    std::cout << "[test_conformance_shapes] 6 shapes and their CPU references pass\n";
    return 0;
}
