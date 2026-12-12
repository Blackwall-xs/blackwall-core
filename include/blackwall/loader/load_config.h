// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The LOAD_CONFIG directory of a manually mapped image.
//
// The host loader rewrites two parts of that directory before it runs a module,
// and a manual mapping has to do the same or the module faults on its first
// /GS-protected function:
//
//  * `SecurityCookie` - the address of the module's stack cookie. An image built
//    with `/GS` reads and writes it in every protected prologue, so it has to be
//    a writable address in this process. An image that carries none (or one that
//    points outside the image) gets a runner-owned cookie.
//  * `GuardCFCheckFunctionPointer` / `GuardCFDispatchFunctionPointer` - the
//    addresses of the variables holding the Control Flow Guard check and
//    dispatch functions. The host's own `__guard_check_icall` rejects every guest
//    address because the guest image was never registered with the host's CFG
//    bitmap, so a /guard:cf title would fail its first indirect call. Both are
//    pointed at runner functions that accept the call.
//
// Everything here is bounded against the committed image: a directory, cookie or
// guard variable outside it is a ParseError, not a write into host memory.

#include <cstddef>
#include <cstdint>

#include "blackwall/core/status.h"

namespace blackwall {

// The changes one image's LOAD_CONFIG directory carries after PrepareLoadConfig.
struct LoadConfigState {
    uint64_t directory_address = 0;
    uint32_t directory_size = 0;

    // Where the directory's fields live (a VA inside the image) and what they
    // held before this module rewrote them.
    uint64_t cookie_field_address = 0;
    uint64_t cookie_original = 0;
    bool cookie_replaced = false;

    uint64_t guard_check_slot = 0;  // VA of the __guard_check_icall_fptr variable
    uint64_t guard_check_original = 0;
    uint64_t guard_dispatch_slot = 0;
    uint64_t guard_dispatch_original = 0;
    bool guard_replaced = false;

    // Runner-owned executable page holding the two-byte `jmp rax` the dispatch
    // function has to be, released by RestoreLoadConfig.
    void* guard_dispatch_thunk = nullptr;

    void* cookie_memory = nullptr;  // runner-owned cookie, when the image had none
    bool applied = false;
};

// Prepares the LOAD_CONFIG directory of the image mapped at
// [image_base, image_base + image_size). `directory` must be a VA inside the
// image. `directory_size` is the data directory's Size (0 asks for the struct's
// own Size field). On failure nothing was rewritten.
Status PrepareLoadConfig(uint8_t* image_base, uint32_t image_size, const void* directory,
                         uint32_t directory_size, LoadConfigState* out);

// Puts back every field PrepareLoadConfig rewrote and releases the runner cookie.
// Safe to call twice and safe on a state that was never applied.
void RestoreLoadConfig(LoadConfigState* state);

}  // namespace blackwall
