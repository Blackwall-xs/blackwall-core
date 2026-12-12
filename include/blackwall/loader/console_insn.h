// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Blackwall — Zen 2 console CPU instruction decoder & Windows VEH emulator.
// Emulates AMD Zen 2 / SSE4a instructions missing on Intel or older CPUs:
//   CLWB, CLZERO (and 12-byte CLZERO loops), RDPRU, MONITORX, MWAITX,
//   RDPID, SSE4a EXTRQ, SSE4a INSERTQ.

#include <cstddef>
#include <cstdint>
#include <optional>

namespace blackwall::console_insn {

enum class Kind : uint8_t {
    Clwb,
    Clzero,
    ClzeroLoop,
    Rdpru,
    Monitorx,
    Mwaitx,
    Rdpid,
    Extrq,
    Insertq,
    Ud2,
};

struct Decoded {
    Kind kind = Kind::Ud2;
    size_t length = 0;
    uint8_t reg = 0;        // Rdpid target GPR or ClzeroLoop end_reg (CONTEXT order 0..15)
    uint8_t dst = 0;        // XMM dst (0..15)
    uint8_t src = 0;        // XMM src (0..15)
    bool has_src = false;   // Extrq reg form or Insertq reg form
    uint8_t len = 0;        // SSE4a immediate length
    uint8_t idx = 0;        // SSE4a immediate index
    bool addr_size_32 = false;
};

// Pure decoder for x86-64 Zen 2 console-only instructions.
std::optional<Decoded> Decode(const uint8_t* code, size_t size);

// Pure SSE4a bitfield helpers (6-bit length where 0 means 64).
uint64_t EvalExtrq(uint64_t value, uint8_t len, uint8_t idx);
uint64_t EvalInsertq(uint64_t dst, uint64_t src, uint8_t len, uint8_t idx);

// Installs (idempotently) the Windows Vectored Exception Handler that intercepts
// STATUS_ILLEGAL_INSTRUCTION for Zen 2 console instructions. Safe no-op on non-Windows.
bool InstallVectoredHandler();
void RemoveVectoredHandler();
uint64_t EmulatedInstructionCount();
uint64_t PatchedSiteCount();

// F75 (#221): how many bytes one exception may zero for a detected tight
// CLZERO loop, rounded down to whole 64-byte lines internally. The default is
// 2 MiB and the ceiling is 2 GiB (the pre-F75 hard bound); values below 64
// clamp up to one line. The batch is what turns a multi-megabyte CLZERO loop
// from one exception per 64-byte line into a handful.
void SetClzeroBatchLimit(size_t bytes);
size_t ClzeroBatchLimit();

// F75 (#221): drops the thread-local VirtualQuery permission region every
// thread may hold. The VirtualAlloc/VirtualProtect/VirtualFree HLE hooks and
// the kernel memory manager call this after they change a page's protection,
// so a cached "writable" answer cannot outlive the protection that backed it.
void InvalidatePermissionCache();

// F75 (#221): how often the VEH emulator answered a permission question from
// its thread-local cache and how often it had to call VirtualQuery. The gap
// between the two is the kernel round-trips the cache removed.
uint64_t PermissionCacheHits();
uint64_t PermissionCacheMisses();

}  // namespace blackwall::console_insn
