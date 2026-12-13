// SPDX-License-Identifier: GPL-3.0-or-later
//
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

// Console placeholder reservations, plain commits inside them, and the
// plain-reservation release shape. A reservation the runner takes for the
// console's placeholder split is a plain host MEM_RESERVE recorded in the
// xgameruntime registry; a commit inside the range lands as a plain host
// commit at the requested address; and the release the title asks for with
// VirtualFree(addr, size, MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER) is pure
// bookkeeping, because the placeholder was never real and the host rejects
// a nonzero-size MEM_RELEASE with ERROR_INVALID_PARAMETER.

#include <cstdint>
#include <cstring>
#include <iostream>

#include "blackwall/gdk/xgameruntime_abi.h"

#include "../src/loader/guest_modules.h"

#if defined(_WIN32)
#include <windows.h>

namespace {

// The registry query the loader's VirtualFree shaping looks up by name;
// no public header carries it yet.
extern "C" BOOL __stdcall BlackwallConsoleReservationSplits(LPVOID address, SIZE_T size);

// Console 64 KB page bits (both set, MEM_COMMIT clear): the shape a commit
// inside a recorded reservation takes. The reservation itself is recorded
// from the placeholder-split shape the title asks by: MEM_RESERVE with the
// console placeholder bit, which the runner answers with a plain host
// MEM_RESERVE and records, because the placeholder split is bookkeeping.
constexpr uint32_t kConsole64KPages = 0x20400000u;
constexpr DWORD kConsolePlaceholderReserve = MEM_RESERVE | 0x00040000u;
constexpr DWORD kPlaceholderSplit = MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "[test_xmem_console_reservation] FAILED: " #cond    \
                      << " at line " << __LINE__ << "\n";                    \
            return 1;                                                        \
        }                                                                    \
    } while (0)

void* Offset(void* base, uintptr_t bytes) {
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(base) + bytes);
}

}  // namespace

int main() {
    // The reservation: the placeholder-split shape, null address. The shim
    // answers it with a plain host MEM_RESERVE and records the range.
    void* base = XMemVirtualAlloc(nullptr, 0x40000, kConsolePlaceholderReserve, 0, 0);
    CHECK(base != nullptr);
    CHECK((reinterpret_cast<uintptr_t>(base) & 0xFFFFu) == 0);

    // The registry answers for the whole range and for a sub-range of it,
    // and for nothing outside it or null.
    CHECK(BlackwallConsoleReservationSplits(base, 0x40000) == TRUE);
    CHECK(BlackwallConsoleReservationSplits(Offset(base, 0x10000), 0x20000) == TRUE);
    CHECK(BlackwallConsoleReservationSplits(Offset(base, 0x10000000ull), 0x10000) == FALSE);
    CHECK(BlackwallConsoleReservationSplits(nullptr, 0x10000) == FALSE);

    // The plain commit: a commit the title asks for inside the range, still
    // carrying the 64 KB page bits and no MEM_COMMIT bit, lands as a plain
    // host commit at the requested address.
    void* piece = XMemVirtualAlloc(Offset(base, 0x10000), 0x10000, kConsole64KPages, 0,
                                   PAGE_READWRITE);
    CHECK(piece == Offset(base, 0x10000));
    std::memset(piece, 0xAB, 0x10000);
    CHECK(static_cast<unsigned char*>(piece)[0x1234] == 0xAB);

    // The split the title asks for with a nonzero size and the placeholder
    // bit is bookkeeping: the loader's VirtualFree shaping consults the
    // registry and answers without calling the host, because the host
    // refuses a nonzero-size MEM_RELEASE.
    CHECK(blackwall::guest::GuestVirtualFreeShape(piece, 0x10000, kPlaceholderSplit) == TRUE);
    CHECK(::VirtualFree(piece, 0x10000, MEM_RELEASE) == 0);
    CHECK(GetLastError() == ERROR_INVALID_PARAMETER);

    // A nonzero-size release without the placeholder bit is a console
    // sub-range release: decommitted for real, and the piece can be
    // committed again afterwards.
    void* piece2 = XMemVirtualAlloc(Offset(base, 0x20000), 0x10000, kConsole64KPages, 0,
                                    PAGE_READWRITE);
    CHECK(piece2 == Offset(base, 0x20000));
    CHECK(blackwall::guest::GuestVirtualFreeShape(piece2, 0x10000, MEM_RELEASE) == TRUE);
    void* recommitted =
        XMemVirtualAlloc(Offset(base, 0x20000), 0x10000, kConsole64KPages, 0, PAGE_READWRITE);
    CHECK(recommitted == Offset(base, 0x20000));

    // The pieces decommit the ordinary way too, so the whole reservation
    // can release.
    CHECK(blackwall::guest::GuestVirtualFreeShape(piece, 0x10000, MEM_RELEASE) == TRUE);
    CHECK(blackwall::guest::GuestVirtualFreeShape(piece2, 0x10000, MEM_RELEASE) == TRUE);

    // The whole reservation releases the ordinary way.
    CHECK(XMemVirtualFree(base, 0, MEM_RELEASE));

    // Physical aliasing across repeated pool cycles, the shape the title's
    // GPU page pools use: one physical allocation, then per cycle two 64 KB
    // placeholder reservations with one view each mapped onto the same
    // pages, a write through one view read back through the other, and an
    // unmap of both views. Every cycle has to alias, not just the first one.
    size_t page_count = 4;
    size_t pages[4] = {};
    CHECK(XMemAllocatePhysicalPages(0, &page_count, pages) != 0);
    CHECK(page_count == 4);
    for (int cycle = 0; cycle < 4; ++cycle) {
        void* pool_a = XMemVirtualAlloc(nullptr, 0x40000, kConsole64KPages, 0, 0);
        CHECK(pool_a != nullptr);
        void* pool_b = XMemVirtualAlloc(nullptr, 0x40000, kConsole64KPages, 0, 0);
        CHECK(pool_b != nullptr);
        void* view_a = XMemMapPhysicalPages(pool_a, 4, pages);
        CHECK(view_a == pool_a);
        void* view_b = XMemMapPhysicalPages(pool_b, 4, pages);
        CHECK(view_b == pool_b);
        std::memset(view_a, 0x5A, 64);
        CHECK(static_cast<unsigned char*>(view_b)[0] == 0x5A);
        CHECK(XMemMapPhysicalPages(pool_a, 1, nullptr) == pool_a);
        CHECK(XMemMapPhysicalPages(pool_b, 1, nullptr) == pool_b);
    }
    CHECK(XMemFreePhysicalPages(4, pages) != 0);

    std::cout << "[test_xmem_console_reservation] all checks passed\n";
    return 0;
}

#else  // !defined(_WIN32)

// The console reservation shape is Win32 page management; the Linux CI job
// exercises the mapping engine host build instead.
int main() { return 0; }

#endif  // defined(_WIN32)
