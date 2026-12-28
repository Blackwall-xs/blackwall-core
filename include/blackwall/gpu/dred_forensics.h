// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Stage F49: what D3D12 DRED said about a device removal, as plain values.
//
// `ID3D12DeviceRemovedExtendedData` hands out three linked lists of pointers
// into the runtime's own state: the auto-breadcrumb nodes with the command each
// command list recorded, the page fault's virtual address with the allocations
// that were live and the ones that were freed just before the fault. A crash
// report cannot carry those pointers (they die with the process), and a test
// cannot build them without a removed device, so the shim copies them into the
// structures below and everything that reads them works on a value. The names
// the runtime stores are wide strings; they are narrowed here once.
//
// `BLACKWALL_DRED=1` arms the expensive half of the capture: the breadcrumb
// context of `ID3D12DeviceRemovedExtendedDataSettings1`, which makes the runtime
// remember the debug name of what each command was for. That costs memory and a
// little time on every submission, so it is off unless a run asks for it; the
// base auto-breadcrumb and page-fault capture `stage CORE-E3` turned on stays on.
namespace blackwall::gpu {

// One `D3D12_AUTO_BREADCRUMB_NODE1`, flattened: the names of the list and the
// queue, the commands it recorded oldest first, how far the GPU got through
// them, and the context string of each breadcrumb when the runtime captured one.
struct DredBreadcrumbNode {
    std::string command_list_name;
    std::string command_queue_name;
    // `D3D12_AUTO_BREADCRUMB_OP` values, oldest first.
    std::vector<uint32_t> command_history;
    // `*pLastBreadcrumbValue`: how many of `command_history` the GPU completed.
    // -1 when the runtime did not state it, which is what a node whose capture
    // was cut short answers.
    int32_t last_completed = -1;
    // One entry per captured breadcrumb, in the node's own breadcrumb order. An
    // empty string is a breadcrumb the runtime captured no context for, which is
    // every breadcrumb of a run without `BLACKWALL_DRED=1`.
    std::vector<std::string> contexts;
};

// One `D3D12_DRED_ALLOCATION_NODE1`: the debug name of a live allocation and the
// kind of object it is. The page-fault output names the allocations that were
// live at the fault and the ones freed just before it, which is what tells a
// use-after-free apart from an out-of-bounds write.
struct DredAllocation {
    std::string object_name;
    // `D3D12_DRED_ALLOCATION_TYPE`.
    uint32_t allocation_type = 0;
};

// Everything a removal capture holds.
struct DredForensics {
    // `ID3D12DeviceRemovedExtendedDataSettings` was present, so the capture was
    // configured at all.
    bool settings = false;
    // `ID3D12DeviceRemovedExtendedDataSettings1` was present, so the breadcrumb
    // context could be armed.
    bool settings1 = false;
    bool breadcrumb_context = false;
    // `GetPageFaultAllocationOutput` answered, so the allocation lists below are
    // the runtime's answer rather than an empty capture.
    bool page_fault_allocations = false;
    // `D3D12_DRED_DEVICE_STATE` from `ID3D12DeviceRemovedExtendedData2`: 0 when
    // the runtime did not carry that interface, so 0 is "unknown" and never a
    // claim that the device did not hang.
    uint32_t device_state = 0;
    uint64_t page_fault_va = 0;
    std::vector<DredBreadcrumbNode> breadcrumbs;
    std::vector<DredAllocation> existing_allocations;
    std::vector<DredAllocation> recently_freed_allocations;

    // Nothing was captured at all: no node, no fault, no state. A report says so
    // instead of printing an empty section.
    bool Empty() const;
    // The furthest any node got through its own commands, or -1 when no node
    // stated one.
    int32_t LastCompletedCommand() const;
    // The node the GPU stopped in: the first one that completed fewer commands
    // than it recorded. Null when every node finished, which is what a removal
    // that was not a GPU hang looks like.
    const DredBreadcrumbNode* StalledNode() const;
};

// The names of a `D3D12_AUTO_BREADCRUMB_OP`, a `D3D12_DRED_ALLOCATION_TYPE` and
// a `D3D12_DRED_DEVICE_STATE`. A value this build does not know is stated as
// "unknown (<value>)" by `FormatDredForensics`, and answered here as "unknown",
// so a newer runtime's op is printed as its number and never as a guess.
const char* DredBreadcrumbOpName(uint32_t op);
const char* DredAllocationTypeName(uint32_t allocation_type);
const char* DredDeviceStateName(uint32_t device_state);

// What `BLACKWALL_DRED` says. The string form exists so a test can state every
// answer: "1" arms the deep capture, and anything else, including no variable at
// all, leaves it off. `DredEnabled()` reads the environment once.
bool DredEnabledFromEnvironment(const char* value);
bool DredEnabled();

// Issue #766: the capture state the crash evidence record carries, beside the
// AV trace ring. The D3D12.X shim applies the DRED settings at device creation
// in its own module, so the state is published into one page every module of
// the process maps (named by the process id, the shape av_trace.cpp and
// boot_trace.cpp use) and the runner's crash writer reads it back from there.
struct DredCaptureState {
    // A device creation asked the runtime for the capture: the settings object
    // was present and auto-breadcrumbs and page fault reporting were forced on.
    bool capture_requested = false;
    bool settings = false;
    bool settings1 = false;
    bool auto_breadcrumbs = false;
    bool page_fault = false;
    bool breadcrumb_context = false;
};

// Publishes the state a device creation applied. Called at device creation,
// never on a fault path.
void PublishDredCaptureState(const DredCaptureState& state);

// The state as the crash evidence writer reads it: allocation-free, with a
// try-lock on the shared page so a fault inside the publish never blocks the
// writer. `armed` is DredEnabled(); a held lock leaves `readable` false and
// the published fields false.
struct DredCaptureStateFixed {
    bool readable = true;
    bool armed = false;
    bool capture_requested = false;
    bool settings = false;
    bool settings1 = false;
    bool auto_breadcrumbs = false;
    bool page_fault = false;
    bool breadcrumb_context = false;
};

void ReadDredCaptureStateFixed(DredCaptureStateFixed* out);

// Issue #837: the first device-removal reason the shim's removal latch saw in
// this process. The latch publishes it from every removal report (present,
// fence, submit, draw, guarded pipeline compile and the on-demand diagnostics
// read), keeping only the first non-zero HRESULT. The runner reads it at boot
// end through a fixed snapshot of the shared page every module of the process
// maps, so a lost device reaches the boot report without the opt-in debug-print
// trap.
//
// Issue #1109: the record also carries a memory and frame snapshot taken at
// that same first removal, so a removal after thousands of pipeline states can
// be separated into VRAM exhaustion, commit pressure, a hang or a driver fault.
// Every field is a byte count, a count or milliseconds; a figure the host could
// not answer is zero. The capture is allocation-free and try-locked, so a
// removal raised from a fault path never blocks on the page or allocates.
struct DeviceRemovalSnapshot {
    uint64_t tracked_gpu_bytes = 0;
    uint64_t gpu_budget_bytes = 0;
    uint64_t gpu_usage_bytes = 0;
    uint64_t peak_commit_bytes = 0;
    uint64_t rss_bytes = 0;
    uint64_t frames_presented = 0;
    uint64_t in_flight_compiles = 0;
    uint64_t ms_since_boot = 0;
    uint64_t compiles_created = 0;
    // Issue #1223: the COM cache-record counters the shim held at that same
    // first removal. They are the process-wide values the cache-description
    // stats export also answers, and every one of them is zero when the COM
    // cache-record path never ran.
    uint64_t com_created = 0;
    uint64_t com_reused = 0;
    uint64_t com_resident = 0;
    uint64_t com_swept = 0;
    uint64_t com_ceiling_refused = 0;
};

void PublishDeviceRemoval(int32_t hresult);

// Publishes the first removal together with the snapshot taken at that moment.
// A later call with the same or another reason keeps the first reason and the
// first snapshot. When the page lock is held the publish is dropped rather than
// blocking, and the record stays as it was.
void PublishDeviceRemovalWithSnapshot(int32_t hresult, const DeviceRemovalSnapshot& snapshot);

struct DeviceRemovalStateFixed {
    // False when the page lock was held at the read; the fields below are then
    // the defaults and not trustworthy.
    bool readable = true;
    bool removed = false;
    int32_t hresult = 0;
    DeviceRemovalSnapshot snapshot;
};

void ReadDeviceRemovalStateFixed(DeviceRemovalStateFixed* out);

// Clears the first removal record for a new boot. Called by the runner at boot
// start and by tests.
void ResetDeviceRemovalState();

// Issue #1207: the swapchain creation outcome and the first present attempt
// the d3d12_xs shim observed in this process. The shim publishes the outcome
// from EnsurePresentSwapChain and the first present attempt from the present
// path into one page every module of the process maps, named by the process id
// in the same shape the removal latch page uses. The first creation attempt
// wins, so a second queue cannot overwrite the outcome the run first observed,
// and the present-attempt flag only ever moves from false to true. The tokens
// are short words: "ok" for a created chain, "no-window", "no-factory" or
// "create-failed" for a refusal and "not-attempted" when nothing was tried.
enum class SwapchainCreateOutcome : int32_t {
    kNotAttempted = 0,
    kCreated = 1,
    kNoWindow = 2,
    kNoFactory = 3,
    kCreateFailed = 4,
};

const char* SwapchainCreateOutcomeToken(int32_t outcome) noexcept;

struct SwapchainOutcome {
    bool attempted = false;
    bool created = false;
    SwapchainCreateOutcome result = SwapchainCreateOutcome::kNotAttempted;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    bool present_attempted = false;
};

// Publishes the first swapchain creation outcome. A later publish keeps the
// first outcome; when the page lock is held the publish is dropped rather than
// blocking, so a present path never waits on a stalled publisher.
void PublishSwapchainOutcome(const SwapchainOutcome& outcome);

// Raises the first-present-attempt flag on the same page.
void PublishSwapchainPresentAttempt();

struct SwapchainOutcomeFixed {
    // False when the page lock was held at the read; the fields below are then
    // the defaults and not trustworthy.
    bool readable = true;
    bool attempted = false;
    bool created = false;
    int32_t result = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    bool present_attempted = false;
};

void ReadSwapchainOutcomeFixed(SwapchainOutcomeFixed* out);

// Clears the swapchain outcome record for a new boot. Called by the runner at
// boot start and by tests.
void ResetSwapchainOutcome();

// The capture as the block of text a log or a crash report carries. The block
// starts with a `DRED forensics` line, states what the settings objects allowed,
// the device state and the page fault, then every breadcrumb node with its
// command list and the command the GPU stopped on, then the page-fault
// allocations. It ends without a trailing newline.
std::string FormatDredForensics(const DredForensics& forensics);

// Issue #1109: the removal snapshot as one key=value line, every figure named
// in the record's own words, so the boot log line and the diagnose finding
// state the same values.
std::string FormatDeviceRemovalSnapshot(const DeviceRemovalSnapshot& snapshot);

// Issue #1078: structured enrichment of a device-removed crash dump beside the
// DRED breadcrumbs. The enrichment carries the removal latch's reason and the
// GPU watchdog's last finding as plain values, so the formatter is pure and a
// test can state a device without one. The structured block is key=value text;
// when the DRED capture holds anything, the full DRED forensics block follows.
struct DeviceRemovedCrashEnrichment {
    bool device_removed = false;
    uint32_t hresult = 0;
    bool watchdog_armed = false;
    std::string watchdog_finding = "none";  // "none", "nan", "inf" or "flicker"
    uint64_t watchdog_target_id = 0;
    uint64_t watchdog_frame = 0;
    uint64_t watchdog_observations = 0;
    uint64_t watchdog_nan_values = 0;
    uint64_t watchdog_inf_values = 0;
    uint64_t watchdog_flicker_findings = 0;
};

// Reads the published device-removal latch and, when the watchdog is armed, the
// process watchdog's counters. With the watchdog unarmed it allocates nothing
// and reports finding none with every watchdog counter zero.
DeviceRemovedCrashEnrichment BuildDeviceRemovedCrashEnrichment();

// Renders one device-removed crash-dump enrichment block. The first lines are
// structured key=value fields for the latch, the watchdog and the DRED summary,
// followed by FormatDredForensics when the capture is not empty. Ends without a
// trailing newline.
std::string FormatDeviceRemovedCrashDump(const DredForensics& forensics,
                                         const DeviceRemovedCrashEnrichment& enrichment);

}  // namespace blackwall::gpu
