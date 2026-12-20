// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// F29 - a plain-C structured-exception guard around the host driver's pipeline
// compiler.
//
// A title that streams its PSOs asks the driver to compile tens of thousands of
// pipeline states, and a driver compiler that faults on one of them takes the
// whole process down: an access violation inside the driver's shader compiler is
// not a status the caller can inspect, and the title that would have skipped the
// state never gets the chance. MSVC's `__try`/`__except` turns that fault into a
// value the caller can act on, and the guard here is the only place in the tree
// that uses it.
//
// The header is plain C on purpose. MSVC refuses `__try` in a function that needs
// object unwinding (C2712), so the guarded function may not own anything with a
// destructor: it takes a C function pointer and a `void*` and keeps nothing but
// scalars of its own. Everything the compile really needs - the description, the
// modules, the out pointer - lives in the caller's context structure, which is why
// the guard never appears in the C++ path except as one call.
//
// A fault is recorded, not swallowed: the record names the module and the
// module-relative RVA the fault happened at, the console state digest and the
// shader hash that was being compiled, and the call answers `E_FAIL`, which is
// the same answer a driver that refuses a state gives.
//
// Issue #525: the guard catches the access-violation class only. An access
// violation or an in-page error inside the driver compiler is the fault class a
// driver compiler is known to raise on one state; every other exception code
// (a breakpoint, an integer divide by zero, a C++ throw) is passed through to
// the process's own handlers instead of being rewritten into a refused state.

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#define BW_PSO_SEH_CALL __cdecl
#else
#define BW_PSO_SEH_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

// E_FAIL, spelled out so this header needs no Windows SDK.
#define BW_PSO_SEH_E_FAIL ((long)0x80004005L)
// Issue #575: the named refusal a contained compute compile answers with.
// SEVERITY_ERROR | FACILITY_ITF | 0x0575, the issue number, beside E_FAIL. A
// driver that refuses a state answers E_FAIL; this names the compiler fault the
// guard contained so a caller can tell the two refusals apart.
#define BW_PSO_SEH_E_COMPILE_FAULT ((long)0x80040575L)

// Issue #575: the compute pipeline shapes the guard records beside a fault.
// The bits combine, so a lifted compute program that reads a descriptor table
// and spills registers carries both.
#define BW_PSO_COMPUTE_SHAPE_PLAIN 0u
#define BW_PSO_COMPUTE_SHAPE_SPILL_ARENA 1u
#define BW_PSO_COMPUTE_SHAPE_DESCRIPTOR_TABLE 2u

// The characters kept of a faulting module's file name, and of the label the
// caller gives the call. A longer name is truncated, so no record allocates.
#define BW_PSO_SEH_MODULE_CHARS 64
#define BW_PSO_SEH_WHAT_CHARS 40
// How many fault records the guard keeps for a run to read back.
#define BW_PSO_SEH_FAULT_SLOTS 32

// What the guard hands back about a fault it caught. Every field is plain data,
// so a caller can keep or print it without touching the guard again.
typedef struct BwPsoCompileFault {
    // 1 when the call faulted and this record describes it, 0 for a clean call.
    int32_t handled;
    // The SEH exception code, e.g. 0xC0000005 for an access violation. The name
    // avoids `exception_code` itself, which MSVC reserves inside a __try block.
    uint32_t code;
    // Where the fault happened, and the base of the module holding that address
    // with the RVA it implies. `module` is the file name alone; an address that
    // belongs to no module leaves `module` empty and `module_rva` at zero.
    uint64_t fault_address;
    uint64_t module_base;
    uint64_t module_rva;
    // The digest of the pipeline state being built and the hash of the shader
    // the driver was compiling, as the caller named them.
    uint64_t state_digest;
    uint64_t shader_hash;
    // Issue #575: the compute pipeline shape the compile was building, one of
    // the BW_PSO_COMPUTE_SHAPE_* values (or the OR of both bits), and zero for
    // a graphics compile or a call that named no shape.
    uint32_t compute_shape;
    char what[BW_PSO_SEH_WHAT_CHARS];
    char module[BW_PSO_SEH_MODULE_CHARS];
} BwPsoCompileFault;

// The body the guard runs: the actual driver call, with the caller's context. It
// returns an HRESULT, and it must not throw - a C++ exception raised here is not
// what this guard exists for.
typedef long(BW_PSO_SEH_CALL* BwPsoCompileBody)(void* context);

// True when the exception code is one the guard catches: the access-violation
// class only (0xC0000005 EXCEPTION_ACCESS_VIOLATION and 0xC0000006
// EXCEPTION_IN_PAGE_ERROR). Any other code is left to outer handlers.
int32_t BW_PSO_SEH_CALL BwPsoGuardHandlesCode(uint32_t exception_code);

// The guard policy for one raw value of the guard switch. Unset, empty, `auto`
// and an unparseable value resolve to auto: on for every adapter vendor, AMD
// and non-AMD alike, because the access-violation class the guard contains is a
// driver compiler hazard on every vendor and the guard was on for every vendor
// before issue #525. `on`/`1`/`true`/`yes` and `off`/`0`/`false`/`no` override
// it, in any case. `unparseable` reports a value that was none of those words
// and behaved as auto. Pure: no environment read, no logging.
typedef struct BwPsoGuardPolicy {
    int32_t enabled;
    int32_t from_environment;
    int32_t unparseable;
} BwPsoGuardPolicy;

BwPsoGuardPolicy BW_PSO_SEH_CALL BwPsoGuardPolicyFromValue(const char* value);

// Runs `body(context)` under the guard. A fault is logged to stderr once per
// distinct faulting address, recorded for `BwPsoGuardFaultAt`, and answered with
// `E_FAIL`; a clean call answers whatever the body answered. Only an
// access-violation class code is caught; another exception continues to the
// caller's own handlers. `out_fault` may be null, and is zeroed before the call
// when it is not.
long BW_PSO_SEH_CALL BwPsoGuardedCompile(BwPsoCompileBody body, void* context, const char* what,
                                         uint64_t state_digest, uint64_t shader_hash,
                                         BwPsoCompileFault* out_fault);

// Issue #575: the guarded compile of a compute pipeline state, with its shape
// and the containment policy. `contain` zero keeps the call BwPsoGuardedCompile
// is: a fault is recorded with its shape and answered E_FAIL. When `contain` is
// non-zero a caught fault is recorded with its shape, its module, RVA and the
// state and shader digests, and answered with the named refusal
// BW_PSO_SEH_E_COMPILE_FAULT instead of E_FAIL. Only an access-violation class
// code is caught, exactly as above.
long BW_PSO_SEH_CALL BwPsoGuardedComputeCompile(BwPsoCompileBody body, void* context,
                                                const char* what, uint64_t state_digest,
                                                uint64_t shader_hash, uint32_t compute_shape,
                                                int32_t contain, BwPsoCompileFault* out_fault);

// Issue #575: the name of a compute shape bit set, for the diagnostic line and
// the refusal record. Pure and allocation-free.
const char* BW_PSO_SEH_CALL BwPsoComputeShapeName(uint32_t compute_shape);

// How many faults the guard has caught in this process, and the record of the
// `index`-th of them (0 is the oldest still held).
uint64_t BW_PSO_SEH_CALL BwPsoGuardFaultCount(void);
int32_t BW_PSO_SEH_CALL BwPsoGuardFaultAt(uint32_t index, BwPsoCompileFault* out_fault);

// Forgets the recorded faults. The count keeps counting: it is a run's total.
void BW_PSO_SEH_CALL BwPsoGuardResetFaults(void);

#ifdef __cplusplus
}  // extern "C"
#endif
