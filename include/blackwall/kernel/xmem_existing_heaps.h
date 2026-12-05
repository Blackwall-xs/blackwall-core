#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/core/status.h"

// N4 - probe for D3D12 heaps opened over memory the runner already owns.
//
// Runs the acceptance table from the XMem reference note: whether the adapter
// reports D3D12_FEATURE_EXISTING_HEAPS, whether a heap can be opened over a
// committed VirtualAlloc region and over a pagefile section, which placed
// resources each accepts, what the OS refuses while the heap stands, and how
// long the region takes to become ordinary memory again after the heap is
// released.
//
// Synthetic memory only: no title data is read, written or included, and no
// address from a title is used.

namespace blackwall {

enum class XMemProbeOutcome : uint32_t {
    Ok = 0,       // the mechanism worked and the note has its numbers
    Refused,      // the platform said no; `error` holds the HRESULT or Win32 error
    Unsupported,  // this OS, adapter or interface does not offer it
    Skipped,      // not attempted here; the note says why
    Failed,       // the probe itself broke before the mechanism could answer
};

const char* XMemProbeOutcomeName(XMemProbeOutcome outcome) noexcept;

struct XMemExistingHeapProbeRow {
    std::string test;
    XMemProbeOutcome outcome = XMemProbeOutcome::Skipped;
    long error = 0;             // HRESULT, or a Win32 error when from_win32_error
    bool from_win32_error = false;
    std::string note;           // numbers and what the row expected
};

struct XMemExistingHeapProbeReport {
    bool has_device = false;
    bool feature_supported = false;
    bool has_device3 = false;
    bool has_device13 = false;
    std::vector<XMemExistingHeapProbeRow> rows;

    size_t Count(XMemProbeOutcome outcome) const noexcept;
};

// `device` is an ID3D12Device* handed over as void* so d3d12.h stays out of
// this header. Pass nullptr to run only the rows that need no device.
// `large` adds the section rows above 4 GiB, which commit several GiB of
// pagefile and are off by default.
Status RunXMemExistingHeapProbe(void* device, bool large,
                                XMemExistingHeapProbeReport& out);

}  // namespace blackwall
