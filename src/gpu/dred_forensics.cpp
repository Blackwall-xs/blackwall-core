// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/dred_forensics.h"

#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <sstream>

#include "blackwall/gpu/live_frame_capture.h"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace blackwall::gpu {

namespace {

// Issue #766: the shared capture-state page. A shim is a DLL with its own copy
// of this module, so the state it applies at device creation lives in one page
// every module of the process maps, keyed by the process id. The fields are
// plain flags under one spin lock; the reader on the crash path uses a
// try-lock and never waits.
struct SharedDredState {
    volatile long lock;
    volatile long capture_requested;
    volatile long settings;
    volatile long settings1;
    volatile long auto_breadcrumbs;
    volatile long page_fault;
    volatile long breadcrumb_context;
};

#if defined(_WIN32)

SharedDredState* SharedDredStatePage() {
    static SharedDredState* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        // Fixed-buffer name, no heap use: the crash path can be the first
        // caller of this page.
        wchar_t name[64] = L"Local\\BlackwallDredState-";
        size_t at = 0;
        while (name[at] != L'\0') ++at;
        unsigned long value = static_cast<unsigned long>(GetCurrentProcessId());
        wchar_t digits[16] = {};
        size_t digit_count = 0;
        do {
            digits[digit_count++] = static_cast<wchar_t>(L'0' + value % 10ul);
            value /= 10ul;
        } while (value != 0ul);
        while (digit_count > 0 && at + 1 < sizeof(name) / sizeof(name[0])) {
            name[at++] = digits[--digit_count];
        }
        name[at] = L'\0';
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedDredState), name);
        if (mapping != nullptr) {
            void* view =
                MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedDredState));
            if (view != nullptr) {
                page = static_cast<SharedDredState*>(view);
            }
        }
    });
    static SharedDredState local{};
    return page != nullptr ? page : &local;
}

void LockShared(SharedDredState& page) {
    while (InterlockedCompareExchange(&page.lock, 1, 0) != 0) {
        YieldProcessor();
    }
}

bool TryLockShared(SharedDredState& page) {
    return InterlockedCompareExchange(&page.lock, 1, 0) == 0;
}

void UnlockShared(SharedDredState& page) { InterlockedExchange(&page.lock, 0); }

#else

SharedDredState* SharedDredStatePage() {
    static SharedDredState local{};
    return &local;
}

void LockShared(SharedDredState&) {}
bool TryLockShared(SharedDredState&) { return true; }
void UnlockShared(SharedDredState&) {}

#endif

// Issue #837: the first removal reason, in one page every module of the
// process maps (named by the process id, the same shape as the DRED capture
// state page). The first non-zero HRESULT wins, so a later failure report from
// another caller cannot overwrite the reason the run first observed.
struct SharedDeviceRemovalState {
    volatile long lock;
    volatile long removed;
    volatile long hresult;
    // Issue #1109: the memory and frame snapshot taken at the first removal.
    // Fixed-width 64-bit words under the same lock; zero means the host did
    // not answer that figure.
    volatile long long tracked_gpu_bytes;
    volatile long long gpu_budget_bytes;
    volatile long long gpu_usage_bytes;
    volatile long long peak_commit_bytes;
    volatile long long rss_bytes;
    volatile long long frames_presented;
    volatile long long in_flight_compiles;
    volatile long long ms_since_boot;
    volatile long long compiles_created;
    // Issue #1223: the COM cache-record counters at the first removal.
    volatile long long com_created;
    volatile long long com_reused;
    volatile long long com_resident;
    volatile long long com_swept;
    volatile long long com_ceiling_refused;
};

// Issue #1207: the swapchain creation outcome and first present attempt, in one
// page every module of the process maps (named by the process id, the same
// shape as the removal latch page). Fixed-width words under one try-lock; the
// result is one of the `SwapchainCreateOutcome` values.
struct SharedSwapchainOutcomeState {
    volatile long lock;
    volatile long attempted;
    volatile long created;
    volatile long result;
    volatile long width;
    volatile long height;
    volatile long format;
    volatile long present_attempted;
};

#if defined(_WIN32)

SharedSwapchainOutcomeState* SharedSwapchainOutcomePage() {
    static SharedSwapchainOutcomeState* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        wchar_t name[64] = L"Local\\BlackwallSwapchainOutcome-";
        size_t at = 0;
        while (name[at] != L'\0') ++at;
        unsigned long value = static_cast<unsigned long>(GetCurrentProcessId());
        wchar_t digits[16] = {};
        size_t digit_count = 0;
        do {
            digits[digit_count++] = static_cast<wchar_t>(L'0' + value % 10ul);
            value /= 10ul;
        } while (value != 0ul);
        while (digit_count > 0 && at + 1 < sizeof(name) / sizeof(name[0])) {
            name[at++] = digits[--digit_count];
        }
        name[at] = L'\0';
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedSwapchainOutcomeState), name);
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(SharedSwapchainOutcomeState));
            if (view != nullptr) {
                page = static_cast<SharedSwapchainOutcomeState*>(view);
            }
        }
    });
    static SharedSwapchainOutcomeState local{};
    return page != nullptr ? page : &local;
}

bool TryLockSwapchainOutcome(SharedSwapchainOutcomeState& page) {
    return InterlockedCompareExchange(&page.lock, 1, 0) == 0;
}

void UnlockSwapchainOutcome(SharedSwapchainOutcomeState& page) {
    InterlockedExchange(&page.lock, 0);
}

#else

SharedSwapchainOutcomeState* SharedSwapchainOutcomePage() {
    static SharedSwapchainOutcomeState local{};
    return &local;
}

bool TryLockSwapchainOutcome(SharedSwapchainOutcomeState&) { return true; }
void UnlockSwapchainOutcome(SharedSwapchainOutcomeState&) {}

#endif

#if defined(_WIN32)

SharedDeviceRemovalState* SharedDeviceRemovalPage() {
    static SharedDeviceRemovalState* page = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        wchar_t name[64] = L"Local\\BlackwallDeviceRemoval-";
        size_t at = 0;
        while (name[at] != L'\0') ++at;
        unsigned long value = static_cast<unsigned long>(GetCurrentProcessId());
        wchar_t digits[16] = {};
        size_t digit_count = 0;
        do {
            digits[digit_count++] = static_cast<wchar_t>(L'0' + value % 10ul);
            value /= 10ul;
        } while (value != 0ul);
        while (digit_count > 0 && at + 1 < sizeof(name) / sizeof(name[0])) {
            name[at++] = digits[--digit_count];
        }
        name[at] = L'\0';
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedDeviceRemovalState), name);
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(SharedDeviceRemovalState));
            if (view != nullptr) {
                page = static_cast<SharedDeviceRemovalState*>(view);
            }
        }
    });
    static SharedDeviceRemovalState local{};
    return page != nullptr ? page : &local;
}

void LockDeviceRemoval(SharedDeviceRemovalState& page) {
    while (InterlockedCompareExchange(&page.lock, 1, 0) != 0) {
        YieldProcessor();
    }
}

bool TryLockDeviceRemoval(SharedDeviceRemovalState& page) {
    return InterlockedCompareExchange(&page.lock, 1, 0) == 0;
}

void UnlockDeviceRemoval(SharedDeviceRemovalState& page) {
    InterlockedExchange(&page.lock, 0);
}

#else

SharedDeviceRemovalState* SharedDeviceRemovalPage() {
    static SharedDeviceRemovalState local{};
    return &local;
}

void LockDeviceRemoval(SharedDeviceRemovalState&) {}
bool TryLockDeviceRemoval(SharedDeviceRemovalState&) { return true; }
void UnlockDeviceRemoval(SharedDeviceRemovalState&) {}

#endif

std::string Hex64(uint64_t value) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "0x%016llX", static_cast<unsigned long long>(value));
    return text;
}

// A value the table does not name is printed as its number, so an op a newer
// runtime adds is still visible instead of being folded into a known one.
std::string WithValue(const char* name, uint32_t value) {
    if (name != nullptr) return name;
    char text[32] = {};
    std::snprintf(text, sizeof(text), "unknown (%u)", value);
    return text;
}

}  // namespace

const char* DredBreadcrumbOpName(uint32_t op) {
    // The `D3D12_AUTO_BREADCRUMB_OP` values the Windows SDK declares, named the
    // way this project names a command elsewhere: lower case, words hyphenated.
    switch (op) {
        case 0: return "set-marker";
        case 1: return "begin-event";
        case 2: return "end-event";
        case 3: return "draw-instanced";
        case 4: return "draw-indexed-instanced";
        case 5: return "execute-indirect";
        case 6: return "dispatch";
        case 7: return "copy-buffer-region";
        case 8: return "copy-texture-region";
        case 9: return "copy-resource";
        case 10: return "copy-tiles";
        case 11: return "resolve-subresource";
        case 12: return "clear-render-target-view";
        case 13: return "clear-unordered-access-view";
        case 14: return "clear-depth-stencil-view";
        case 15: return "resource-barrier";
        case 16: return "execute-bundle";
        case 17: return "present";
        case 18: return "resolve-query-data";
        case 19: return "begin-submission";
        case 20: return "end-submission";
        case 21: return "decode-frame";
        case 22: return "process-frames";
        case 23: return "atomic-copy-buffer-uint";
        case 24: return "atomic-copy-buffer-uint64";
        case 25: return "resolve-subresource-region";
        case 26: return "write-buffer-immediate";
        case 27: return "decode-frame1";
        case 28: return "set-protected-resource-session";
        case 29: return "decode-frame2";
        case 30: return "process-frames1";
        case 31: return "build-raytracing-acceleration-structure";
        case 32: return "emit-raytracing-acceleration-structure-postbuild-info";
        case 33: return "copy-raytracing-acceleration-structure";
        case 34: return "dispatch-rays";
        case 35: return "initialize-metacommand";
        case 36: return "execute-metacommand";
        case 37: return "estimate-motion";
        case 38: return "resolve-motion-vector-heap";
        case 39: return "set-pipeline-state1";
        case 40: return "initialize-extension-command";
        case 41: return "execute-extension-command";
        case 42: return "dispatch-mesh";
        case 43: return "encode-frame";
        case 44: return "resolve-encoder-output-metadata";
        case 45: return "barrier";
        case 46: return "begin-command-list";
        case 47: return "dispatch-graph";
        case 48: return "set-program";
        case 52: return "process-frames2";
        default: return nullptr;
    }
}

const char* DredAllocationTypeName(uint32_t allocation_type) {
    // `D3D12_DRED_ALLOCATION_TYPE`. The gaps in the numbering are values the SDK
    // does not declare either, so they answer unknown rather than being filled.
    switch (allocation_type) {
        case 19: return "command-queue";
        case 20: return "command-allocator";
        case 21: return "pipeline-state";
        case 22: return "command-list";
        case 23: return "fence";
        case 24: return "descriptor-heap";
        case 25: return "heap";
        case 27: return "query-heap";
        case 28: return "command-signature";
        case 29: return "pipeline-library";
        case 30: return "video-decoder";
        case 32: return "video-processor";
        case 34: return "resource";
        case 35: return "pass";
        case 36: return "cryptosession";
        case 37: return "cryptosession-policy";
        case 38: return "protected-resource-session";
        case 39: return "video-decoder-heap";
        case 40: return "command-pool";
        case 41: return "command-recorder";
        case 42: return "state-object";
        case 43: return "metacommand";
        case 44: return "scheduling-group";
        case 45: return "video-motion-estimator";
        case 46: return "video-motion-vector-heap";
        case 47: return "video-extension-command";
        case 48: return "video-encoder";
        case 49: return "video-encoder-heap";
        default: return nullptr;
    }
}

const char* DredDeviceStateName(uint32_t device_state) {
    switch (device_state) {
        case 0: return "unknown";
        case 3: return "hung";
        case 6: return "fault";
        case 7: return "page-fault";
        default: return nullptr;
    }
}

bool DredEnabledFromEnvironment(const char* value) {
    return value != nullptr && value[0] == '1';
}

bool DredEnabled() {
    static const bool enabled = DredEnabledFromEnvironment(std::getenv("BLACKWALL_DRED"));
    return enabled;
}

void PublishDredCaptureState(const DredCaptureState& state) {
    SharedDredState& page = *SharedDredStatePage();
    LockShared(page);
    page.capture_requested = state.capture_requested ? 1 : 0;
    page.settings = state.settings ? 1 : 0;
    page.settings1 = state.settings1 ? 1 : 0;
    page.auto_breadcrumbs = state.auto_breadcrumbs ? 1 : 0;
    page.page_fault = state.page_fault ? 1 : 0;
    page.breadcrumb_context = state.breadcrumb_context ? 1 : 0;
    UnlockShared(page);
}

void ReadDredCaptureStateFixed(DredCaptureStateFixed* out) {
    if (out == nullptr) return;
    *out = DredCaptureStateFixed{};
    out->armed = DredEnabled();
    SharedDredState& page = *SharedDredStatePage();
    if (!TryLockShared(page)) {
        // A fault inside PublishDredCaptureState holds the lock on the faulting
        // thread itself: report the section unreadable instead of waiting.
        out->readable = false;
        return;
    }
    out->capture_requested = page.capture_requested != 0;
    out->settings = page.settings != 0;
    out->settings1 = page.settings1 != 0;
    out->auto_breadcrumbs = page.auto_breadcrumbs != 0;
    out->page_fault = page.page_fault != 0;
    out->breadcrumb_context = page.breadcrumb_context != 0;
    UnlockShared(page);
}

void PublishDeviceRemoval(int32_t hresult) {
    PublishDeviceRemovalWithSnapshot(hresult, DeviceRemovalSnapshot{});
}

void PublishDeviceRemovalWithSnapshot(int32_t hresult, const DeviceRemovalSnapshot& snapshot) {
    if (hresult == 0) return;
    SharedDeviceRemovalState& page = *SharedDeviceRemovalPage();
    // Issue #1109: a try-lock, so a publish raised on a fault path never waits
    // on a lock another thread holds and never allocates.
    if (!TryLockDeviceRemoval(page)) return;
    if (page.removed == 0) {
        page.hresult = static_cast<long>(hresult);
        page.tracked_gpu_bytes = static_cast<long long>(snapshot.tracked_gpu_bytes);
        page.gpu_budget_bytes = static_cast<long long>(snapshot.gpu_budget_bytes);
        page.gpu_usage_bytes = static_cast<long long>(snapshot.gpu_usage_bytes);
        page.peak_commit_bytes = static_cast<long long>(snapshot.peak_commit_bytes);
        page.rss_bytes = static_cast<long long>(snapshot.rss_bytes);
        page.frames_presented = static_cast<long long>(snapshot.frames_presented);
        page.in_flight_compiles = static_cast<long long>(snapshot.in_flight_compiles);
        page.ms_since_boot = static_cast<long long>(snapshot.ms_since_boot);
        page.compiles_created = static_cast<long long>(snapshot.compiles_created);
        page.com_created = static_cast<long long>(snapshot.com_created);
        page.com_reused = static_cast<long long>(snapshot.com_reused);
        page.com_resident = static_cast<long long>(snapshot.com_resident);
        page.com_swept = static_cast<long long>(snapshot.com_swept);
        page.com_ceiling_refused = static_cast<long long>(snapshot.com_ceiling_refused);
        page.removed = 1;
    }
    UnlockDeviceRemoval(page);
}

void ReadDeviceRemovalStateFixed(DeviceRemovalStateFixed* out) {
    if (out == nullptr) return;
    *out = DeviceRemovalStateFixed{};
    SharedDeviceRemovalState& page = *SharedDeviceRemovalPage();
    if (!TryLockDeviceRemoval(page)) {
        out->readable = false;
        return;
    }
    out->removed = page.removed != 0;
    out->hresult = static_cast<int32_t>(page.hresult);
    out->snapshot.tracked_gpu_bytes = static_cast<uint64_t>(page.tracked_gpu_bytes);
    out->snapshot.gpu_budget_bytes = static_cast<uint64_t>(page.gpu_budget_bytes);
    out->snapshot.gpu_usage_bytes = static_cast<uint64_t>(page.gpu_usage_bytes);
    out->snapshot.peak_commit_bytes = static_cast<uint64_t>(page.peak_commit_bytes);
    out->snapshot.rss_bytes = static_cast<uint64_t>(page.rss_bytes);
    out->snapshot.frames_presented = static_cast<uint64_t>(page.frames_presented);
    out->snapshot.in_flight_compiles = static_cast<uint64_t>(page.in_flight_compiles);
    out->snapshot.ms_since_boot = static_cast<uint64_t>(page.ms_since_boot);
    out->snapshot.compiles_created = static_cast<uint64_t>(page.compiles_created);
    out->snapshot.com_created = static_cast<uint64_t>(page.com_created);
    out->snapshot.com_reused = static_cast<uint64_t>(page.com_reused);
    out->snapshot.com_resident = static_cast<uint64_t>(page.com_resident);
    out->snapshot.com_swept = static_cast<uint64_t>(page.com_swept);
    out->snapshot.com_ceiling_refused = static_cast<uint64_t>(page.com_ceiling_refused);
    UnlockDeviceRemoval(page);
}

void ResetDeviceRemovalState() {
    SharedDeviceRemovalState& page = *SharedDeviceRemovalPage();
    LockDeviceRemoval(page);
    page.removed = 0;
    page.hresult = 0;
    page.tracked_gpu_bytes = 0;
    page.gpu_budget_bytes = 0;
    page.gpu_usage_bytes = 0;
    page.peak_commit_bytes = 0;
    page.rss_bytes = 0;
    page.frames_presented = 0;
    page.in_flight_compiles = 0;
    page.ms_since_boot = 0;
    page.compiles_created = 0;
    page.com_created = 0;
    page.com_reused = 0;
    page.com_resident = 0;
    page.com_swept = 0;
    page.com_ceiling_refused = 0;
    UnlockDeviceRemoval(page);
}

const char* SwapchainCreateOutcomeToken(int32_t outcome) noexcept {
    switch (static_cast<SwapchainCreateOutcome>(outcome)) {
        case SwapchainCreateOutcome::kNotAttempted: return "not-attempted";
        case SwapchainCreateOutcome::kCreated: return "ok";
        case SwapchainCreateOutcome::kNoWindow: return "no-window";
        case SwapchainCreateOutcome::kNoFactory: return "no-factory";
        case SwapchainCreateOutcome::kCreateFailed: return "create-failed";
    }
    return "unknown";
}

void PublishSwapchainOutcome(const SwapchainOutcome& outcome) {
    SharedSwapchainOutcomeState& page = *SharedSwapchainOutcomePage();
    if (!TryLockSwapchainOutcome(page)) return;
    if (page.attempted == 0 && outcome.attempted) {
        page.attempted = 1;
        page.created = outcome.created ? 1 : 0;
        page.result = static_cast<long>(outcome.result);
        page.width = static_cast<long>(outcome.width);
        page.height = static_cast<long>(outcome.height);
        page.format = static_cast<long>(outcome.format);
    }
    if (outcome.present_attempted) page.present_attempted = 1;
    UnlockSwapchainOutcome(page);
}

void PublishSwapchainPresentAttempt() {
    SharedSwapchainOutcomeState& page = *SharedSwapchainOutcomePage();
    if (!TryLockSwapchainOutcome(page)) return;
    page.present_attempted = 1;
    UnlockSwapchainOutcome(page);
}

void ReadSwapchainOutcomeFixed(SwapchainOutcomeFixed* out) {
    if (out == nullptr) return;
    *out = SwapchainOutcomeFixed{};
    SharedSwapchainOutcomeState& page = *SharedSwapchainOutcomePage();
    if (!TryLockSwapchainOutcome(page)) {
        out->readable = false;
        return;
    }
    out->attempted = page.attempted != 0;
    out->created = page.created != 0;
    out->result = static_cast<int32_t>(page.result);
    out->width = static_cast<uint32_t>(page.width);
    out->height = static_cast<uint32_t>(page.height);
    out->format = static_cast<uint32_t>(page.format);
    out->present_attempted = page.present_attempted != 0;
    UnlockSwapchainOutcome(page);
}

void ResetSwapchainOutcome() {
    SharedSwapchainOutcomeState& page = *SharedSwapchainOutcomePage();
    if (!TryLockSwapchainOutcome(page)) return;
    page.attempted = 0;
    page.created = 0;
    page.result = 0;
    page.width = 0;
    page.height = 0;
    page.format = 0;
    page.present_attempted = 0;
    UnlockSwapchainOutcome(page);
}

std::string FormatDeviceRemovalSnapshot(const DeviceRemovalSnapshot& snapshot) {
    std::ostringstream out;
    out << "tracked_gpu_bytes=" << snapshot.tracked_gpu_bytes
        << " gpu_budget_bytes=" << snapshot.gpu_budget_bytes
        << " gpu_usage_bytes=" << snapshot.gpu_usage_bytes
        << " peak_commit_bytes=" << snapshot.peak_commit_bytes
        << " rss_bytes=" << snapshot.rss_bytes
        << " frames_presented=" << snapshot.frames_presented
        << " in_flight_compiles=" << snapshot.in_flight_compiles
        << " ms_since_boot=" << snapshot.ms_since_boot
        << " compiles_created=" << snapshot.compiles_created
        << " com_created=" << snapshot.com_created
        << " com_reused=" << snapshot.com_reused
        << " com_resident=" << snapshot.com_resident
        << " com_swept=" << snapshot.com_swept
        << " com_ceiling_refused=" << snapshot.com_ceiling_refused;
    return out.str();
}

bool DredForensics::Empty() const {
    return breadcrumbs.empty() && page_fault_va == 0 && device_state == 0 &&
           existing_allocations.empty() && recently_freed_allocations.empty();
}

int32_t DredForensics::LastCompletedCommand() const {
    int32_t last = -1;
    for (const DredBreadcrumbNode& node : breadcrumbs) {
        if (node.last_completed > last) last = node.last_completed;
    }
    return last;
}

const DredBreadcrumbNode* DredForensics::StalledNode() const {
    for (const DredBreadcrumbNode& node : breadcrumbs) {
        if (node.last_completed < 0) continue;
        if (static_cast<size_t>(node.last_completed) < node.command_history.size()) {
            return &node;
        }
    }
    return nullptr;
}

std::string FormatDredForensics(const DredForensics& forensics) {
    std::ostringstream out;
    out << "DRED forensics\n";
    out << "  settings object: " << (forensics.settings ? "present" : "not available");
    if (forensics.settings) {
        out << " (Settings1 " << (forensics.settings1 ? "present" : "absent") << ", breadcrumb "
            << "context " << (forensics.breadcrumb_context ? "on" : "off") << ")";
    } else {
        out << " (page-fault allocation lists "
            << (forensics.page_fault_allocations ? "on" : "off") << ")";
    }
    out << "\n";
    if (forensics.Empty()) {
        out << "  nothing was captured\n";
        std::string text = out.str();
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        return text;
    }
    out << "  device state: " << WithValue(DredDeviceStateName(forensics.device_state),
                                           forensics.device_state)
        << "\n";
    const int32_t last_completed = forensics.LastCompletedCommand();
    if (last_completed >= 0) {
        out << "  last completed command: " << last_completed << "\n";
    } else {
        out << "  last completed command: not reported\n";
    }
    out << "  auto-breadcrumb nodes: " << forensics.breadcrumbs.size() << "\n";
    for (size_t n = 0; n < forensics.breadcrumbs.size(); ++n) {
        const DredBreadcrumbNode& node = forensics.breadcrumbs[n];
        out << "    node " << n << " list \"" << node.command_list_name << "\" queue \""
            << node.command_queue_name << "\": " << node.command_history.size()
            << " command(s), ";
        if (node.last_completed < 0) {
            out << "no completion reported\n";
        } else {
            out << "last completed " << node.last_completed << "\n";
        }
        for (size_t i = 0; i < node.command_history.size(); ++i) {
            const uint32_t op = node.command_history[i];
            out << "      [" << i << "] " << WithValue(DredBreadcrumbOpName(op), op);
            if (node.last_completed >= 0 && static_cast<int32_t>(i) == node.last_completed) {
                out << "  <- last completed";
            }
            if (i < node.contexts.size() && !node.contexts[i].empty()) {
                out << "  (" << node.contexts[i] << ")";
            }
            out << "\n";
        }
    }
    if (forensics.page_fault_va != 0) {
        out << "  page fault: virtual address " << Hex64(forensics.page_fault_va) << "\n";
    } else {
        out << "  page fault: none reported\n";
    }
    const auto print_allocations = [&out](const char* label,
                                          const std::vector<DredAllocation>& allocations) {
        out << "    " << label << " (" << allocations.size() << "):\n";
        for (const DredAllocation& allocation : allocations) {
            out << "      \"" << allocation.object_name << "\" "
                << WithValue(DredAllocationTypeName(allocation.allocation_type),
                             allocation.allocation_type)
                << "\n";
        }
    };
    if (forensics.page_fault_allocations) {
        print_allocations("live allocations", forensics.existing_allocations);
        print_allocations("recently freed allocations", forensics.recently_freed_allocations);
    } else {
        out << "  page-fault allocations: not reported\n";
    }
    std::string text = out.str();
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return text;
}

DeviceRemovedCrashEnrichment BuildDeviceRemovedCrashEnrichment() {
    DeviceRemovedCrashEnrichment enrichment;
    DeviceRemovalStateFixed removal;
    ReadDeviceRemovalStateFixed(&removal);
    if (removal.readable) {
        enrichment.device_removed = removal.removed;
        enrichment.hresult = static_cast<uint32_t>(removal.hresult);
    }
    enrichment.watchdog_armed = capture::GpuWatchdogArmed();
    if (enrichment.watchdog_armed) {
        const capture::GpuWatchdogStats stats = capture::GpuWatchdog::Process().Stats();
        enrichment.watchdog_finding = capture::GpuWatchdogFindingName(stats.last_finding);
        enrichment.watchdog_target_id = stats.last_target;
        enrichment.watchdog_frame = stats.last_frame;
        enrichment.watchdog_observations = stats.observations;
        enrichment.watchdog_nan_values = stats.nan_values;
        enrichment.watchdog_inf_values = stats.inf_values;
        enrichment.watchdog_flicker_findings = stats.flicker_findings;
    }
    return enrichment;
}

std::string FormatDeviceRemovedCrashDump(const DredForensics& forensics,
                                         const DeviceRemovedCrashEnrichment& enrichment) {
    std::ostringstream out;
    char hex[32] = {};
    out << "device-removed crash enrichment\n";
    out << "  device_removed=" << (enrichment.device_removed ? 1 : 0) << " hresult=";
    std::snprintf(hex, sizeof(hex), "0x%08X", static_cast<unsigned>(enrichment.hresult));
    out << hex << "\n";
    out << "  watchdog_armed=" << (enrichment.watchdog_armed ? 1 : 0)
        << " watchdog_finding=" << enrichment.watchdog_finding
        << " watchdog_target=" << Hex64(enrichment.watchdog_target_id)
        << " watchdog_frame=" << enrichment.watchdog_frame
        << " watchdog_observations=" << enrichment.watchdog_observations
        << " watchdog_nan_values=" << enrichment.watchdog_nan_values
        << " watchdog_inf_values=" << enrichment.watchdog_inf_values
        << " watchdog_flicker_findings=" << enrichment.watchdog_flicker_findings << "\n";
    const DredBreadcrumbNode* stalled = forensics.StalledNode();
    int64_t stalled_node = -1;
    if (stalled != nullptr) {
        stalled_node = static_cast<int64_t>(stalled - forensics.breadcrumbs.data());
    }
    uint32_t stalled_op = 0;
    if (stalled != nullptr && stalled->last_completed >= 0 &&
        static_cast<size_t>(stalled->last_completed) < stalled->command_history.size()) {
        stalled_op = stalled->command_history[static_cast<size_t>(stalled->last_completed)];
    }
    const std::string stalled_op_name =
        stalled != nullptr ? WithValue(DredBreadcrumbOpName(stalled_op), stalled_op)
                           : std::string("none");
    out << "  dred_breadcrumbs=" << forensics.breadcrumbs.size()
        << " dred_stalled_node=" << stalled_node << " dred_stalled_op=" << stalled_op_name
        << " dred_last_completed=" << forensics.LastCompletedCommand()
        << " dred_device_state=" << WithValue(DredDeviceStateName(forensics.device_state),
                                               forensics.device_state)
        << " dred_page_fault_va=" << Hex64(forensics.page_fault_va) << "\n";
    if (!forensics.Empty()) {
        out << FormatDredForensics(forensics) << "\n";
    }
    std::string text = out.str();
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return text;
}

}  // namespace blackwall::gpu
