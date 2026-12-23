// N4 - D3D12 existing-heap probe test. Synthetic memory only; no game data.
#include "sx_check.h"
#include "skip_report.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/kernel/xmem_existing_heaps.h"
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <d3d12.h>
#pragma warning(push)
#pragma warning(disable: 4201)
#include "blackwall/gpu/d3d12_xs_abi.h"
#pragma warning(pop)
#endif

using namespace blackwall;

namespace {

#if defined(_WIN32)
template <typename... Args>
intptr_t CallGuest(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t(BLACKWALL_GDK_CALLBACK*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

constexpr int kGuestRelease = 2;
constexpr int kGuestDevCreateHeap = 28;
constexpr int kGuestDevCreatePlacedResource = 29;

// Issue #767 Part B: a placed resource over the opened heap succeeds where the
// adapter reports existing heaps and falls back otherwise, with matching
// counters. Part B's positive path needs a hardware adapter; this WARP run
// exercises whichever side the host reports and the refusal fallback when the
// feature is present.
void TestLivePlacedResourcePath() {
    _putenv_s("BLACKWALL_XMEM_OPEN_HEAP", "1");
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    uint64_t handle = 0;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &handle) == 0);
    void* native = nullptr;
    SX_REQUIRE(D3D12XboxGetNativeDevice(handle, &native) == 0);
    SX_REQUIRE(native != nullptr);
    XMemExistingHeapSupport support{};
    const XMemProbeOutcome support_outcome = XMemProbeExistingHeapSupport(native, &support);

    void* guest = nullptr;
    SX_REQUIRE(D3D12XboxCreateGuestDevice(handle, &guest) == 0);
    SX_REQUIRE(guest != nullptr);
    D3D12XBOX_HEAP_PLACEMENT_STATS before{};
    SX_REQUIRE(D3D12XboxGetHeapPlacementStats(&before) == 0);

    D3D12_HEAP_DESC heap_desc{};
    heap_desc.SizeInBytes = 64 * 1024;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    void* heap = nullptr;
    SX_REQUIRE(CallGuest(guest, kGuestDevCreateHeap, &heap_desc, static_cast<void*>(nullptr),
                         &heap) == 0);
    SX_REQUIRE(heap != nullptr);

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 4096;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    void* placed = nullptr;
    SX_REQUIRE(CallGuest(guest, kGuestDevCreatePlacedResource, heap, uintptr_t{0}, &desc,
                         uintptr_t{D3D12_RESOURCE_STATE_COMMON}, static_cast<void*>(nullptr),
                         static_cast<void*>(nullptr), &placed) == 0);
    SX_REQUIRE(placed != nullptr);

    D3D12XBOX_HEAP_PLACEMENT_STATS after{};
    SX_REQUIRE(D3D12XboxGetHeapPlacementStats(&after) == 0);
    if (support_outcome == XMemProbeOutcome::Ok) {
        SX_REQUIRE(after.OpenedHeapPlacedResources == before.OpenedHeapPlacedResources + 1);
        SX_REQUIRE(after.OpenedHeapPlacementRefusals == before.OpenedHeapPlacementRefusals);
        SX_REQUIRE(after.OpenedHeapPlacementFallbacks == before.OpenedHeapPlacementFallbacks);
        SX_REQUIRE(after.OpenedHeaps >= before.OpenedHeaps + 1);

        // A placement past the heap end is refused and falls back to the copy
        // path, with both counters moving once.
        void* refused = nullptr;
        SX_REQUIRE(CallGuest(guest, kGuestDevCreatePlacedResource, heap,
                             uintptr_t{heap_desc.SizeInBytes}, &desc,
                             uintptr_t{D3D12_RESOURCE_STATE_COMMON}, static_cast<void*>(nullptr),
                             static_cast<void*>(nullptr), &refused) == 0);
        SX_REQUIRE(refused != nullptr);
        D3D12XBOX_HEAP_PLACEMENT_STATS refused_stats{};
        SX_REQUIRE(D3D12XboxGetHeapPlacementStats(&refused_stats) == 0);
        SX_REQUIRE(refused_stats.OpenedHeapPlacedResources == after.OpenedHeapPlacedResources);
        SX_REQUIRE(refused_stats.OpenedHeapPlacementRefusals ==
                   after.OpenedHeapPlacementRefusals + 1);
        SX_REQUIRE(refused_stats.OpenedHeapPlacementFallbacks ==
                   after.OpenedHeapPlacementFallbacks + 1);
        SX_REQUIRE(refused_stats.CommittedFallbacks == after.CommittedFallbacks + 1);
        CallGuest(refused, kGuestRelease);
    } else {
        SX_REQUIRE(after.OpenedHeapPlacedResources == before.OpenedHeapPlacedResources);
        SX_REQUIRE(after.OpenedHeapPlacementFallbacks >= before.OpenedHeapPlacementFallbacks + 1);
    }

    CallGuest(placed, kGuestRelease);
    CallGuest(heap, kGuestRelease);
    CallGuest(guest, kGuestRelease);
    D3D12XboxDestroyDevice(handle);
    std::cout << "[test_xmem_existing_heaps] placed-resource path support="
              << XMemProbeOutcomeName(support_outcome)
              << " opened=" << (after.OpenedHeapPlacedResources - before.OpenedHeapPlacedResources)
              << " refusals="
              << (after.OpenedHeapPlacementRefusals - before.OpenedHeapPlacementRefusals)
              << " fallbacks="
              << (after.OpenedHeapPlacementFallbacks - before.OpenedHeapPlacementFallbacks) << "\n";
}
#endif

const XMemExistingHeapProbeRow* FindRow(const XMemExistingHeapProbeReport& report,
                                        const std::string& test) {
    for (const auto& row : report.rows) {
        if (row.test == test) {
            return &row;
        }
    }
    return nullptr;
}

}  // namespace

int main() {
    D3D12Backend backend;
    auto st = backend.Initialize(true, false);
    SX_REQUIRE(st.ok());

    XMemExistingHeapProbeReport report;
    st = RunXMemExistingHeapProbe(backend.NativeDevice(), false, report);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(report.has_device);
    SX_REQUIRE(!report.rows.empty());

    for (const auto& row : report.rows) {
        SX_REQUIRE(!row.test.empty());
        SX_REQUIRE(!row.note.empty());
        std::cout << "[test_xmem_existing_heaps] " << row.test << " "
                  << XMemProbeOutcomeName(row.outcome) << " " << row.note << "\n";
    }

    SX_REQUIRE(FindRow(report, "feature-existing-heaps") != nullptr);
    SX_REQUIRE(FindRow(report, "open-address-64mib") != nullptr);
    SX_REQUIRE(FindRow(report, "protect-while-open") != nullptr);
    SX_REQUIRE(FindRow(report, "protect-after-release") != nullptr);
    SX_REQUIRE(FindRow(report, "section-sec-reserve") != nullptr);

    if (!report.feature_supported) {
        // The adapter does not offer the mechanism: every device row must say
        // so instead of pretending it ran.
        SX_REQUIRE(FindRow(report, "open-address-64mib")->outcome == XMemProbeOutcome::Skipped);
        blackwall::test::ReportSkippedPart("test_xmem_existing_heaps", "existing-heaps-rows",
                                           "existing heaps unsupported on this host; the four "
                                           "device rows were skipped");
        blackwall::test::ReportSkipSummary("test_xmem_existing_heaps", 1u, 4u);
    } else {
        const auto* open = FindRow(report, "open-address-64mib");
        SX_REQUIRE(open->outcome == XMemProbeOutcome::Ok);
        SX_REQUIRE(!open->note.empty());

        // The invariant N4 depends on: while a heap stands, the OS refuses to
        // change protection on those pages; after the release it accepts again.
        const auto* protect = FindRow(report, "protect-while-open");
        SX_REQUIRE(protect->outcome == XMemProbeOutcome::Refused);
        SX_REQUIRE(protect->from_win32_error);
        SX_REQUIRE(protect->error == 87);

        const auto* after = FindRow(report, "protect-after-release");
        SX_REQUIRE(after->outcome == XMemProbeOutcome::Ok);

        const auto* reserve = FindRow(report, "section-sec-reserve");
        SX_REQUIRE(reserve->outcome == XMemProbeOutcome::Refused);
        SX_REQUIRE(!reserve->from_win32_error);
        SX_REQUIRE(reserve->error == static_cast<long>(0x80070057L));  // E_INVALIDARG

        const std::size_t skipped_rows = report.Count(XMemProbeOutcome::Skipped);
        std::cout << "[test_xmem_existing_heaps] ok rows=" << report.rows.size()
                  << " ok=" << report.Count(XMemProbeOutcome::Ok)
                  << " refused=" << report.Count(XMemProbeOutcome::Refused)
                  << " skipped=" << skipped_rows << "\n";
        if (skipped_rows != 0) {
            blackwall::test::ReportSkippedPart(
                "test_xmem_existing_heaps", "optional-probe-rows",
                std::to_string(skipped_rows) + " probe row(s) skipped on this host");
            blackwall::test::ReportSkipSummary(
                "test_xmem_existing_heaps",
                static_cast<unsigned>(report.rows.size() - skipped_rows),
                static_cast<unsigned>(skipped_rows));
        }
    }

#if defined(_WIN32)
    TestLivePlacedResourcePath();
#endif
    return 0;
}
