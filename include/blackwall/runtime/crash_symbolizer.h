// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Symbolization of a loader or runtime crash.
//
// A crash inside a manually mapped title has no module in the host's module
// list and no symbols anywhere on disk. What the runner does have is the mapped
// image itself: its base, its size and its export directory. That is enough to
// turn a faulting address into a line a maintainer can act on --
// `xtitleside.dll+0x1234 XTitleSideValue+0x14 (guest)` -- for a guest image and
// for a host module alike, in process, without a symbol server and without
// reading a single file.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace blackwall {

// One address, resolved as far as the process can resolve it.
struct SymbolizedFrame {
    uint64_t address = 0;

    // The module that contains the address, by base name ("xtitleside.dll"), or
    // empty when no module does. `module_base` is that module's load address and
    // `module_offset` the address's distance into it.
    std::string module;
    uint64_t module_base = 0;
    uint64_t module_offset = 0;
    // True when the module came from the guest registry (a mapped title image)
    // rather than from the host's own module list.
    bool guest_module = false;

    // The nearest export at or below the address, or empty when the module
    // exports nothing below it. `symbol_offset` is `address - symbol_address`.
    std::string symbol;
    uint64_t symbol_offset = 0;
    uint64_t symbol_address = 0;
};

// A symbolized crash: the exception, plus the faulting address and the stack.
struct CrashSymbol {
    // The names avoid the loader's own exception_code / exception_address
    // macros, which <windows.h> defines and any consumer of this header may see.
    uint32_t code = 0;
    std::string code_name;     // "ACCESS_VIOLATION (0xC0000005)" style name
    uint64_t fault_address = 0;
    std::vector<SymbolizedFrame> frames;

    // One line per frame, the exception first:
    //   ACCESS_VIOLATION (0xC0000005) at 0x0000000000000000
    //   #0 0x00007FF6A1B41002 test_crash_symbolizer.exe+0x1002
    std::string Text() const;
};

// The name of an exception code, or null when this build does not know it.
// Covers the codes the loader, the console instruction emulation and the host
// CRT raise in practice (access violation, illegal instruction, divide by zero,
// stack overflow, fast fail and the rest of the list below in the source).
const char* ExceptionCodeName(uint32_t code) noexcept;

// Resolves one address against the guest module registry first, then against the
// host's module list.
SymbolizedFrame SymbolizeAddress(uint64_t address);

// Resolves the faulting address, then each stack entry, up to `max_frames`
// frames in total. Entries that repeat the previous address are dropped, as are
// zero entries, which is what an unwound stack mostly holds. Stack frames
// below the first host frame after guest code are stale leftovers from
// earlier shim calls and are eliminated, so they cannot pollute attribution.
CrashSymbol SymbolizeCrash(uint32_t code, uint64_t fault_address,
                           const uint64_t* stack, size_t stack_frames, size_t max_frames = 16);

// The same for a real Windows exception: the exception address, the instruction
// pointer of the context the exception left behind, and the return addresses the
// stack holds. On a non-Windows host this reports the code and nothing else.
// `exception_pointers` is a const EXCEPTION_POINTERS*.
CrashSymbol SymbolizeException(const void* exception_pointers);

// Issue #774: the allocation-free counterparts the crash report's fixed path
// uses. Same fields as CrashSymbol, written into fixed arrays with no heap use,
// so a fault the heap cannot survive still produces a symbolized report.
struct FixedSymbolizedFrame {
    uint64_t address = 0;
    char module[64] = {};
    uint64_t module_offset = 0;
    bool guest_module = false;
    char symbol[128] = {};
    uint64_t symbol_offset = 0;
};

struct FixedCrashSymbol {
    char code_name[64] = {};
    uint64_t fault_address = 0;
    FixedSymbolizedFrame frames[16];
    size_t frame_count = 0;
};

// Symbolizes the exception into `out` without allocating. `out` may not be null.
void SymbolizeExceptionFixed(const void* exception_pointers, FixedCrashSymbol* out);

// Formats `symbol` as CrashSymbol::Text does into `out`, NUL-terminated, and
// returns the length written (never more than `cap - 1`). No heap use.
size_t FormatCrashSymbolText(const FixedCrashSymbol& symbol, char* out, size_t cap);

}  // namespace blackwall
