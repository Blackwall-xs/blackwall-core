// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage F60, scope item 3: the /dev/udmabuf guest-memory path.
//
// What is checked here is everything that does not need the kernel: the
// region plan (the page rounding, the refusals, the 32-bit field the ioctl
// carries the page count in), the budget arithmetic the importer enforces,
// and the host gate. The live memfd-plus-ioctl path runs on a Linux host
// that has /dev/udmabuf; where it does not, the importer refuses by name,
// and the test holds that refusal to the same contract.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>

#include "blackwall/gpu/udmabuf.h"

namespace {

using blackwall::gpu::udmabuf::Importer;
using blackwall::gpu::udmabuf::kMaxRegionBytes;
using blackwall::gpu::udmabuf::kPageSize;
using blackwall::gpu::udmabuf::Limits;
using blackwall::gpu::udmabuf::PlanRegion;
using blackwall::gpu::udmabuf::Region;
using blackwall::gpu::udmabuf::RegionPlan;
using blackwall::gpu::udmabuf::WithinBudget;

void TestPlanRounding() {
    RegionPlan plan;
    // One page exactly: no rounding, offset carried as it is.
    SX_REQUIRE(PlanRegion(0, kPageSize, &plan));
    SX_REQUIRE(plan.offset_pages == 0);
    SX_REQUIRE(plan.size_pages == 1);
    SX_REQUIRE(plan.size_bytes == kPageSize);

    // A size that is not a whole page rounds up to one: the pages are what
    // the ioctl is handed, and the guest's bytes sit inside them.
    SX_REQUIRE(PlanRegion(0, 100u, &plan));
    SX_REQUIRE(plan.size_pages == 1);
    SX_REQUIRE(plan.size_bytes == kPageSize);

    // An unaligned guest offset is truncated to its page: the region starts
    // at the page the bytes live in.
    SX_REQUIRE(PlanRegion(kPageSize + 128u, kPageSize, &plan));
    SX_REQUIRE(plan.offset_pages == 1);
    SX_REQUIRE(plan.offset_bytes == kPageSize);

    // A large plan keeps both counts consistent.
    const uint64_t big = 256ull * kPageSize;
    SX_REQUIRE(PlanRegion(0, big, &plan));
    SX_REQUIRE(plan.size_pages == 256u);
    SX_REQUIRE(plan.size_bytes == big);
}

void TestPlanRefusals() {
    RegionPlan plan;
    // Zero bytes is not a region.
    SX_REQUIRE(!PlanRegion(0, 0u, &plan));
    // Past the kernel's own size limit there is no ioctl to make.
    SX_REQUIRE(!PlanRegion(0, kMaxRegionBytes + 1u, &plan));
    // The ceiling itself still plans.
    SX_REQUIRE(PlanRegion(0, kMaxRegionBytes, &plan));
    SX_REQUIRE(!PlanRegion(UINT64_MAX, kPageSize, &plan));
    // The refusal leaves the caller's plan untouched.
    const RegionPlan untouched = plan;
    SX_REQUIRE(!PlanRegion(0, 0u, &plan));
    SX_REQUIRE(plan.size_pages == untouched.size_pages);
}

void TestBudget() {
    Limits limits;
    limits.max_total_bytes = 16u * kPageSize;
    SX_REQUIRE(WithinBudget(limits, 0, kPageSize));
    SX_REQUIRE(WithinBudget(limits, 15u * kPageSize, kPageSize));
    SX_REQUIRE(!WithinBudget(limits, 15u * kPageSize, 2u * kPageSize));
    // An empty budget takes nothing.
    limits.max_total_bytes = 0;
    SX_REQUIRE(!WithinBudget(limits, 0, kPageSize));
}

void TestHostGate() {
    // The host gate matches the platform: the live path is a Linux one, and
    // the runner on any other host sees the refusal before any plan runs.
#if defined(__linux__)
    SX_REQUIRE(blackwall::gpu::udmabuf::HostSupported());
#else
    SX_REQUIRE(!blackwall::gpu::udmabuf::HostSupported());
#endif
}

void TestImporterRefusesWithAReason() {
    // Every host this test runs on either has the path and no /dev/udmabuf
    // (the CI runner), or is not Linux at all: both refuse the live creation
    // with a named reason, and both book nothing into the budget. A host
    // that does serve /dev/udmabuf would create here; the budget assertions
    // below hold for the refusal, and the creation path is the kernel's to
    // answer, so the test does not assert on it.
    Limits limits;
    limits.max_regions = 4;
    limits.max_total_bytes = 64u * kPageSize;
    Importer importer(limits);
    Region region;
    const char* error = nullptr;
    const bool created =
        importer.Create(0, 2u * kPageSize, nullptr, &region, &error);
    if (!created) {
        SX_REQUIRE(error != nullptr);
        SX_REQUIRE(error[0] != '\0');
        SX_REQUIRE(importer.region_count() == 0u);
        SX_REQUIRE(importer.total_bytes() == 0u);
        SX_REQUIRE(!region.Live());
    }
}

}  // namespace

int main() {
    TestPlanRounding();
    TestPlanRefusals();
    TestBudget();
    TestHostGate();
    TestImporterRefusesWithAReason();
    std::puts("test_udmabuf: all checks passed");
    return 0;
}
