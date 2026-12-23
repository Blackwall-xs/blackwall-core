// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sx_check.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <system_error>
#include <vector>

#include "blackwall/kernel/xmemory.h"
#include "blackwall/kernel/xruntime.h"
#include "blackwall/loader/package_vfs.h"

namespace {

void TestFutexWaitvBoundaryHandling() {
    using namespace blackwall;
    const auto errc = [](std::errc code) {
        return static_cast<int>(std::make_error_code(code).value());
    };
    struct Fake {
        uint32_t first = 0;
        uint32_t second = 0;
        int waitv_calls = 0;
        int fallback_calls = 0;
        int waitv_return = -1;
        int waitv_error = 0;
        int fallback_return = -1;
        int fallback_error = 0;
        uint32_t last_count = 0;
        uint64_t last_timeout = 0;
    } fake;
    auto waitv = [](void* context, const XFutexWait* /*waits*/, uint32_t count,
                    uint64_t timeout_ns, int* out_error) {
        auto* state = static_cast<Fake*>(context);
        ++state->waitv_calls;
        state->last_count = count;
        state->last_timeout = timeout_ns;
        if (out_error != nullptr) *out_error = state->waitv_error;
        return state->waitv_return;
    };
    auto fallback = [](void* context, const XFutexWait* /*waits*/, uint32_t count,
                       uint64_t timeout_ns, int* out_error) {
        auto* state = static_cast<Fake*>(context);
        ++state->fallback_calls;
        state->last_count = count;
        state->last_timeout = timeout_ns;
        if (out_error != nullptr) *out_error = state->fallback_error;
        return state->fallback_return;
    };
    XFutexWaitvOps ops;
    ops.context = &fake;
    ops.waitv = waitv;
    ops.fallback = fallback;
    XFutexWait items[2]{{&fake.first, 0}, {&fake.second, 0}};

    XFutexWaitResult result = FutexWaitMultiple(nullptr, 1, 1000, ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::Error);
    SX_REQUIRE(result.error == errc(std::errc::invalid_argument));
    result = FutexWaitMultiple(items, 0, 1000, ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::Error);
    SX_REQUIRE(result.error == errc(std::errc::invalid_argument));
    result = FutexWaitMultiple(items, kXFutexWaitvMax + 1, 1000, ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::Error);
    SX_REQUIRE(result.error == errc(std::errc::invalid_argument));
    XFutexWait bad_item{nullptr, 0};
    result = FutexWaitMultiple(&bad_item, 1, 1000, ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::Error);
    SX_REQUIRE(result.error == errc(std::errc::invalid_argument));
    SX_REQUIRE(fake.waitv_calls == 0 && fake.fallback_calls == 0);

    fake.second = 9;
    result = FutexWaitMultiple(items, 2, 1000, ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::ValueChanged);
    SX_REQUIRE(result.index == 1u);
    SX_REQUIRE(result.error == errc(std::errc::resource_unavailable_try_again));
    SX_REQUIRE(fake.waitv_calls == 0 && fake.fallback_calls == 0);
    fake.second = 0;

    result = FutexWaitMultiple(items, 2, 0, ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::TimedOut);
    SX_REQUIRE(result.error == errc(std::errc::timed_out));
    SX_REQUIRE(fake.waitv_calls == 0);

    fake.waitv_return = 1;
    fake.waitv_error = 0;
    result = FutexWaitMultiple(items, 2, 5000, ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::Woken);
    SX_REQUIRE(result.index == 1u);
    SX_REQUIRE(!result.used_fallback);
    SX_REQUIRE(fake.waitv_calls == 1);
    SX_REQUIRE(fake.last_count == 2u);
    SX_REQUIRE(fake.last_timeout == 5000u);

    fake.waitv_return = -1;
    fake.waitv_error = errc(std::errc::function_not_supported);
    fake.fallback_return = 0;
    fake.fallback_error = 0;
    result = FutexWaitMultiple(items, 2, 7000, ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::Woken);
    SX_REQUIRE(result.index == 0u);
    SX_REQUIRE(result.used_fallback);
    SX_REQUIRE(fake.waitv_calls == 2);
    SX_REQUIRE(fake.fallback_calls == 1);
    SX_REQUIRE(fake.last_timeout == 7000u);

    fake.waitv_return = -1;
    fake.waitv_error = errc(std::errc::timed_out);
    result = FutexWaitMultiple(items, 2, 9000, ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::TimedOut);
    SX_REQUIRE(!result.used_fallback);
    SX_REQUIRE(fake.fallback_calls == 1);

    XFutexWaitvOps fallback_only;
    fallback_only.context = &fake;
    fallback_only.fallback = fallback;
    fake.fallback_return = 1;
    fake.fallback_error = 0;
    result = FutexWaitMultiple(items, 2, 11000, fallback_only);
    SX_REQUIRE(result.status == XFutexWaitStatus::Woken);
    SX_REQUIRE(result.index == 1u);
    SX_REQUIRE(result.used_fallback);
    SX_REQUIRE(fake.fallback_calls == 2);

    const XFutexWaitvOps no_ops;
    result = FutexWaitMultiple(items, 2, 11000, no_ops);
    SX_REQUIRE(result.status == XFutexWaitStatus::Unsupported);
    SX_REQUIRE(result.error == errc(std::errc::function_not_supported));
}

}  // namespace

int main() {
    TestFutexWaitvBoundaryHandling();
    // 1. Unified Memory Manager (64KB & 2MB pages)
    blackwall::UnifiedMemoryManager mem;
    blackwall::UnifiedMemoryBlock b1{};
    auto st = mem.Allocate(10000, blackwall::MemoryPageSize::Page64KB, true, true, b1);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(b1.size == 65536);
    SX_REQUIRE((b1.gpu_va % 65536) == 0);
    SX_REQUIRE(b1.host_ptr != nullptr);
    std::memset(b1.host_ptr, 0xAB, 256);

    blackwall::UnifiedMemoryBlock found{};
    SX_REQUIRE(mem.LookupByGpuVa(b1.gpu_va + 128, found));
    SX_REQUIRE(found.gpu_va == b1.gpu_va);
    SX_REQUIRE(mem.ActiveAllocationCount() == 1);

    st = mem.Free(b1.gpu_va);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(mem.ActiveAllocationCount() == 0);
    SX_REQUIRE(mem.TotalAllocatedBytes() == 0);

    // Issue #1074: a 2 MB block keeps the standard aligned backing when the
    // opt-in large-page switch is off, and frees cleanly through the same path.
    blackwall::UnifiedMemoryBlock b2{};
    st = mem.Allocate(2ull * 1024ull * 1024ull, blackwall::MemoryPageSize::Page2MB, false, false,
                      b2);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(b2.size == 2ull * 1024ull * 1024ull);
    SX_REQUIRE((b2.gpu_va % (2ull * 1024ull * 1024ull)) == 0);
    SX_REQUIRE(b2.host_ptr != nullptr);
    SX_REQUIRE(mem.Free(b2.gpu_va).ok());
    SX_REQUIRE(mem.ActiveAllocationCount() == 0);

    // 1b. Physical-virtual aliasing (64 KB & 4 MB pages, two VAs sharing one physical backing)
    {
        uint64_t phys_id = 0;
        SX_REQUIRE(mem.AllocatePhysical(4ull * 1024ull * 1024ull, blackwall::MemoryPageSize::Page4MB, true, phys_id).ok());
        SX_REQUIRE(phys_id != 0 && mem.ActivePhysicalCount() == 1);
        SX_REQUIRE(mem.TotalPhysicalBytes() == 4ull * 1024ull * 1024ull);

        blackwall::UnifiedMemoryBlock alias_a{};
        blackwall::UnifiedMemoryBlock alias_b{};
        SX_REQUIRE(mem.MapVirtual(phys_id, 0, 65536, true, alias_a).ok());
        SX_REQUIRE(mem.MapVirtual(phys_id, 0, 65536, false, alias_b).ok());
        SX_REQUIRE(alias_a.host_ptr != alias_b.host_ptr);
        SX_REQUIRE(alias_a.gpu_va != alias_b.gpu_va);

        // Write through alias_a, read back through alias_b (same physical RAM).
        auto* pa = static_cast<volatile uint32_t*>(alias_a.host_ptr);
        auto* pb = static_cast<volatile uint32_t*>(alias_b.host_ptr);
        pa[17] = 0xCAFEBABEu;
        SX_REQUIRE(pb[17] == 0xCAFEBABEu);

        // Cannot Free() an aliased mapping or FreePhysical() while views remain mapped.
        SX_REQUIRE(!mem.Free(alias_a.gpu_va).ok());
        SX_REQUIRE(!mem.FreePhysical(phys_id).ok());

        // Bounds & alignment checks.
        blackwall::UnifiedMemoryBlock bad{};
        SX_REQUIRE(!mem.MapVirtual(phys_id, 123, 65536, false, bad).ok());
        SX_REQUIRE(!mem.MapVirtual(phys_id, 4ull * 1024ull * 1024ull, 65536, false, bad).ok());

        SX_REQUIRE(mem.UnmapVirtual(alias_a.gpu_va).ok());
        SX_REQUIRE(mem.UnmapVirtual(alias_b.gpu_va).ok());
        SX_REQUIRE(mem.FreePhysical(phys_id).ok());
        SX_REQUIRE(mem.ActivePhysicalCount() == 0);
        SX_REQUIRE(mem.TotalPhysicalBytes() == 0);
    }

    // 2. XGameRuntime + XTaskQueue
    auto& rt = blackwall::XGameRuntimeHle::Instance();
    SX_REQUIRE(rt.Initialize(blackwall::DeviceType::XboxScarlettAnaconda).ok());
    SX_REQUIRE(rt.GetDeviceType() == blackwall::DeviceType::XboxScarlettAnaconda);

    blackwall::XUserProfile user;
    SX_REQUIRE(rt.GetDefaultUser(user));
    SX_REQUIRE(user.signed_in && user.xuid != 0);

    const auto qh = rt.CreateTaskQueue();
    auto* q = rt.GetTaskQueue(qh);
    SX_REQUIRE(q != nullptr);
    int counter = 0;
    q->SubmitWork([&]() { counter += 10; });
    q->SubmitCompletion([&]() { counter += 5; });
    SX_REQUIRE(q->DispatchWork() == 1);
    SX_REQUIRE(q->DispatchCompletion() == 1);
    SX_REQUIRE(counter == 15);
    rt.CloseTaskQueue(qh);
    rt.Shutdown();

    // 3. PackageVfs
    const auto tmp_dir = std::filesystem::path(BLACKWALL_BINARY_DIR) / "tmp_vfs_test";
    std::filesystem::create_directories(tmp_dir);
    const auto data_file = tmp_dir / "asset.bin";
    {
        std::ofstream ofs(data_file, std::ios::binary);
        ofs << "BLACKWALL_DIRECTSTORAGE_PAYLOAD";
    }

    blackwall::PackageVfs vfs;
    SX_REQUIRE(vfs.MountDirectory("G:", tmp_dir.string()).ok());
    SX_REQUIRE(vfs.Exists("G:\\asset.bin"));

    // A nested mount shadows the same path on the drive mount in either registration order.
    const auto parent_packs = tmp_dir / "packs";
    const auto nested_packs = tmp_dir / "override";
    std::filesystem::create_directories(parent_packs);
    std::filesystem::create_directories(nested_packs);
    std::ofstream(parent_packs / "asset.bin", std::ios::binary) << "parent";
    std::ofstream(nested_packs / "asset.bin", std::ios::binary) << "nested";

    for (bool nested_first : {false, true}) {
        blackwall::PackageVfs overlapping;
        if (nested_first) {
            SX_REQUIRE(overlapping.MountDirectory("G:\\packs", nested_packs.string()).ok());
        }
        SX_REQUIRE(overlapping.MountDirectory("G:", tmp_dir.string()).ok());
        if (!nested_first) {
            SX_REQUIRE(overlapping.MountDirectory("G:\\packs", nested_packs.string()).ok());
        }
        std::vector<uint8_t> bytes;
        SX_REQUIRE(overlapping.ReadFileBytes("g:/packs/asset.bin", bytes).ok());
        SX_REQUIRE(std::string(bytes.begin(), bytes.end()) == "nested");
        SX_REQUIRE(overlapping.ReadFileBytes("G:/asset.bin", bytes).ok());
        SX_REQUIRE(std::string(bytes.begin(), bytes.end()) == "BLACKWALL_DIRECTSTORAGE_PAYLOAD");
    }

    std::cout << "[test_kernel_hle] PASSED\n";
    return 0;
}
