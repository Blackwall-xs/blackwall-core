// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#pragma once

// Stage F60, scope item 3: zero-copy Linux UMA through memfd and
// /dev/udmabuf.
//
// The console's memory is unified: the CPU and the GPU see the same
// physical pages. On a Linux UMA host (SteamOS, a desktop APU) the runner's
// guest memory can be the same pages for both, if the guest regions are
// backed by a dma-buf the GPU can import. `memfd` supplies the pages,
// `/dev/udmabuf` turns them into one dma-buf, and
// VK_EXT_external_memory_dma_buf imports that into the backend's buffers.
// A recording thread then writes through a plain mapping and never asks the
// kernel to pin the pages again, which is the amdgpu user-pinning round trip
// this path exists to remove.
//
// The module is split the way the rest of the backend is:
//
//  * The plan is pure and runs everywhere: what one guest region becomes
//    (its page count, its rounded size) and whether the request is one the
//    ioctl could take at all. The tests drive it without a kernel.
//  * The live path is Linux only and compiled there: one memfd per region,
//    one UDMABUF_CREATE ioctl, and the fd the Vulkan import consumes.

#include <cstdint>

namespace blackwall::gpu::udmabuf {

// The page size the ioctl works in. udmabuf takes offset and size in pages
// of 4096 bytes (the kernel's UDMABUF_CREATE validates both against
// PAGE_SIZE), so a plan carries pages, not bytes.
constexpr uint64_t kPageSize = 4096;

// The kernel rejects a region larger than this (the udmabuf module's own
// size_limit, 4 GiB at the time this table was written).
constexpr uint64_t kMaxRegionBytes = 4ull << 30;

// The plan of one guest region: what the ioctl would be handed.
struct RegionPlan {
    // The page-aligned offset the region starts at, in bytes.
    uint64_t offset_bytes = 0;
    // The offset in pages (offset_bytes / kPageSize).
    uint64_t offset_pages = 0;
    // The size rounded up to whole pages, in bytes.
    uint64_t size_bytes = 0;
    // The rounded size in pages, which is what the ioctl names.
    uint32_t size_pages = 0;
};

// Plans one guest region. Answers false, with `plan` untouched, for a
// request the ioctl could not take: a zero size, a size past the kernel's
// own ceiling, an offset or size whose page counts do not fit the 32-bit
// fields the ioctl carries, or a rounded size that would overflow.
bool PlanRegion(uint64_t guest_offset, uint64_t size_bytes, RegionPlan* plan);

// The budget a run's importer holds: how many regions it may carry and how
// many bytes in total. The guest's regions are finite and the dma-buf pins
// are not returned until the region is released, so the budget is what keeps
// a chatty run from pinning the machine's whole RAM.
struct Limits {
    uint32_t max_regions = 64;
    uint64_t max_total_bytes = 1ull << 30;
};

// Whether a run's importer may add one more region of `requested_bytes` to
// the `current_total` it has already pinned. The pure form of the budget the
// importer enforces, so the tests can drive it without a kernel.
bool WithinBudget(const Limits& limits, uint64_t current_total, uint64_t requested_bytes);

// Whether the host offers the live path at all: true on Linux, false
// everywhere else. The decision the runner consults before it plans a
// region, so a Windows build never books a Linux resource.
bool HostSupported();

// One live guest region. On Linux it owns the memfd and the dma-buf fd; on
// any other host every constructor leaves it unowned and every call
// reports the same "not this host" answer, so the caller's error path is
// one branch and not a platform if.
class Region {
public:
    Region() = default;
    Region(const Region&) = delete;
    Region& operator=(const Region&) = delete;
    Region(Region&& other) noexcept;
    Region& operator=(Region&& other) noexcept;
    ~Region();

    // The dma-buf fd (owned). -1 when the region was not created.
    int Fd() const noexcept { return fd_; }
    // Takes the fd out of the region without closing it: the hand-over the
    // Vulkan dma-buf import asks for. The region is left unowned.
    int ReleaseFd() noexcept;
    // The planned bytes the fd holds.
    uint64_t Size() const noexcept { return size_bytes_; }
    bool Live() const noexcept { return fd_ >= 0; }

    // Creates the backing for one guest region: a memfd of the planned
    // size, filled with the caller's bytes (the region starts zeroed when
    // `initial` is null), then the UDMABUF_CREATE ioctl over it. Returns the
    // failure by name in `error` when it refuses.
    bool Create(uint64_t guest_offset, uint64_t size_bytes, const void* initial,
                const Limits& limits, const char** error);

    // The CPU mapping of the region, for the recording threads that write
    // guest memory. Null when the region is not live or was already
    // unmapped. The mapping lasts as long as the region does.
    void* Map();
    void Unmap();

    void Reset();

private:
    int fd_ = -1;
    int memfd_ = -1;
    uint64_t size_bytes_ = 0;
    void* mapping_ = nullptr;
    uint64_t mapped_bytes_ = 0;
};

// The importer a run holds: it plans, budgets and creates regions, and
// answers for the total it has pinned.
class Importer {
public:
    explicit Importer(const Limits& limits) : limits_(limits) {}

    // Creates one region inside the budget. Answers false and names the
    // failure when the host has no live path, the plan refuses, or the
    // budget is spent.
    bool Create(uint64_t guest_offset, uint64_t size_bytes, const void* initial,
                Region* out, const char** error);

    const Limits& limits() const noexcept { return limits_; }
    uint32_t region_count() const noexcept { return region_count_; }
    uint64_t total_bytes() const noexcept { return total_bytes_; }

private:
    Limits limits_;
    uint32_t region_count_ = 0;
    uint64_t total_bytes_ = 0;
};

}  // namespace blackwall::gpu::udmabuf
