// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sx_check.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

#include "blackwall/kernel/xmemory.h"
#include "blackwall/kernel/xruntime.h"
#include "blackwall/kernel/xstorage.h"
#include "blackwall/loader/package_vfs.h"

int main() {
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

    // 3. PackageVfs + XStorageQueueHle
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

    blackwall::XStorageQueueHle storage(vfs);
    std::vector<uint8_t> dst(13, 0);
    storage.EnqueueRead({"G:\\asset.bin", 10, 13, dst.data()});
    auto results = storage.SubmitAndWait();
    SX_REQUIRE(results.size() == 1);
    SX_REQUIRE(results[0].status.ok());
    SX_REQUIRE(results[0].bytes_read == 13);
    SX_REQUIRE(std::string(dst.begin(), dst.end()) == "DIRECTSTORAGE");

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
