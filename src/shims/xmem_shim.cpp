// Blackwall — Dedicated console xmem.dll shim forwarding to xgameruntime HLE memory engine.
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include "blackwall/gdk/xgameruntime_abi.h"

#if defined(_WIN32)
#  define BW_XMEM_EXPORT __declspec(dllexport)
#else
#  define BW_XMEM_EXPORT __attribute__((visibility("default")))
#endif

// Re-export the exact console xmem.dll surface via a .def or thin C wrappers.
// Using distinct forwarding symbols via xmem.def avoids duplicate-symbol collisions
// with xgameruntime.lib while exposing the identical console xmem.dll export table.
extern "C" {

BW_XMEM_EXPORT void* BwXMemAlloc(size_t sz, uint64_t attr) { return XMemAlloc(sz, attr); }
BW_XMEM_EXPORT void BwXMemFree(void* p, uint64_t attr) { XMemFree(p, attr); }
BW_XMEM_EXPORT void* BwXMemAllocDefault(size_t sz, uint64_t attr) { return XMemAllocDefault(sz, attr); }
BW_XMEM_EXPORT void BwXMemFreeDefault(void* p, uint64_t attr) { XMemFreeDefault(p, attr); }
BW_XMEM_EXPORT void* BwXMemVirtualAlloc(void* a, size_t s, uint32_t t, uint64_t f, uint32_t p) {
    // Always reported: the guest's memory-layout stage
    // reserves its whole address layout through this export, so the entry
    // line proves which xmem.dll the title's own import stubs reached.
    std::fprintf(stderr,
                 "[Blackwall][xmem-dll] XMemVirtualAlloc ENTER a=%p s=0x%llX t=0x%08X f=0x%llX p=%u\n",
                 a, static_cast<unsigned long long>(s), t,
                 static_cast<unsigned long long>(f), p);
    std::fflush(stderr);
    return XMemVirtualAlloc(a, s, t, f, p);
}
BW_XMEM_EXPORT bool BwXMemVirtualFree(void* a, size_t s, uint32_t f) { return XMemVirtualFree(a, s, f); }
BW_XMEM_EXPORT int32_t BwXMemAllocatePhysicalPages(uint64_t f, size_t* n, size_t* p) {
    return XMemAllocatePhysicalPages(f, n, p);
}
BW_XMEM_EXPORT int32_t BwXMemFreePhysicalPages(size_t n, const size_t* p) {
    return XMemFreePhysicalPages(n, p);
}
BW_XMEM_EXPORT void* BwXMemMapPhysicalPages(void* a, size_t n, const size_t* p) {
    return XMemMapPhysicalPages(a, n, p);
}
BW_XMEM_EXPORT int32_t BwXMemMapPhysicalPagesScatter(void* const* a, size_t n, const size_t* p) {
    return XMemMapPhysicalPagesScatter(a, n, p);
}
BW_XMEM_EXPORT int32_t BwXMemVirtualQuery(void* h, const void* a, XMEM_MEMORY_BASIC_INFORMATION* b) {
    return XMemVirtualQuery(h, a, b);
}
BW_XMEM_EXPORT int32_t BwXMemGetWorkingSetStatistics(uint32_t w, XMEM_WORKING_SET_STATISTICS* s) {
    return XMemGetWorkingSetStatistics(w, s);
}
BW_XMEM_EXPORT int32_t BwXMemTransferMemory(uint32_t k, size_t s) { return XMemTransferMemory(k, s); }
BW_XMEM_EXPORT int32_t BwXMemIsToolsMemAvailable(void) { return XMemIsToolsMemAvailable(); }

}  // extern "C"
