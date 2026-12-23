// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/core/memory_hotspots.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace blackwall {

namespace {

void AppendU64(std::string& out, uint64_t value) {
    out += std::to_string(value);
}

void AppendStall(std::string& out, const char* key, const MemoryStallSample& sample) {
    char buffer[192];
    std::snprintf(buffer, sizeof(buffer),
                  "\"%s\":{\"count\":%llu,\"total_ns\":%llu,\"max_ns\":%llu,\"average_ns\":%llu}",
                  key, static_cast<unsigned long long>(sample.count),
                  static_cast<unsigned long long>(sample.total_ns),
                  static_cast<unsigned long long>(sample.max_ns),
                  static_cast<unsigned long long>(sample.AverageNs()));
    out += buffer;
}

#if defined(_WIN32)
// Issue #1065: blackwall_core is linked into several modules of one process
// (blackwall.exe, xmem.dll, d3d12_xs.dll), each with its own copy of this
// translation unit. The profiler pointer lives in one PID-scoped named mapping
// so every module records into and reads from the same instance.
struct SharedProfilerSlot {
    PVOID instance;
};

SharedProfilerSlot* SharedProfilerSlotForProcess() {
    static SharedProfilerSlot* slot = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallMemoryHotspotProfiler-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedProfilerSlot), name.c_str());
        if (mapping != nullptr) {
            void* view =
                MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedProfilerSlot));
            if (view != nullptr) {
                slot = static_cast<SharedProfilerSlot*>(view);
            }
        }
    });
    static SharedProfilerSlot local{};
    return slot != nullptr ? slot : &local;
}
#endif

}  // namespace

const char* MemoryStallKindName(MemoryStallKind kind) noexcept {
    switch (kind) {
        case MemoryStallKind::LockWait:
            return "lock_wait";
        case MemoryStallKind::VirtualQuery:
            return "virtual_query";
        case MemoryStallKind::Map:
            return "map";
        case MemoryStallKind::Protect:
            return "protect";
        case MemoryStallKind::WriteWatch:
            return "write_watch";
        case MemoryStallKind::Count:
            break;
    }
    return "unknown";
}

uint64_t MemoryHotspotNowNs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

MemoryHotspotProfiler::MemoryHotspotProfiler() {
    Reset(0);
}

MemoryHotspotProfiler& MemoryHotspotProfiler::Instance() {
#if defined(_WIN32)
    SharedProfilerSlot& slot = *SharedProfilerSlotForProcess();
    PVOID existing = InterlockedCompareExchangePointer(&slot.instance, nullptr, nullptr);
    if (existing != nullptr) {
        return *static_cast<MemoryHotspotProfiler*>(existing);
    }
    MemoryHotspotProfiler* created = new MemoryHotspotProfiler();
    PVOID prior = InterlockedCompareExchangePointer(&slot.instance, created, nullptr);
    if (prior != nullptr) {
        delete created;
        return *static_cast<MemoryHotspotProfiler*>(prior);
    }
    return *created;
#else
    static MemoryHotspotProfiler profiler;
    return profiler;
#endif
}

void MemoryHotspotProfiler::Reset(uint64_t now_ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    start_ns_ = now_ns != 0 ? now_ns : MemoryHotspotNowNs();
    for (DirtyRegionHotspot& region : regions_) {
        region = DirtyRegionHotspot{};
    }
    region_count_ = 0;
    dirty_pages_total_ = 0;
    dirty_takes_total_ = 0;
    dirty_regions_dropped_ = 0;
    copy_ = MemoryCopyVolume{};
    for (MemoryStallSample& sample : stalls_) {
        sample = MemoryStallSample{};
    }
}

void MemoryHotspotProfiler::RecordDirtyPages(uint64_t region, uint64_t pages, uint64_t bytes) {
    if (pages == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    dirty_pages_total_ += pages;
    dirty_takes_total_ += 1;
    for (uint32_t i = 0; i < region_count_; ++i) {
        if (regions_[i].region == region) {
            regions_[i].dirty_pages += pages;
            regions_[i].dirty_bytes += bytes;
            regions_[i].takes += 1;
            return;
        }
    }
    if (region_count_ < kMaxDirtyRegions) {
        DirtyRegionHotspot& slot = regions_[region_count_++];
        slot = DirtyRegionHotspot{};
        slot.region = region;
        slot.dirty_pages = pages;
        slot.dirty_bytes = bytes;
        slot.takes = 1;
        return;
    }
    uint32_t weakest = 0;
    for (uint32_t i = 1; i < region_count_; ++i) {
        if (regions_[i].dirty_pages < regions_[weakest].dirty_pages) {
            weakest = i;
        }
    }
    ++dirty_regions_dropped_;
    if (pages <= regions_[weakest].dirty_pages) {
        return;
    }
    DirtyRegionHotspot& slot = regions_[weakest];
    slot = DirtyRegionHotspot{};
    slot.region = region;
    slot.dirty_pages = pages;
    slot.dirty_bytes = bytes;
    slot.takes = 1;
}

void MemoryHotspotProfiler::RecordUploadBytes(uint64_t bytes) {
    if (bytes == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    copy_.upload_bytes_total += bytes;
    copy_.upload_bytes_frame += bytes;
}

void MemoryHotspotProfiler::RecordReadbackBytes(uint64_t bytes) {
    if (bytes == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    copy_.readback_bytes_total += bytes;
    copy_.readback_bytes_frame += bytes;
}

void MemoryHotspotProfiler::RecordStall(MemoryStallKind kind, uint64_t elapsed_ns) {
    const size_t index = static_cast<size_t>(kind);
    if (index >= static_cast<size_t>(MemoryStallKind::Count)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    MemoryStallSample& sample = stalls_[index];
    sample.count += 1;
    sample.total_ns += elapsed_ns;
    sample.max_ns = std::max(sample.max_ns, elapsed_ns);
}

void MemoryHotspotProfiler::RollFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    copy_.upload_bytes_last_frame = copy_.upload_bytes_frame;
    copy_.readback_bytes_last_frame = copy_.readback_bytes_frame;
    copy_.upload_bytes_peak_frame =
        std::max(copy_.upload_bytes_peak_frame, copy_.upload_bytes_frame);
    copy_.readback_bytes_peak_frame =
        std::max(copy_.readback_bytes_peak_frame, copy_.readback_bytes_frame);
    copy_.frames += 1;
    copy_.upload_bytes_frame = 0;
    copy_.readback_bytes_frame = 0;
}

MemoryHotspotSnapshot MemoryHotspotProfiler::Snapshot(uint64_t now_ns) const {
    MemoryHotspotSnapshot out;
    const uint64_t now = now_ns != 0 ? now_ns : MemoryHotspotNowNs();
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t elapsed_ns = now > start_ns_ ? now - start_ns_ : 0;
    out.elapsed_ms = elapsed_ns / 1000000ull;
    out.dirty_pages_total = dirty_pages_total_;
    out.dirty_takes_total = dirty_takes_total_;
    out.dirty_regions_tracked = region_count_;
    out.dirty_regions_dropped = dirty_regions_dropped_;
    out.top_dirty_count = region_count_;
    for (uint32_t i = 0; i < region_count_; ++i) {
        out.top_dirty[i] = regions_[i];
        out.top_dirty[i].pages_per_second =
            elapsed_ns == 0
                ? 0.0
                : static_cast<double>(out.top_dirty[i].dirty_pages) * 1.0e9 /
                      static_cast<double>(elapsed_ns);
    }
    std::sort(out.top_dirty, out.top_dirty + out.top_dirty_count,
              [](const DirtyRegionHotspot& a, const DirtyRegionHotspot& b) {
                  if (a.dirty_pages != b.dirty_pages) {
                      return a.dirty_pages > b.dirty_pages;
                  }
                  return a.region < b.region;
              });
    out.copy = copy_;
    if (copy_.frames != 0) {
        out.copy.upload_bytes_per_frame = copy_.upload_bytes_total / copy_.frames;
        out.copy.readback_bytes_per_frame = copy_.readback_bytes_total / copy_.frames;
    }
    for (size_t i = 0; i < static_cast<size_t>(MemoryStallKind::Count); ++i) {
        out.stalls[i] = stalls_[i];
    }
    return out;
}

size_t MemoryHotspotProfiler::TrackedRegionCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return region_count_;
}

std::string FormatMemoryHotspotsSummary(const MemoryHotspotSnapshot& snapshot) {
    const uint64_t top_region = snapshot.top_dirty_count != 0 ? snapshot.top_dirty[0].region : 0;
    const uint64_t top_pages = snapshot.top_dirty_count != 0 ? snapshot.top_dirty[0].dirty_pages : 0;
    const uint64_t upload_frame = snapshot.copy.frames != 0 ? snapshot.copy.upload_bytes_last_frame
                                                            : snapshot.copy.upload_bytes_frame;
    const uint64_t readback_frame = snapshot.copy.frames != 0
                                        ? snapshot.copy.readback_bytes_last_frame
                                        : snapshot.copy.readback_bytes_frame;
    auto stall_ms = [&snapshot](MemoryStallKind kind) {
        return static_cast<double>(snapshot.stalls[static_cast<size_t>(kind)].total_ns) / 1.0e6;
    };
    char buffer[512];
    std::snprintf(
        buffer, sizeof(buffer),
        "dirty_pages=%llu dirty_pps=%.1f top_region=0x%016llx top_pages=%llu "
        "shadow_upKB/f=%.1f shadow_rbKB/f=%.1f lock_ms=%.3f vq_ms=%.3f map_ms=%.3f "
        "prot_ms=%.3f ww_ms=%.3f",
        static_cast<unsigned long long>(snapshot.dirty_pages_total),
        static_cast<double>(snapshot.dirty_pages_total) * 1000.0 /
            static_cast<double>(snapshot.elapsed_ms != 0 ? snapshot.elapsed_ms : 1),
        static_cast<unsigned long long>(top_region),
        static_cast<unsigned long long>(top_pages),
        static_cast<double>(upload_frame) / 1024.0,
        static_cast<double>(readback_frame) / 1024.0,
        stall_ms(MemoryStallKind::LockWait), stall_ms(MemoryStallKind::VirtualQuery),
        stall_ms(MemoryStallKind::Map), stall_ms(MemoryStallKind::Protect),
        stall_ms(MemoryStallKind::WriteWatch));
    return buffer;
}

const MemoryHotspotProfiler* ReadMemoryHotspotProfilerSharedPointerForTest() {
#if defined(_WIN32)
    const std::wstring name = std::wstring(L"Local\\BlackwallMemoryHotspotProfiler-") +
                              std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedProfilerSlot), name.c_str());
    if (mapping == nullptr) {
        return nullptr;
    }
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedProfilerSlot));
    if (view == nullptr) {
        CloseHandle(mapping);
        return nullptr;
    }
    SharedProfilerSlot& slot = *static_cast<SharedProfilerSlot*>(view);
    const MemoryHotspotProfiler* pointer =
        static_cast<const MemoryHotspotProfiler*>(InterlockedCompareExchangePointer(&slot.instance,
                                                                                    nullptr, nullptr));
    UnmapViewOfFile(view);
    CloseHandle(mapping);
    return pointer;
#else
    return &MemoryHotspotProfiler::Instance();
#endif
}

std::string MemoryHotspotsJson(const MemoryHotspotSnapshot& snapshot) {
    std::string out;
    out.reserve(1536);
    out += "{\"schema\":\"blackwall.memory_hotspots/1\",\"elapsed_ms\":";
    AppendU64(out, snapshot.elapsed_ms);
    out += ",\"dirty_pages_total\":";
    AppendU64(out, snapshot.dirty_pages_total);
    out += ",\"dirty_takes_total\":";
    AppendU64(out, snapshot.dirty_takes_total);
    out += ",\"dirty_regions_tracked\":";
    AppendU64(out, snapshot.dirty_regions_tracked);
    out += ",\"dirty_regions_dropped\":";
    AppendU64(out, snapshot.dirty_regions_dropped);
    out += ",\"top_dirty_regions\":[";
    for (uint32_t i = 0; i < snapshot.top_dirty_count && i < kMaxDirtyRegions; ++i) {
        if (i != 0) {
            out += ',';
        }
        const DirtyRegionHotspot& region = snapshot.top_dirty[i];
        char entry[256];
        std::snprintf(entry, sizeof(entry),
                      "{\"region\":\"0x%016llx\",\"dirty_pages\":%llu,\"dirty_bytes\":%llu,"
                      "\"takes\":%llu,\"pages_per_second\":%.3f}",
                      static_cast<unsigned long long>(region.region),
                      static_cast<unsigned long long>(region.dirty_pages),
                      static_cast<unsigned long long>(region.dirty_bytes),
                      static_cast<unsigned long long>(region.takes), region.pages_per_second);
        out += entry;
    }
    out += "],\"copy\":{\"upload_bytes_total\":";
    AppendU64(out, snapshot.copy.upload_bytes_total);
    out += ",\"readback_bytes_total\":";
    AppendU64(out, snapshot.copy.readback_bytes_total);
    out += ",\"upload_bytes_frame\":";
    AppendU64(out, snapshot.copy.upload_bytes_frame);
    out += ",\"readback_bytes_frame\":";
    AppendU64(out, snapshot.copy.readback_bytes_frame);
    out += ",\"upload_bytes_last_frame\":";
    AppendU64(out, snapshot.copy.upload_bytes_last_frame);
    out += ",\"readback_bytes_last_frame\":";
    AppendU64(out, snapshot.copy.readback_bytes_last_frame);
    out += ",\"upload_bytes_peak_frame\":";
    AppendU64(out, snapshot.copy.upload_bytes_peak_frame);
    out += ",\"readback_bytes_peak_frame\":";
    AppendU64(out, snapshot.copy.readback_bytes_peak_frame);
    out += ",\"frames\":";
    AppendU64(out, snapshot.copy.frames);
    out += ",\"upload_bytes_per_frame\":";
    AppendU64(out, snapshot.copy.upload_bytes_per_frame);
    out += ",\"readback_bytes_per_frame\":";
    AppendU64(out, snapshot.copy.readback_bytes_per_frame);
    out += "},\"stalls\":{";
    for (size_t i = 0; i < static_cast<size_t>(MemoryStallKind::Count); ++i) {
        if (i != 0) {
            out += ',';
        }
        AppendStall(out, MemoryStallKindName(static_cast<MemoryStallKind>(i)),
                    snapshot.stalls[i]);
    }
    out += "}}";
    return out;
}

}  // namespace blackwall
