// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #1065: a second module of the same process, linked against its own
// copy of the process-wide singletons, used by test_xmem_mapping to prove the
// profiler, the release queue and the dirty-page watch shards are not split per
// DLL.
#include <cstddef>
#include <cstdint>

#include "blackwall/core/memory_hotspots.h"
#include "blackwall/kernel/xmem_dirty_watch.h"
#include "blackwall/kernel/xmem_release_queue.h"

namespace blackwall::console_insn {
// The probe does not link the VEH emulator; the watch only calls this after a
// protection change, which this probe never needs.
void InvalidatePermissionCache() {}
}  // namespace blackwall::console_insn

extern "C" {

__declspec(dllexport) const void* ProbeSharedMemoryHotspotProfiler() {
    return &blackwall::MemoryHotspotProfiler::Instance();
}

__declspec(dllexport) const void* ProbeSharedXMemReleaseQueue() {
    return &blackwall::XMemReleaseQueue::Instance();
}

__declspec(dllexport) int ProbeSharedWatchPage(void* address, size_t bytes, uint64_t token) {
    return blackwall::XMemDirtyPageWatch::Instance().Watch(address, bytes, token, 4242).ok() ? 1 : 0;
}

__declspec(dllexport) void ProbeSharedUnwatchPage(void* address, size_t bytes) {
    blackwall::XMemDirtyPageWatch::Instance().Unwatch(address, bytes);
}

}  // extern "C"
