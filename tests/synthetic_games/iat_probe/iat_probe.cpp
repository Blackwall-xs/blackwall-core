// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
__declspec(dllimport) int32_t XGameRuntimeInitialize();
__declspec(dllimport) void XGameRuntimeUninitialize();
__declspec(dllimport) uint32_t XSystemGetDeviceType();

// Imported by ordinal #7 from xordinal_hle.dll (resolved via HleSymbolRegistry).
__declspec(dllimport) uint64_t XOrdinalCompute(uint64_t a, uint64_t b);

// Imported by name from xgameoverlay_missing.dll (auto-stubbed via x86-64 thunk).
__declspec(dllimport) uint64_t XOverlayShowNotice(uint64_t a, uint64_t b, uint64_t c, uint64_t d);

// Imported by ordinal #42 from xtelemetry_missing.dll (auto-stubbed via x86-64 thunk).
__declspec(dllimport) uint64_t XTelemetryRecord(uint64_t a, uint64_t b, uint64_t c, uint64_t d);

// Delay-loaded from xdelayload_probe.dll, which is never shipped: the loader
// must resolve the delay IAT through the routing table like a static import.
__declspec(dllimport) uint64_t XDelayedTelemetry(uint64_t a, uint64_t b, uint64_t c, uint64_t d);

// Imported from xtitleside.dll, which ships inside the title package.
__declspec(dllimport) uint64_t XTitleSideValue();
}

namespace {

// Static pointer to static data forces a DIR64 base relocation in .reloc.
static const uint64_t kRelocMagicValue = 0x5CA81E7700001234ull;
static const uint64_t* const kRelocMagicPtr = &kRelocMagicValue;

}  // namespace

extern "C" {

__declspec(dllexport) uint64_t ProbeRelocatedGlobal() {
    return *kRelocMagicPtr;
}

// Unwinds a C++ exception through a guest frame; needs the image's unwind
// tables registered with the host. The helper has C++ linkage because MSVC
// assumes extern "C" functions never throw and drops the handler.
extern "C++" {
#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
void ProbeThrowHelper(int value) {
    throw value;
}
}

__declspec(dllexport) int ProbeThrowCatch(int value) {
    try {
        ProbeThrowHelper(value);
    } catch (int caught) {
        return caught + 1;
    }
    return -1;
}

// Per-thread storage of the guest image (implicit TLS on MSVC guests).
__declspec(dllexport) int ProbeThreadLocalCounter() {
    static thread_local int counter = 41;
    return ++counter;
}

__declspec(dllexport) uint64_t ProbeOrdinalHle(uint64_t a, uint64_t b) {
    return XOrdinalCompute(a, b);
}

__declspec(dllexport) uint64_t ProbeMissingNamedStub() {
    return XOverlayShowNotice(0x1111ull, 0x2222ull, 0x3333ull, 0x4444ull);
}

__declspec(dllexport) uint64_t ProbeMissingOrdinalStub() {
    return XTelemetryRecord(0xAAAAull, 0xBBBBull, 0xCCCCull, 0xDDDDull);
}

__declspec(dllexport) uint64_t ProbeTitleDllImport() {
    return XTitleSideValue();
}

// Exported, not called from the guest main: the delay IAT is resolved only
// with --import-routing, so an unswitched run must never touch it.
__declspec(dllexport) uint64_t ProbeDelayLoadStub() {
    return XDelayedTelemetry(0x1ull, 0x2ull, 0x3ull, 0x4ull);
}

// The GDK XMem allocation-hook table a title that installs its own
// graphics/pool allocators exports: two function pointers the runner reads out
// of the mapped image and binds through xgameruntime.dll!XMemSetAllocationHooks
// before the guest runs. The bodies stand in for the title's allocators; the
// export's shape is what the loader test exercises.
#if defined(_WIN32)
#define PROBE_GDK_CALLBACK __stdcall
#else
#define PROBE_GDK_CALLBACK
#endif

void* PROBE_GDK_CALLBACK ProbeXmemAlloc(size_t dwSize, uint64_t /*dwAttributes*/) {
    const size_t bytes = dwSize ? dwSize : 16;
    void* ptr = std::malloc(bytes);
    return ptr ? std::memset(ptr, 0, bytes) : nullptr;
}

void PROBE_GDK_CALLBACK ProbeXmemFree(void* lpAddress, uint64_t /*dwAttributes*/) {
    std::free(lpAddress);
}

__declspec(dllexport) void* __XMemAllocationHooks__[2] = {
    reinterpret_cast<void*>(&ProbeXmemAlloc),
    reinterpret_cast<void*>(&ProbeXmemFree),
};

__declspec(dllexport) int ScarlettGuestMain() {
    if (XGameRuntimeInitialize() != 0) {
        return 10;
    }
    const uint32_t dev_type = XSystemGetDeviceType();
    if (dev_type == 0) {
        XGameRuntimeUninitialize();
        return 11;
    }
    if (ProbeRelocatedGlobal() != kRelocMagicValue) {
        XGameRuntimeUninitialize();
        return 12;
    }
    const uint64_t stub1 = ProbeMissingNamedStub();
    const uint64_t stub2 = ProbeMissingOrdinalStub();
    XGameRuntimeUninitialize();
    return (stub1 == 0 && stub2 == 0) ? 0 : 13;
}

}  // extern "C"
