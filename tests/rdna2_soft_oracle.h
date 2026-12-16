// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #346: a clean-room software reference executor for the RDNA2 compute
// instruction subset the lifter emits. It decodes a GFX10 compute program with
// the repository's own instruction decoder and steps it in software - SALU,
// VALU, the EXEC-mask control flow, scalar memory loads, group-shared memory
// and the FLAT/GLOBAL loads, stores and atomics - over a Wave32 or Wave64
// dispatch, so a test can cross-check the buffer a lifted DXIL module leaves on
// a host adapter against the answer the ISA itself gives for the same code and
// the same inputs.
//
// The executor is a test oracle, not a product path: nothing outside tests/
// links it. It models one workgroup per dispatch, clears the group-shared block
// between workgroups, and treats `s_barrier` as a wave-order point (every wave
// of the group runs to its end before the next one starts) rather than a
// hardware barrier, so a kernel that relies on one wave observing another's
// group-shared store mid-wave is outside what this oracle orders. Every
// instruction it does not model returns a failure that names the form and its
// offset, never a silent zero.
//
// Two model limits are deliberate and stated here so a kernel author knows
// the contract: a FLAT/GLOBAL `saddr` base is read as its 32-bit low half
// only (the high half of the 64-bit address pair is not added), and a
// group-shared byte address outside `lds_bytes` clamps to dword 0, mirroring
// the lifter's own group-shared addressing clamp.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/gpu/rdna2_native.h"

namespace blackwall::test {

struct SoftOracleResult {
    bool ok = false;
    // The first fault or unsupported form, naming the instruction and the
    // byte offset it was fetched from.
    std::string error;
    // Instruction steps executed across every wave of the dispatch.
    uint64_t steps = 0;
    // Waves the dispatch ran.
    uint32_t waves = 0;
};

// The memory the dispatch reads and writes:
//  - `constants` is the scalar-memory backing buffer (`s_load_dword*`), in
//    dwords indexed by byte offset; it is read-only to the oracle.
//  - `global` is the device memory the FLAT and GLOBAL families address, in
//    dwords indexed by byte offset. It carries the inputs the program loads and
//    the outputs its stores and atomics leave behind.
struct SoftOracleMemory {
    std::vector<uint32_t> constants;
    std::vector<uint32_t> global;
};

// Runs `program` from offset 0 over a single workgroup of `program.threads`
// threads, in waves of 32 lanes (`wave64 == false`) or 64 lanes
// (`wave64 == true`). Each wave starts with its registers zero and EXEC set to
// its own active lanes; the group-shared block is sized from
// `program.lds_bytes` and zeroed once per workgroup. `global` is updated in
// place.
SoftOracleResult RunSoftDispatch(const blackwall::rdna2::NativeProgram& program,
                                 SoftOracleMemory& memory,
                                 uint64_t max_steps_per_wave = 1000000u);

}  // namespace blackwall::test
