// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Blackwall — Zen 2 console CPU instruction decoder & Windows VEH emulator.
// Emulates AMD Zen 2 / SSE4a instructions missing on Intel or older CPUs:
//   CLWB, CLZERO (and 12-byte CLZERO loops), RDPRU, MONITORX, MWAITX,
//   RDPID, SSE4a EXTRQ, SSE4a INSERTQ.

#include <cstddef>
#include <array>
#include <cstdint>
#include <optional>

namespace blackwall::console_insn {

enum class Kind : uint8_t {
    Clwb,
    Clflush,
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
    // Offsets inside the instruction, for the CLWB -> CLFLUSH hot patch:
    // where the 0x66 prefix and the ModRM byte sit.
    uint8_t prefix_offset = 0;
    uint8_t modrm_offset = 0;
};

// Pure decoder for x86-64 Zen 2 console instructions.
std::optional<Decoded> Decode(const uint8_t* code, size_t size);

// The linear address a CLFLUSH/CLFLUSHOPT/CLWB instruction targets, from the
// instruction bytes and the faulting thread's 16 general-purpose registers in
// CONTEXT order. Answers null for a register form, a segmented operand or an
// instruction that is not a flush. Exposed for the VEH and for tests.
std::optional<uint64_t> FlushTarget(const uint8_t* code, size_t avail,
                                    uint64_t* const* gprs, uintptr_t next_rip);

// True when the host CPU executes CLWB natively (CPUID leaf 7, EBX bit 24).
// A host without it raises an illegal-instruction fault on every CLWB the
// title runs, which is what the VEH patches.
bool HostHasClwb();

// The in-place CLWB -> CLFLUSH patch: `66 0F AE /6` becomes `3E 0F AE /7`,
// same length, same memory operand. Returns false when `code` does not hold
// a decodable CLWB of at most 15 bytes.
std::optional<std::array<uint8_t, 16>> ClwbToClflushPatch(const uint8_t* code, size_t size);

// Pure SSE4a bitfield helpers (6-bit length where 0 means 64).
uint64_t EvalExtrq(uint64_t value, uint8_t len, uint8_t idx);
uint64_t EvalInsertq(uint64_t dst, uint64_t src, uint8_t len, uint8_t idx);

// Installs (idempotently) the Windows Vectored Exception Handler that
// intercepts STATUS_ILLEGAL_INSTRUCTION for Zen 2 console instructions and
// STATUS_ACCESS_VIOLATION for CLWB/CLFLUSH against unmapped console GPU
// addresses. Safe no-op on non-Windows.
bool InstallVectoredHandler();
void RemoveVectoredHandler();
uint64_t EmulatedInstructionCount();
uint64_t PatchedSiteCount();
// Issue #1073 test seam: installs the executable CLZERO-loop stub for the
// 12-byte loop at `rip` and patches its 5-byte entry jump exactly as the VEH
// path does, without needing an illegal-instruction fault first. Returns false
// on non-Windows or when the site or loop shape is refused.
bool PatchClzeroLoopForTest(uintptr_t rip, const uint8_t* code12);
// How many faulting CLWB/CLFLUSH instructions against unreadable addresses
// were stepped over (Rip advanced, memory untouched).
uint64_t FlushSkipCount();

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
