// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/seh_call.h"

#include "blackwall/runtime/av_trace.h"

#if defined(_MSC_VER)
#include <windows.h>
#endif

// Plain C on purpose: a frame the C++ unwinder describes cannot carry __try,
// and the guest entry this wraps is called by the runner's boot path, which
// holds C++ locals the wrapper must never see. The filter runs during the
// second pass, so a guest handler that already swallowed the exception first
// chance is gone by then and this names what survived it.

namespace blackwall {

namespace {

#if defined(_MSC_VER)

LONG WINAPI SehFaultFilter(EXCEPTION_POINTERS* info) {
    AvTraceNoteFault(reinterpret_cast<const EXCEPTION_POINTERS*>(info), "seh-wrapped guest call");
    // The crash report's unhandled filter still has to see this.
    return EXCEPTION_CONTINUE_SEARCH;
}

#endif

}  // namespace

uint32_t SehCallGuest(uint64_t (*fn)(void*), void* ctx, int* out_exit_code) {
#if defined(_MSC_VER)
    __try {
        const uint64_t value = fn(ctx);
        if (out_exit_code) {
            *out_exit_code = static_cast<int>(value);
        }
        return 0;
    } __except (SehFaultFilter(GetExceptionInformation())) {
        // Unreachable while the filter continues the search: the body runs
        // only when the filter says it handles the exception, which it never
        // does. Kept so the construct is legal and reads whole.
        return 1;
    }
#else
    // A host without SEH cannot wrap; the direct call keeps the boot path
    // whole and the fault reporting stays with the vectored tracer.
    const uint64_t value = fn ? fn(ctx) : 0;
    if (out_exit_code) {
        *out_exit_code = static_cast<int>(value);
    }
    return 0;
#endif
}

}  // namespace blackwall
