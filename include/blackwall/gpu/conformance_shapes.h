// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #592: six hand-built DXIL compute shapes for known driver-miscompile
// patterns, each with an independent CPU reference, and the attribution
// reporting helpers the RDNA2 conformance runner uses.
//
// The shapes do not come through the RDNA2 lifter. Each one is a small SM 6.6
// compute module that writes one 32-lane UAV tile (32 lanes, four dwords per
// lane, dword index `lane * 4 + word`). A live adapter runs the module and the
// runner compares its output with the CPU reference below:
//
//   * driver_fma_contraction   f32 multiply followed by an add whose exact
//                              product needs more than 24 bits, so a compiler
//                              that contracts the pair changes the result;
//   * driver_signed_zero       f32 subtraction from +0.0 and addition of +0.0
//                              over +0.0, -0.0 and ordinary values, so a fold
//                              that ignores the sign of zero changes it;
//   * driver_nan_compare       ordered/NaN f32 compare predicates over NaN,
//                              infinity, -1.0 and -0.0;
//   * driver_i32_signed_div    signed 32-bit division with negative operands
//                              and a computed remainder;
//   * driver_i64_unsigned_div  64-bit unsigned division and remainder with
//                              the high bit set and wide operands;
//   * driver_i64_loop_carry    a loop-carried 64-bit accumulator in a counted
//                              loop with a 64-bit unsigned compare.
//
// A shape returning a different tile is a finding for that shape. The
// attribution mode in the runner prints one line per shape with its result and
// whether the CPU reference matched.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace blackwall::gpu::conformance {

inline constexpr uint32_t kShapeLanes = 32;
inline constexpr uint32_t kShapeDwordsPerLane = 4;
inline constexpr uint32_t kShapeDwords = kShapeLanes * kShapeDwordsPerLane;

// One shape: the name the runner reports, what pattern it exercises, the
// container builder and the CPU reference over the same 32-lane tile.
struct Shape {
    const char* name;
    const char* family;
    const char* pattern;
    const char* summary;
    std::vector<uint8_t> (*build)();
    void (*reference)(uint32_t* out);
};

// The six shapes in the fixed order the runner and the attribution summary
// report them.
const std::vector<Shape>& DriverMiscompileShapes();

// Builds one shape's DXIL container (a `DXBC` container with SFI0, ISG1, OSG1,
// PSV0 and DXIL parts, compute shader model 6.6, one raw UAV at u0 space 0).
// Returns an empty vector for an unknown shape.
std::vector<uint8_t> BuildShapeContainer(const Shape& shape);

// Whether `out` holds the standard shape tile for `name` (used by the
// runner to label an attribution result).
const Shape* FindShape(const char* name);

// The `cpu_ref` field of an attribution line for a shape result: `matched`
// when the shape passed (the adapter's output equalled the CPU reference),
// `mismatched` when it was a finding, and `n/a` for a skip or a failure.
const char* CpuReferenceLabel(const char* result) noexcept;

// One `[blackwall-conformance-attribution]` line:
//   [blackwall-conformance-attribution] adapter="..." shape=<name>
//       result=pass|finding|skip|fail cpu_ref=matched|mismatched|n/a
std::string AttributionLine(const std::string& adapter, const char* shape, const char* result,
                            const char* cpu_ref);

struct AttributionTally {
    uint32_t adapters = 0;
    uint32_t shapes = 0;
    uint32_t matched = 0;
    uint32_t mismatched = 0;
    uint32_t skipped = 0;
    uint32_t failed = 0;
};

// One `[blackwall-conformance-attribution-summary]` line with the totals of
// every adapter's shape runs.
std::string AttributionSummaryLine(const AttributionTally& tally);

}  // namespace blackwall::gpu::conformance
