// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Guest C++ exceptions and the PC-to-image hooks (F72, issue #218).
//
// What has to hold:
//   * the HLE registry carries the guest throw hook
//     (`vcruntime140.dll!_CxxThrowException`) and the PC-to-image hook
//     (`kernel32.dll!RtlPcToFileHeader`);
//   * a C++ raise that goes through the throw hook unwinds and is caught,
//     so a guest exception crosses frames cleanly;
//   * `RtlPcToFileHeader` through the hook answers the image base for a PC
//     inside a manually mapped guest module - which the host function
//     cannot do, because the host loader does not know the image exists;
//   * a guest module whose exception function table mapping did not
//     register is registered by the safety net on demand, and an image with
//     no exception directory at all unwinds by having nothing to find.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstring>

#include "../src/loader/guest_modules.h"
#include "blackwall/runtime/hle_api.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "[f72-cxx] FAILED: %s at %s:%d\n",           \
                         #cond, __FILE__, __LINE__);                          \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

#define FAIL(msg)                                                             \
    do {                                                                      \
        std::fprintf(stderr, "[f72-cxx] FAILED: %s at %s:%d\n",               \
                     msg, __FILE__, __LINE__);                                \
        ++g_failures;                                                         \
    } while (0)

// A minimal image-relative ThrowInfo: no unwinder, no catchable types. Only
// `catch (...)` can match it, which is the point: the raise itself has to
// unwind, not to match a type. The layout is the x64 one, where every
// pointer field is a 32-bit offset from the image base the unwinder resolves
// through RtlPcToFileHeader of the throw site. Zero means null everywhere.
#pragma pack(push, 8)
struct MinimalThrowInfo {
    unsigned int attributes = 0;
    int pmfnUnwind = 0;
    int pForwardCompat = 0;
    int pCatchableTypeArray = 0;
};
#pragma pack(pop)

// Thrown through the hook, caught below.
alignas(16) static char g_thrown_object[64];

// A code address of this test image, for the PC-to-image checks.
__declspec(noinline) static void MakeFileProbe() {}

}  // namespace

int main() {
    std::fprintf(stderr, "[f72-cxx] stage:hooks\n");
    void* throw_hook = blackwall::hle::LookupOverride("vcruntime140.dll",
                                                      "_CxxThrowException", false, 0);
    CHECK(throw_hook != nullptr);
    void* pc_hook = blackwall::hle::LookupOverride("kernel32.dll", "RtlPcToFileHeader",
                                                   false, 0);
    CHECK(pc_hook != nullptr);

    std::fprintf(stderr, "[f72-cxx] stage:raise\n");
    // same call a guest linked against the host runtime makes on `throw`,
    // with a ThrowInfo the guest's own image would have carried.
    bool caught = false;
    {
        MinimalThrowInfo info{};
        using CxxThrowFn = void(__stdcall*)(void*, const void*);
        const auto raise = reinterpret_cast<CxxThrowFn>(throw_hook);
        try {
            raise(g_thrown_object, &info);
            FAIL("the raise through the throw hook did not raise");
        } catch (...) {
            caught = true;
        }
    }
    CHECK(caught);

    std::fprintf(stderr, "[f72-cxx] stage:synthetic-module\n");
    // buffer carrying minimal DOS and NT headers and no exception directory.
    // The hook must answer its base, where the host function answers null.
    {
        auto* image = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536,
                                                         MEM_COMMIT | MEM_RESERVE,
                                                         PAGE_READWRITE));
        CHECK(image != nullptr);
        std::memset(image, 0, 512);
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image);
        dos->e_magic = IMAGE_DOS_SIGNATURE;
        dos->e_lfanew = sizeof(IMAGE_DOS_HEADER);
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
        nt->Signature = IMAGE_NT_SIGNATURE;
        nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
        nt->FileHeader.NumberOfSections = 0;
        nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
        nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
        nt->OptionalHeader.NumberOfRvaAndSizes = 16;
        // DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress stays
        // 0: an image with no function table unwinds by having nothing to
        // find, and the safety net must answer true for it, not false.

        blackwall::guest::RegisterModule(image, 65536, "f72-synthetic.dll", false);
        void* inside = image + 4096;

        // The safety net: the module's PC is one whose image unwinds.
        CHECK(blackwall::guest::EnsureModuleUnwindRegistered(inside));

        // The hook: the host function cannot see this image, the registry can.
        using RtlPcFn = PVOID(WINAPI*)(PVOID, PVOID*);
        const auto hook = reinterpret_cast<RtlPcFn>(pc_hook);

        // The real host function, reached around the hook: it must answer
        // null for an image it does not know.
        const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        const auto real = reinterpret_cast<RtlPcFn>(
            reinterpret_cast<void*>(GetProcAddress(kernel32, "RtlPcToFileHeader")));
        PVOID host_base = reinterpret_cast<PVOID>(1);
        const PVOID host_answer = real ? real(inside, &host_base) : nullptr;
        CHECK(host_answer == nullptr);

        PVOID hook_base = nullptr;
        const PVOID hook_answer = hook(inside, &hook_base);
        CHECK(hook_answer == reinterpret_cast<PVOID>(image));
        CHECK(hook_base == reinterpret_cast<PVOID>(image));

        // A PC in a real host image still answers through the host path:
        // the test's own image base, unchanged by anything here. The PC is a
        // code address of this image - a stack address lies in no image, and
        // both the host function and the hook answer null for one.
        PVOID outside_base = nullptr;
        const PVOID outside_answer = hook(reinterpret_cast<PVOID>(&MakeFileProbe),
                                          &outside_base);
        CHECK(outside_answer == reinterpret_cast<PVOID>(GetModuleHandleW(nullptr)));
        CHECK(outside_base == reinterpret_cast<PVOID>(GetModuleHandleW(nullptr)));
        // A stack address is in no image: null from both, and no invention.
        PVOID stack_base = reinterpret_cast<PVOID>(1);
        int on_stack = 0;
        const PVOID stack_answer = hook(&on_stack, &stack_base);
        CHECK(stack_answer == nullptr);
        CHECK(stack_base == nullptr);

        blackwall::guest::UnregisterModule(image);
        VirtualFree(image, 0, MEM_RELEASE);
    }

    std::fprintf(stderr, "[f72-cxx] stage:junk-module\n");
    {
        auto* junk = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096,
                                                        MEM_COMMIT | MEM_RESERVE,
                                                        PAGE_READWRITE));
        CHECK(junk != nullptr);
        std::memset(junk, 0xAB, 4096);  // no MZ, no PE
        blackwall::guest::RegisterModule(junk, 4096, "f72-junk.dll", false);
        CHECK(!blackwall::guest::EnsureModuleUnwindRegistered(junk + 16));
        blackwall::guest::UnregisterModule(junk);
        VirtualFree(junk, 0, MEM_RELEASE);
    }

    // 5. A PC in no module at all is not one of ours.
    {
        // Below the lowest plausible mapping there is nothing of ours.
        CHECK(!blackwall::guest::EnsureModuleUnwindRegistered(
            reinterpret_cast<const void*>(0x1000)));
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "[f72-cxx] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[f72-cxx] all checks passed\n");
    return 0;
}
