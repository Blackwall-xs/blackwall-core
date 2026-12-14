// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// A minimal shim-side producer for the AV trace cross-module test. It links
// `blackwall_core` itself, so its copy of `av_trace.cpp` maps the same named
// page `Local\BlackwallAvTrace-<pid>` the runner's test process maps. A record
// it makes there is the record the runner's reader must see; a record it made
// in a per-module static would never reach it.

#include "blackwall/runtime/av_trace.h"

#include <cstdint>

extern "C" {

__declspec(dllexport) void AvTraceProbeArm(bool armed) {
    blackwall::AvTraceSetArmed(armed);
}

__declspec(dllexport) void AvTraceProbeRecord(const char* api, const char* detail,
                                              uint64_t result) {
    blackwall::AvTraceRecord(api, detail, result);
}

}  // extern "C"
