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

// ---------------------------------------------------------------------------
// Issue #767 - the live existing-heaps probe on the guest XMem path
// ---------------------------------------------------------------------------
//
// The d3d12_xs shim registers the host D3D12 device the run created, and the
// first rung 3 guest decision probes that device once for
// D3D12_FEATURE_EXISTING_HEAPS and ID3D12Device3. The answer is cached per
// device, so every later range on the same device reads the cached outcome
// instead of asking the platform again. A null device, an unsupported feature,
// a missing interface or a refused open answers a non-Ok outcome so the caller
// leaves the current shim path unchanged.

struct XMemExistingHeapSupport {
    XMemProbeOutcome outcome = XMemProbeOutcome::Skipped;
    bool feature_supported = false;
    bool has_device3 = false;
    long feature_error = 0;
    long device3_error = 0;
};

struct XMemLiveProbeStats {
    uint64_t device_probes = 0;       // fresh feature and interface probes
    uint64_t device_cache_hits = 0;   // answers served from the per-device cache
    uint64_t devices = 0;             // cached device records
    uint64_t opens_attempted = 0;     // open calls that reached the platform
    uint64_t opens_ok = 0;            // heaps opened over a committed range
    uint64_t opens_refused = 0;       // range or platform refusals
    uint64_t opens_unsupported = 0;   // feature or interface not offered
    uint64_t heaps_owned = 0;         // heaps still held until device teardown
};

// Registers the run's D3D12 device as the process device the live probe uses.
// Passing nullptr clears it without touching cached device records.
void XMemSetProcessDevice(void* device);
// Forgets the process device when it matches and releases every live heap
// opened on that device and its cached support record.
void XMemClearProcessDevice(void* device);
void* XMemProcessDevice();

// Probes the device once and returns the cached support answer for it. A null
// device answers Skipped and is not cached.
XMemProbeOutcome XMemProbeExistingHeapSupport(void* device,
                                              XMemExistingHeapSupport* out = nullptr);

// Opens an existing heap over [address, address + size) on the device after
// the cached support probe. The range must be committed and 64 KiB aligned.
// The probe owns the returned heap until XMemClearProcessDevice or process
// exit; the caller never releases it.
XMemProbeOutcome XMemOpenLiveExistingHeap(void* device, void* address, uint64_t size,
                                          void** out_heap);

XMemLiveProbeStats XMemLiveProbeStatsSnapshot();

}  // namespace blackwall
