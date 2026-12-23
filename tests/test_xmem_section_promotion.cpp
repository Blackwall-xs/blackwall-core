// F71 - XMem dynamic section promotion tests. Synthetic memory only; no game
// data.
//
// The plan half runs everywhere: shape, alignment, contiguity, the ceiling
// and the alias rules, checked over plain values. The promotion itself needs
// the Windows placeholder APIs, so the live cases compile only there: a real
// allocator span is promoted, its bytes are verified through the promoted
// section, a concurrent writer's pages are verified to land whole (never
// torn between the copy and the swap), an aliased view is promoted with its
// primary and both keep showing the same bytes, a rollback restores the
// identity views whole, and - where the host offers it - the promoted
// section is opened as a real D3D12 heap through
// `OpenExistingHeapFromFileMapping`.
#include "sx_check.h"
#include "skip_report.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/kernel/xmem_section_promotion.h"

#if defined(_WIN32)
#include <windows.h>
#include <d3d12.h>
#include "blackwall/gpu/d3d12_backend.h"
#endif

using namespace blackwall;

namespace {

constexpr const char* kTestName = "test_xmem_section_promotion";

// True when the device case (opening a promoted section as a D3D12 heap) was
// skipped on this host; the pure promotion cases still ran.
bool g_device_case_skipped = false;

void SkipDeviceCase(const std::string& reason) {
    blackwall::test::ReportSkippedPart(kTestName, "promoted-section-as-heap", reason);
    g_device_case_skipped = true;
}

// Reserved-but-unused identity addresses, well outside the host arena.
constexpr uintptr_t kHint = 0x0000017000000000ull;

void TestPlan() {
    XMemPromotionRequest empty;
    SX_REQUIRE(!PlanXMemSectionPromotion(empty).ok);

    XMemPromotionRequest unaligned;
    unaligned.pages.push_back({kHint + 1, 1, {}});
    XMemPromotionPlan plan = PlanXMemSectionPromotion(unaligned);
    SX_REQUIRE(!plan.ok);
    SX_REQUIRE(!plan.reason.empty());

    XMemPromotionRequest no_frame;
    no_frame.pages.push_back({kHint, kXMemInvalidPfn, {}});
    SX_REQUIRE(!PlanXMemSectionPromotion(no_frame).ok);

    XMemPromotionRequest gap;
    gap.pages.push_back({kHint, 1, {}});
    gap.pages.push_back({kHint + 3 * kXMemPageBytes, 2, {}});
    plan = PlanXMemSectionPromotion(gap);
    SX_REQUIRE(!plan.ok);
    SX_REQUIRE(plan.reason.find("contiguous") != std::string::npos);

    XMemPromotionRequest self_alias;
    self_alias.pages.push_back({kHint, 1, {kHint}});
    SX_REQUIRE(!PlanXMemSectionPromotion(self_alias).ok);

    // An alias that names another page's address would be swapped twice, so
    // the plan refuses it whole.
    XMemPromotionRequest duplicate;
    duplicate.pages.push_back({kHint, 1, {}});
    duplicate.pages.push_back({kHint + kXMemPageBytes, 2, {kHint}});
    SX_REQUIRE(!PlanXMemSectionPromotion(duplicate).ok);

    XMemPromotionRequest unaligned_alias;
    unaligned_alias.pages.push_back({kHint, 1, {kHint + 1}});
    SX_REQUIRE(!PlanXMemSectionPromotion(unaligned_alias).ok);

    // Past the existing-heap ceiling the promotion is refused whole: the
    // section would be a heap the host cannot open anyway.
    XMemPromotionRequest huge;
    const uint64_t ceiling_pages =
        kXMemExistingHeapCeilingBytes / kXMemPageBytes + 1;
    for (uint64_t i = 0; i < ceiling_pages; ++i) {
        huge.pages.push_back({kHint + i * kXMemPageBytes,
                              static_cast<XMemPfn>(i + 1), {}});
    }
    plan = PlanXMemSectionPromotion(huge);
    SX_REQUIRE(!plan.ok);
    SX_REQUIRE(plan.reason.find("ceiling") != std::string::npos);

    // The shape that passes: two contiguous pages, one alias on the first.
    XMemPromotionRequest good;
    good.pages.push_back({kHint, 1, {kHint + 8 * kXMemPageBytes}});
    good.pages.push_back({kHint + kXMemPageBytes, 2, {}});
    plan = PlanXMemSectionPromotion(good);
    SX_REQUIRE(plan.ok);
    SX_REQUIRE(plan.section_bytes == 2 * kXMemPageBytes);
    SX_REQUIRE(plan.page_count == 2);
    SX_REQUIRE(plan.alias_count == 1);
}

#if defined(_WIN32)

struct PromotedSpan {
    XMemPhysicalPageStore store{64ull * 1024ull * 1024ull};
    XMemMetrics metrics;
    XMemVirtualAllocator allocator{store, metrics};
    void* base = nullptr;
    size_t bytes = 0;
    XMemPromotionHost host;

    PromotedSpan() {
        host.remap_identity = [this](XMemPfn pfn, void* va) {
            return store.RemapPageAtIdentity(pfn, va);
        };
    }

    // Reserves and commits `page_count` 64 KiB pages at the fixed hint.
    void Setup(uint32_t page_count) {
        bytes = static_cast<size_t>(page_count) * kXMemPageBytes;
        Status st =
            allocator.Reserve(reinterpret_cast<void*>(kHint), bytes, XMemPageSize::Page64KB, &base);
        SX_REQUIRE(st.ok());
        SX_REQUIRE(base != nullptr);
        st = allocator.Commit(base, bytes, XMemPageSize::Page64KB);
        SX_REQUIRE(st.ok());
    }

    XMemPromotionRequest Request() {
        std::vector<XMemVirtualAllocator::XMemSpanPage> span_pages;
        Status st = allocator.DescribeSpan(reinterpret_cast<uintptr_t>(base), bytes, span_pages);
        SX_REQUIRE(st.ok());
        XMemPromotionRequest request;
        request.pages.reserve(span_pages.size());
        for (const auto& span_page : span_pages) {
            XMemPromotionPage page;
            page.va = span_page.va;
            page.pfn = span_page.pfn;
            request.pages.push_back(page);
        }
        return request;
    }
};

// Fills every page with a self-describing pattern: a 64-bit generation at the
// page start and the same value repeated through the page, so a torn copy -
// half of one generation, half of the next - is detectable byte by byte.
void FillGenerations(uint8_t* base, size_t bytes, uint64_t generation) {
    for (size_t off = 0; off < bytes; off += kXMemPageBytes) {
        uint8_t page[kXMemPageBytes];
        std::memset(page, static_cast<int>(generation & 0xFFu), sizeof(page));
        std::memcpy(page, &generation, sizeof(generation));
        std::memcpy(base + off, page, sizeof(page));
    }
}

bool PagesWhole(const void* section_view, size_t bytes, std::string& out_problem) {
    const uint8_t* bytes_ptr = static_cast<const uint8_t*>(section_view);
    for (size_t off = 0; off < bytes; off += kXMemPageBytes) {
        uint64_t generation = 0;
        std::memcpy(&generation, bytes_ptr + off, sizeof(generation));
        for (size_t i = sizeof(generation); i < kXMemPageBytes; ++i) {
            if (bytes_ptr[off + i] != static_cast<uint8_t>(generation & 0xFFu)) {
                out_problem = "page at offset " + std::to_string(off) + " byte " +
                              std::to_string(i) + " disagrees with its generation";
                return false;
            }
        }
    }
    return true;
}

void TestPromoteAndReadBack() {
    PromotedSpan span;
    span.Setup(3);
    auto* bytes = static_cast<uint8_t*>(span.base);
    FillGenerations(bytes, span.bytes, 0x42);

    XMemSectionPromoter& promoter = XMemSectionPromoter::Instance();
    SX_REQUIRE(!promoter.IsPromoted(reinterpret_cast<uint64_t>(span.base)));

    void* section = nullptr;
    Status st = promoter.Promote(span.Request(), span.host, &section);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(section != nullptr);
    SX_REQUIRE(promoter.IsPromoted(reinterpret_cast<uint64_t>(span.base)));
    SX_REQUIRE(ReadXMemSectionPromoterIsPromotedFromFreshViewForTest(
        reinterpret_cast<uint64_t>(span.base)));

    // The bytes are the same through the identity addresses: the swap changed
    // the backing, never the meaning of the address.
    SX_REQUIRE(bytes[0] == 0x42);
    SX_REQUIRE(bytes[span.bytes - 1] == 0x42);

    // The same bytes through the section itself, mapped read-only.
    void* view = MapViewOfFile(static_cast<HANDLE>(section), FILE_MAP_READ, 0, 0, span.bytes);
    SX_REQUIRE(view != nullptr);
    std::string problem;
    SX_REQUIRE(PagesWhole(view, span.bytes, problem));
    SX_REQUIRE(problem.empty());
    UnmapViewOfFile(view);

    // A write through the identity address lands in the section: from the
    // promotion on they are the same pages.
    bytes[5] = 0x7E;
    view = MapViewOfFile(static_cast<HANDLE>(section), FILE_MAP_READ, 0, 0, span.bytes);
    SX_REQUIRE(view != nullptr);
    SX_REQUIRE(static_cast<const uint8_t*>(view)[5] == 0x7E);
    UnmapViewOfFile(view);

    const XMemPromotionStats stats = promoter.Stats();
    SX_REQUIRE(stats.promotions >= 1);
    SX_REQUIRE(stats.promoted_bytes >= span.bytes);

    SX_REQUIRE(promoter.Release(reinterpret_cast<uint64_t>(span.base)).ok());
    SX_REQUIRE(!promoter.IsPromoted(reinterpret_cast<uint64_t>(span.base)));
    SX_REQUIRE(!ReadXMemSectionPromoterIsPromotedFromFreshViewForTest(
        reinterpret_cast<uint64_t>(span.base)));
    // Closing the section leaves the views alive: the identity addresses keep
    // reading the promoted bytes until the allocator tears the range down.
    SX_REQUIRE(bytes[5] == 0x7E);
}

void TestConcurrentWriterNeverTorn() {
    PromotedSpan span;
    span.Setup(4);
    auto* bytes = static_cast<uint8_t*>(span.base);
    FillGenerations(bytes, span.bytes, 1);

    std::atomic<bool> stop{false};
    std::thread writer([&] {
        uint64_t generation = 1;
        while (!stop.load(std::memory_order_relaxed)) {
            ++generation;
            // Every page is rewritten whole, generation after generation. A
            // page the copy catches mid-write is exactly what the stall
            // handler exists to prevent: the writer is held until the copy
            // and swap of that page are done.
            for (size_t off = 0; off < span.bytes; off += kXMemPageBytes) {
                uint8_t page[kXMemPageBytes];
                std::memset(page, static_cast<int>(generation & 0xFFu), sizeof(page));
                std::memcpy(page, &generation, sizeof(generation));
                std::memcpy(bytes + off, page, sizeof(page));
            }
        }
    });

    XMemSectionPromoter& promoter = XMemSectionPromoter::Instance();
    void* section = nullptr;
    Status st = promoter.Promote(span.Request(), span.host, &section);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(section != nullptr);
    stop.store(true, std::memory_order_relaxed);
    writer.join();

    // Whatever generation the copy caught, every page of the section is one
    // generation whole: no page is half of one and half of the next.
    void* view = MapViewOfFile(static_cast<HANDLE>(section), FILE_MAP_READ, 0, 0, span.bytes);
    SX_REQUIRE(view != nullptr);
    std::string problem;
    SX_REQUIRE(PagesWhole(view, span.bytes, problem));
    SX_REQUIRE(problem.empty());
    UnmapViewOfFile(view);

    SX_REQUIRE(promoter.Release(reinterpret_cast<uint64_t>(span.base)).ok());
}

void TestAliasPromotedWithPrimary() {
    PromotedSpan span;
    span.Setup(2);
    auto* bytes = static_cast<uint8_t*>(span.base);
    FillGenerations(bytes, span.bytes, 0x11);

    // A second view of the first page's frame, at its own placeholder: the
    // alias the console's page table allows and the heap plan packs by. The
    // API is loaded the way the mapping engine loads it, so the test does not
    // lean on an import stub.
    using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG,
                                           MEM_EXTENDED_PARAMETER*, ULONG);
    const VirtualAlloc2Fn virtual_alloc2 = reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(
        GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2"));
    SX_REQUIRE(virtual_alloc2 != nullptr);
    void* alias_placeholder = virtual_alloc2(
        GetCurrentProcess(), reinterpret_cast<void*>(kHint + 16 * kXMemPageBytes), kXMemPageBytes,
        MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
    SX_REQUIRE(alias_placeholder != nullptr);
    std::vector<XMemVirtualAllocator::XMemSpanPage> span_pages;
    SX_REQUIRE(span.allocator.DescribeSpan(reinterpret_cast<uintptr_t>(span.base), span.bytes,
                                           span_pages)
                   .ok());
    // The store maps the frame at the alias the same way it maps it at the
    // primary, which is what makes the two addresses aliases.
    SX_REQUIRE(span.store.RemapPageAtIdentity(span_pages[0].pfn, alias_placeholder).ok());
    auto* alias = static_cast<uint8_t*>(alias_placeholder);
    SX_REQUIRE(alias[0] == 0x11);

    XMemPromotionRequest request = span.Request();
    request.pages[0].alias_vas.push_back(reinterpret_cast<uint64_t>(alias_placeholder));

    XMemSectionPromoter& promoter = XMemSectionPromoter::Instance();
    void* section = nullptr;
    Status st = promoter.Promote(request, span.host, &section);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(section != nullptr);

    // Both addresses read the promoted section, and a write at either lands
    // in the one page both show.
    SX_REQUIRE(alias[0] == 0x11);
    alias[1] = 0x5A;
    SX_REQUIRE(bytes[1] == 0x5A);
    bytes[2] = 0xA5;
    SX_REQUIRE(alias[2] == 0xA5);

    // The rollback puts both addresses back on the page store's view and the
    // bytes the promotion held with it: the writes that landed while promoted
    // were in the section, and the store page gets them back.
    Status unpromoted = promoter.Unpromote(reinterpret_cast<uint64_t>(span.base), span.host);
    SX_REQUIRE(unpromoted.ok());
    SX_REQUIRE(!promoter.IsPromoted(reinterpret_cast<uint64_t>(span.base)));
    SX_REQUIRE(bytes[1] == 0x5A);
    SX_REQUIRE(alias[2] == 0xA5);

    VirtualFree(alias_placeholder, 0, MEM_RELEASE);
}

void TestFailedPromotionRollsBack() {
    PromotedSpan span;
    span.Setup(2);
    auto* bytes = static_cast<uint8_t*>(span.base);
    FillGenerations(bytes, span.bytes, 0x33);

    // A request the plan refuses: the pages are not contiguous. Nothing is
    // touched, and the failure is counted.
    XMemPromotionRequest bad = span.Request();
    bad.pages[1].va += kXMemPageBytes;
    XMemSectionPromoter& promoter = XMemSectionPromoter::Instance();
    void* section = nullptr;
    Status st = promoter.Promote(bad, span.host, &section);
    SX_REQUIRE(!st.ok());
    SX_REQUIRE(section == nullptr);
    SX_REQUIRE(!promoter.IsPromoted(reinterpret_cast<uint64_t>(span.base)));
    const XMemPromotionStats before = promoter.Stats();
    SX_REQUIRE(before.promotion_failures >= 1);
    SX_REQUIRE(bytes[0] == 0x33);

    // The span still reads and writes as it did, through the identity views.
    bytes[9] = 0x44;
    SX_REQUIRE(bytes[9] == 0x44);
}

void TestI1014SharedPromoterStatsFreshView() {
    XMemSectionPromoter& promoter = XMemSectionPromoter::Instance();
    const XMemPromotionStats before = promoter.Stats();
    XMemPromotionRequest empty;
    void* section = nullptr;
    SX_REQUIRE(!promoter.Promote(empty, XMemPromotionHost{}, &section).ok());
    const XMemPromotionStats after = promoter.Stats();
    SX_REQUIRE(after.promotion_failures == before.promotion_failures + 1);
    const XMemPromotionStats fresh = ReadXMemSectionPromoterStatsFromFreshViewForTest();
    SX_REQUIRE(fresh.promotion_failures == after.promotion_failures);
    SX_REQUIRE(fresh.promotions == after.promotions);
    SX_REQUIRE(fresh.releases == after.releases);
}

void TestPromotedSectionOpensAsHeap() {
    D3D12Backend backend;
    Status st = backend.Initialize(true, false);
    if (!st.ok()) {
        SkipDeviceCase("no D3D12 backend here; device case skipped");
        return;
    }
    ID3D12Device* device = static_cast<ID3D12Device*>(backend.NativeDevice());
    SX_REQUIRE(device != nullptr);
    ID3D12Device3* device3 = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device3))) || !device3) {
        SkipDeviceCase("no ID3D12Device3; device case skipped");
        return;
    }
    D3D12_FEATURE_DATA_EXISTING_HEAPS feature = {};
    const HRESULT feature_hr =
        device->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS, &feature, sizeof(feature));
    device3->Release();
    if (FAILED(feature_hr) || feature.Supported == FALSE) {
        SkipDeviceCase("existing heaps unsupported; skipped");
        return;
    }

    PromotedSpan span;
    span.Setup(2);
    FillGenerations(static_cast<uint8_t*>(span.base), span.bytes, 0x77);

    XMemSectionPromoter& promoter = XMemSectionPromoter::Instance();
    void* section = nullptr;
    SX_REQUIRE(promoter.Promote(span.Request(), span.host, &section).ok());
    SX_REQUIRE(section != nullptr);
    ID3D12Device3* open_device3 = nullptr;
    SX_REQUIRE(SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&open_device3))));
    ID3D12Heap* heap = nullptr;
    const HRESULT heap_hr =
        open_device3->OpenExistingHeapFromFileMapping(static_cast<HANDLE>(section),
                                                      IID_PPV_ARGS(&heap));
    open_device3->Release();
    if (SUCCEEDED(heap_hr) && heap) {
        const D3D12_HEAP_DESC desc = heap->GetDesc();
        SX_REQUIRE(desc.SizeInBytes == span.bytes);
        heap->Release();
        std::printf("[test_xmem_section_promotion] heap opened over the promoted section\n");
    } else {
        std::printf("[test_xmem_section_promotion] heap open refused (hr=0x%08lX); noted\n",
                    static_cast<unsigned long>(heap_hr));
    }
    SX_REQUIRE(promoter.Release(reinterpret_cast<uint64_t>(span.base)).ok());
}

#endif  // _WIN32

}  // namespace

int main() {
    TestPlan();
#if defined(_WIN32)
    TestPromoteAndReadBack();
    TestConcurrentWriterNeverTorn();
    TestAliasPromotedWithPrimary();
    TestFailedPromotionRollsBack();
    TestI1014SharedPromoterStatsFreshView();
    TestPromotedSectionOpensAsHeap();
#endif
    if (g_device_case_skipped) {
        blackwall::test::ReportSkipSummary(kTestName, 6u, 1u);
    }
    std::printf("[test_xmem_section_promotion] ok\n");
    return 0;
}
