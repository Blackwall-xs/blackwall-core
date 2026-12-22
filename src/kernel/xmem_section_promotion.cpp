// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/kernel/xmem_section_promotion.h"
#include "blackwall/loader/console_insn.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace blackwall {

namespace {

// The switch, read once. On by default: the promotion only runs where the
// rung-3 heap path already asked for a heap over the page store, so a run
// that never set `BLACKWALL_XMEM_OPEN_HEAP` sees nothing.
bool EnvFlagOnByDefault(const char* name) {
#if defined(_WIN32)
    char buffer[16] = {};
    const DWORD read = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    if (read == 0 || read >= sizeof(buffer)) {
        return true;
    }
    return !(buffer[0] == '0' && buffer[1] == '\0');
#else
    const char* value = std::getenv(name);
    if (!value || !*value) {
        return true;
    }
    return !(value[0] == '0' && value[1] == '\0');
#endif
}

}  // namespace

bool XMemSectionPromotionEnabled() {
    static const bool enabled = EnvFlagOnByDefault("BLACKWALL_XMEM_PROMOTION");
    return enabled;
}

XMemPromotionPlan PlanXMemSectionPromotion(const XMemPromotionRequest& request) {
    XMemPromotionPlan plan;
    if (request.pages.empty()) {
        plan.reason = "a promotion needs at least one page";
        return plan;
    }
    uint64_t expected_va = 0;
    uint32_t aliases = 0;
    // Every address the request names, so no page or alias is asked for twice:
    // a double-named address would be swapped twice and its aliasing broken.
    std::unordered_set<uint64_t> seen_vas;
    for (size_t i = 0; i < request.pages.size(); ++i) {
        const XMemPromotionPage& page = request.pages[i];
        if (page.va % kXMemPageBytes != 0) {
            plan.reason = "a promotion page is not 64 KiB aligned";
            return plan;
        }
        if (page.pfn == kXMemInvalidPfn) {
            plan.reason = "a promotion page has no frame behind it";
            return plan;
        }
        if (i == 0) {
            expected_va = page.va;
        } else if (page.va != expected_va) {
            plan.reason = "the promotion pages are not a contiguous run";
            return plan;
        }
        expected_va += kXMemPageBytes;
        if (!seen_vas.insert(page.va).second) {
            plan.reason = "a promotion page names an address the request already holds";
            return plan;
        }
        for (const uint64_t alias : page.alias_vas) {
            if (alias % kXMemPageBytes != 0) {
                plan.reason = "a promotion alias is not 64 KiB aligned";
                return plan;
            }
            if (alias == page.va) {
                plan.reason = "a promotion alias names the page's own address";
                return plan;
            }
            if (!seen_vas.insert(alias).second) {
                plan.reason = "a promotion alias names an address the request already holds";
                return plan;
            }
            ++aliases;
        }
    }
    const uint64_t bytes = static_cast<uint64_t>(request.pages.size()) * kXMemPageBytes;
    if (bytes > kXMemExistingHeapCeilingBytes) {
        plan.reason = "the span is past the existing-heap ceiling";
        return plan;
    }
    plan.ok = true;
    plan.section_bytes = bytes;
    plan.page_count = static_cast<uint32_t>(request.pages.size());
    plan.alias_count = aliases;
    return plan;
}

#if defined(_WIN32)

namespace {

#ifndef MEM_RESERVE_PLACEHOLDER
constexpr DWORD MEM_RESERVE_PLACEHOLDER = 0x00040000;
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
constexpr DWORD MEM_REPLACE_PLACEHOLDER = 0x00004000;
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
constexpr DWORD MEM_PRESERVE_PLACEHOLDER = 0x00000002;
#endif

using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, PVOID, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);
using CreateFileMapping2Fn = HANDLE(WINAPI*)(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, ULONG, ULONG,
                                             UINT64, PCWSTR, PMEM_EXTENDED_PARAMETER, ULONG);

struct PromotionApi {
    MapViewOfFile3Fn map_view3 = nullptr;
    UnmapViewOfFile2Fn unmap_view2 = nullptr;
    CreateFileMapping2Fn create_mapping2 = nullptr;

    bool ok() const noexcept { return map_view3 && unmap_view2; }

    PromotionApi() {
        HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        HMODULE base = kernelbase ? kernelbase : kernel32;
        map_view3 = reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(base, "MapViewOfFile3"));
        unmap_view2 = reinterpret_cast<UnmapViewOfFile2Fn>(GetProcAddress(base, "UnmapViewOfFile2"));
        create_mapping2 =
            reinterpret_cast<CreateFileMapping2Fn>(GetProcAddress(base, "CreateFileMapping2"));
    }
};

const PromotionApi& Api() {
    static const PromotionApi api;
    return api;
}

// Issue #1014: every module keeps its own promoter object, so the telemetry
// counters and the promoted span table live in one named process-scoped
// mapping keyed by the process id. The lock in the page is the only lock
// across modules.
constexpr uint32_t kSharedPromoterMaxSpans = 256;

struct SharedPromoterSpan {
    uint64_t span_base = 0;
    uint64_t section = 0;
    uint32_t occupied = 0;
    uint32_t reserved = 0;
};

struct SharedPromoterBlock {
    volatile LONG lock;
    SharedPromoterSpan spans[kSharedPromoterMaxSpans];
    volatile LONG64 promotions;
    volatile LONG64 promotion_failures;
    volatile LONG64 releases;
    volatile LONG64 promoted_bytes;
    volatile LONG64 stalled_writes;
};

SharedPromoterBlock* SharedPromoterBlockForProcess() {
    static SharedPromoterBlock* block = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const std::wstring name = std::wstring(L"Local\\BlackwallXMemSectionPromoter-") +
                                  std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                            sizeof(SharedPromoterBlock), name.c_str());
        if (mapping != nullptr) {
            void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(SharedPromoterBlock));
            if (view != nullptr) {
                block = static_cast<SharedPromoterBlock*>(view);
            }
        }
    });
    static SharedPromoterBlock local{};
    return block != nullptr ? block : &local;
}

void LockSharedPromoter(SharedPromoterBlock& block) {
    while (InterlockedCompareExchange(&block.lock, 1, 0) != 0) {
        YieldProcessor();
    }
}

void UnlockSharedPromoter(SharedPromoterBlock& block) { InterlockedExchange(&block.lock, 0); }

void AddPromoterCounter(volatile LONG64* field, uint64_t delta) {
    InterlockedExchangeAdd64(field, static_cast<LONG64>(delta));
}

uint64_t LoadPromoterCounter(volatile LONG64* field) {
    return static_cast<uint64_t>(InterlockedCompareExchange64(field, 0, 0));
}

void AddPromoterPromotion(uint64_t bytes) {
    SharedPromoterBlock& block = *SharedPromoterBlockForProcess();
    AddPromoterCounter(&block.promotions, 1);
    AddPromoterCounter(&block.promoted_bytes, bytes);
}

void AddPromoterFailure() {
    AddPromoterCounter(&SharedPromoterBlockForProcess()->promotion_failures, 1);
}

void AddPromoterRelease() {
    AddPromoterCounter(&SharedPromoterBlockForProcess()->releases, 1);
}

void AddPromoterStalledWrite() {
    AddPromoterCounter(&SharedPromoterBlockForProcess()->stalled_writes, 1);
}

void SharedPromoterAddSpan(uint64_t span_base, uint64_t section) {
    SharedPromoterBlock& block = *SharedPromoterBlockForProcess();
    LockSharedPromoter(block);
    SharedPromoterSpan* slot = nullptr;
    for (uint32_t i = 0; i < kSharedPromoterMaxSpans; ++i) {
        if (block.spans[i].occupied != 0 && block.spans[i].span_base == span_base) {
            slot = &block.spans[i];
            break;
        }
    }
    if (slot == nullptr) {
        for (uint32_t i = 0; i < kSharedPromoterMaxSpans; ++i) {
            if (block.spans[i].occupied == 0) {
                slot = &block.spans[i];
                break;
            }
        }
    }
    if (slot != nullptr) {
        slot->span_base = span_base;
        slot->section = section;
        slot->occupied = 1;
        slot->reserved = 0;
    }
    UnlockSharedPromoter(block);
}

void SharedPromoterRemoveSpan(uint64_t span_base) {
    SharedPromoterBlock& block = *SharedPromoterBlockForProcess();
    LockSharedPromoter(block);
    for (uint32_t i = 0; i < kSharedPromoterMaxSpans; ++i) {
        if (block.spans[i].occupied != 0 && block.spans[i].span_base == span_base) {
            block.spans[i] = SharedPromoterSpan{};
            break;
        }
    }
    UnlockSharedPromoter(block);
}

bool SharedPromoterHasSpan(uint64_t span_base) {
    SharedPromoterBlock& block = *SharedPromoterBlockForProcess();
    LockSharedPromoter(block);
    bool found = false;
    for (uint32_t i = 0; i < kSharedPromoterMaxSpans; ++i) {
        if (block.spans[i].occupied != 0 && block.spans[i].span_base == span_base) {
            found = true;
            break;
        }
    }
    UnlockSharedPromoter(block);
    return found;
}

bool SharedPromoterTakeSpan(uint64_t span_base, uint64_t* out_section) {
    SharedPromoterBlock& block = *SharedPromoterBlockForProcess();
    LockSharedPromoter(block);
    bool found = false;
    uint64_t section = 0;
    for (uint32_t i = 0; i < kSharedPromoterMaxSpans; ++i) {
        if (block.spans[i].occupied != 0 && block.spans[i].span_base == span_base) {
            section = block.spans[i].section;
            block.spans[i] = SharedPromoterSpan{};
            found = true;
            break;
        }
    }
    UnlockSharedPromoter(block);
    if (out_section != nullptr) {
        *out_section = section;
    }
    return found;
}

void ReadPromoterSharedStats(XMemPromotionStats* out) {
    SharedPromoterBlock& block = *SharedPromoterBlockForProcess();
    out->promotions = LoadPromoterCounter(&block.promotions);
    out->promotion_failures = LoadPromoterCounter(&block.promotion_failures);
    out->releases = LoadPromoterCounter(&block.releases);
    out->promoted_bytes = LoadPromoterCounter(&block.promoted_bytes);
    out->stalled_writes = LoadPromoterCounter(&block.stalled_writes);
}

// The protection granularity the OS pages out at. A console frame is sixteen
// of these, and the stall protects and releases at this granularity.
constexpr SIZE_T kStallPageBytes = 4096;

uintptr_t StallPageOf(uintptr_t address) {
    return address & ~(static_cast<uintptr_t>(kStallPageBytes) - 1);
}

// One promotion in flight: the VAs it holds read-only and, per span page,
// whether the copy is done and the views are swapped. A writer that faults on
// a page whose flag is still clear spins until it is set, so it never writes
// a byte the copy could miss or tear.
struct PromotionSession {
    uint64_t span_base = 0;
    // Every VA the promotion holds read-only, primary views and aliases, with
    // the span page each one shows.
    std::vector<uint64_t> vas;
    std::vector<uint32_t> page_of_va;
    std::vector<std::unique_ptr<std::atomic<uint32_t>>> page_done;
};

std::mutex& SessionMutex() {
    static std::mutex mutex;
    return mutex;
}

std::vector<std::shared_ptr<PromotionSession>>& Sessions() {
    static std::vector<std::shared_ptr<PromotionSession>> sessions;
    return sessions;
}

std::atomic<bool>& HandlerInstalled() {
    static std::atomic<bool> installed{false};
    return installed;
}

// The stall handler. Only a write fault (ExceptionInformation[0] == 1) on an
// address one of the live sessions holds read-only is the promotion's
// business; every other fault passes on untouched. A writer on a page whose
// copy is not done yet waits for it - one bounded 64 KiB copy - and proceeds
// once the page is writable again. The handler answers CONTINUE_EXECUTION
// itself, so the write is never dropped, and it records nothing on its own:
// from the swap on, the page the writer touches is the section's own page.
LONG CALLBACK PromotionStallHandler(PEXCEPTION_POINTERS info) {
    if (!info || !info->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    EXCEPTION_RECORD* record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (record->ExceptionInformation[0] != 1) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const uintptr_t address = static_cast<uintptr_t>(record->ExceptionInformation[1]);
    // The session is held by shared_ptr: the lookup copies the pointer under
    // the mutex, so a promotion that ends while a writer it stalled is still
    // spinning cannot free the record under the handler.
    std::shared_ptr<PromotionSession> held;
    uint32_t page = 0;
    {
        std::lock_guard<std::mutex> lock(SessionMutex());
        const std::vector<std::shared_ptr<PromotionSession>>& sessions = Sessions();
        for (const std::shared_ptr<PromotionSession>& candidate : sessions) {
            const uint64_t end =
                candidate->span_base +
                static_cast<uint64_t>(candidate->page_done.size()) * kXMemPageBytes;
            if (address >= candidate->span_base && address < end) {
                held = candidate;
                page = static_cast<uint32_t>((address - candidate->span_base) / kXMemPageBytes);
                break;
            }
        }
        if (!held) {
            // An alias can sit anywhere in the address space, so the address
            // is looked up in the sessions' own VA lists as well.
            for (const std::shared_ptr<PromotionSession>& candidate : sessions) {
                for (size_t i = 0; i < candidate->vas.size(); ++i) {
                    const uintptr_t page_base =
                        StallPageOf(static_cast<uintptr_t>(candidate->vas[i]));
                    if (address >= page_base && address < page_base + kStallPageBytes) {
                        held = candidate;
                        page = candidate->page_of_va[i];
                        break;
                    }
                }
                if (held) {
                    break;
                }
            }
        }
    }
    if (!held) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    PromotionSession* session = held.get();
    AddPromoterStalledWrite();
    // The promoting thread always sets the flag - on the success path after
    // the swap, on a failure after the rollback - so this wait is bounded by
    // one 64 KiB copy, not by anything the writer does.
    while (session->page_done[page]->load(std::memory_order_acquire) == 0) {
        YieldProcessor();
    }
    DWORD previous = 0;
    VirtualProtect(reinterpret_cast<void*>(StallPageOf(address)), kStallPageBytes, PAGE_READWRITE,
                   &previous);
    blackwall::console_insn::InvalidatePermissionCache();
    return EXCEPTION_CONTINUE_EXECUTION;
}

bool EnsureStallHandler() {
    // Installed once, under once: two promotions starting together must not
    // register the handler twice.
    static std::once_flag once;
    std::call_once(once, []() {
        HandlerInstalled().store(AddVectoredExceptionHandler(1, PromotionStallHandler) != nullptr,
                                 std::memory_order_release);
    });
    return HandlerInstalled().load(std::memory_order_acquire);
}

HANDLE CreateSection(UINT64 bytes) {
    const PromotionApi& api = Api();
    if (api.create_mapping2) {
        // The access the host's own open asks for: the same section created
        // with only map rights is refused by `OpenExistingHeapFromFileMapping`
        // with E_INVALIDARG, measured against this host's runtime.
        HANDLE section = api.create_mapping2(INVALID_HANDLE_VALUE, nullptr, FILE_MAP_ALL_ACCESS,
                                             PAGE_READWRITE, SEC_COMMIT, bytes, nullptr, nullptr,
                                             0);
        if (section) {
            return section;
        }
    }
    // The same section through the older call: a pagefile-backed SEC_COMMIT
    // mapping of the requested size, which is what the host opens a heap over.
    return CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                              static_cast<DWORD>(bytes >> 32),
                              static_cast<DWORD>(bytes & 0xFFFFFFFFu), nullptr);
}

// One span page: the primary VA, the frame behind it and the aliases that
// show the same frame.
struct SwapPage {
    uint64_t va = 0;
    XMemPfn pfn = kXMemInvalidPfn;
    std::vector<uint64_t> aliases;
};

bool CopyPageIntoSection(HANDLE section, uint32_t index, const SwapPage& page) {
    const UINT64 offset = static_cast<UINT64>(index) * kXMemPageBytes;
    void* view = MapViewOfFile(section, FILE_MAP_WRITE, static_cast<DWORD>(offset >> 32),
                               static_cast<DWORD>(offset & 0xFFFFFFFFu), kXMemPageBytes);
    if (!view) {
        return false;
    }
    std::memcpy(view, reinterpret_cast<const void*>(page.va), kXMemPageBytes);
    UnmapViewOfFile(view);
    return true;
}

// Swaps one address's view from whatever backs it now to the promoted
// section's view at `offset`. The placeholder is preserved, so the later
// teardown unmaps exactly as it would have without the promotion.
bool SwapViewToSection(HANDLE section, uint64_t va, UINT64 offset) {
    const PromotionApi& api = Api();
    if (!api.unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(va),
                         MEM_PRESERVE_PLACEHOLDER)) {
        return false;
    }
    void* mapped =
        api.map_view3(section, GetCurrentProcess(), reinterpret_cast<void*>(va), offset,
                      kXMemPageBytes, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
    return mapped == reinterpret_cast<void*>(va);
}

bool SwapPageViews(HANDLE section, uint32_t index, const SwapPage& page) {
    const UINT64 offset = static_cast<UINT64>(index) * kXMemPageBytes;
    if (!SwapViewToSection(section, page.va, offset)) {
        return false;
    }
    for (const uint64_t alias : page.aliases) {
        if (!SwapViewToSection(section, alias, offset)) {
            return false;
        }
    }
    // The protection the stall set is on the old view; the new view is mapped
    // writable, and the protection is put back to match it before the page is
    // released to its writers.
    DWORD previous = 0;
    VirtualProtect(reinterpret_cast<void*>(page.va), kXMemPageBytes, PAGE_READWRITE, &previous);
    for (const uint64_t alias : page.aliases) {
        VirtualProtect(reinterpret_cast<void*>(alias), kXMemPageBytes, PAGE_READWRITE, &previous);
    }
    blackwall::console_insn::InvalidatePermissionCache();
    return true;
}

// Protects every 4 KiB page of every VA a promotion holds read-only. Done
// before the copy, so a write that lands after this point is either inside a
// page whose copy has not run yet (the writer stalls) or lands after the
// swap (it lands in the section itself).
bool ProtectSpan(const std::vector<uint64_t>& vas) {
    for (const uint64_t va : vas) {
        for (uintptr_t page = va; page < va + kXMemPageBytes; page += kStallPageBytes) {
            DWORD previous = 0;
            if (!VirtualProtect(reinterpret_cast<void*>(page), kStallPageBytes, PAGE_READONLY,
                                &previous)) {
                return false;
            }
        }
    }
    blackwall::console_insn::InvalidatePermissionCache();
    return true;
}

void RestoreSpanProtection(const std::vector<uint64_t>& vas) {
    DWORD previous = 0;
    for (const uint64_t va : vas) {
        for (uintptr_t page = va; page < va + kXMemPageBytes; page += kStallPageBytes) {
            VirtualProtect(reinterpret_cast<void*>(page), kStallPageBytes, PAGE_READWRITE,
                           &previous);
        }
    }
    blackwall::console_insn::InvalidatePermissionCache();
}

// Returns one page from the section to the page store: the section's current
// bytes are read first (they carry every write that landed while the page was
// promoted), then the views at the primary address and at every alias are
// mapped back to the store's frame and the bytes are written into it. A remap
// the store refuses falls back to the section's own view at the same offset,
// so the address keeps showing coherent bytes whatever happened, and the
// copy-back only runs where a mapping is known to stand.
void RestorePageFromSection(HANDLE section, UINT64 offset, const SwapPage& page,
                            const XMemPromotionHost& host) {
    uint8_t current[kXMemPageBytes] = {};
    bool read = false;
    void* view = MapViewOfFile(section, FILE_MAP_READ, static_cast<DWORD>(offset >> 32),
                               static_cast<DWORD>(offset & 0xFFFFFFFFu), kXMemPageBytes);
    if (view) {
        std::memcpy(current, view, kXMemPageBytes);
        UnmapViewOfFile(view);
        read = true;
    }
    const auto restore_one = [&](uint64_t va) {
        Api().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(va),
                          MEM_PRESERVE_PLACEHOLDER);
        bool mapped = false;
        if (host.remap_identity) {
            mapped = host.remap_identity(page.pfn, reinterpret_cast<void*>(va)).ok();
        }
        if (!mapped) {
            // The store would not take the page back; the section's own view
            // at this page's offset keeps the address meaningful instead.
            mapped = SwapViewToSection(section, va, offset);
        }
        if (mapped && read) {
            std::memcpy(reinterpret_cast<void*>(va), current, kXMemPageBytes);
        }
    };
    restore_one(page.va);
    for (const uint64_t alias : page.aliases) {
        restore_one(alias);
    }
}

// Puts a session on the handler's list, or takes it off again. The flag reads
// as the state being set: `present` true publishes, false unpublishes.
void SetSessionPublished(const std::shared_ptr<PromotionSession>& session, bool present) {
    std::lock_guard<std::mutex> lock(SessionMutex());
    std::vector<std::shared_ptr<PromotionSession>>& sessions = Sessions();
    if (present) {
        sessions.push_back(session);
    } else {
        sessions.erase(std::remove_if(sessions.begin(), sessions.end(),
                                      [&session](const std::shared_ptr<PromotionSession>& kept) {
                                          return kept.get() == session.get();
                                      }),
                       sessions.end());
    }
}

}  // namespace

struct XMemSectionPromoter::Impl {
    std::mutex mutex;

    struct RecordPage {
        uint64_t va = 0;
        XMemPfn pfn = kXMemInvalidPfn;
        std::vector<uint64_t> aliases;
    };
    struct Record {
        void* section = nullptr;
        uint64_t bytes = 0;
        std::vector<RecordPage> pages;
    };
    std::unordered_map<uint64_t, Record> promoted;

    XMemPromotionStats stats;
};

XMemSectionPromoter& XMemSectionPromoter::Instance() {
    static XMemSectionPromoter promoter;
    return promoter;
}

XMemSectionPromoter::Impl& XMemSectionPromoter::impl() {  // static
    static Impl impl;
    return impl;
}

Status XMemSectionPromoter::Promote(const XMemPromotionRequest& request,
                                    const XMemPromotionHost& host, void** out_section) {
    if (out_section) {
        *out_section = nullptr;
    }
    Impl& impl = this->impl();
    const XMemPromotionPlan plan = PlanXMemSectionPromotion(request);
    if (!plan.ok) {
        std::lock_guard<std::mutex> lock(impl.mutex);
        AddPromoterFailure();
        return Status::Error(StatusCode::InvalidArgument, plan.reason);
    }
    if (!Api().ok()) {
        std::lock_guard<std::mutex> lock(impl.mutex);
        AddPromoterFailure();
        return Status::Error(StatusCode::NotImplemented,
                             "The placeholder APIs this promotion swaps views with are missing");
    }

    // The swap plan, one entry per span page with its aliases carried along.
    std::vector<SwapPage> pages(request.pages.size());
    std::vector<uint64_t> vas;
    std::vector<uint32_t> page_of_va;
    for (size_t i = 0; i < request.pages.size(); ++i) {
        pages[i].va = request.pages[i].va;
        pages[i].pfn = request.pages[i].pfn;
        pages[i].aliases = request.pages[i].alias_vas;
        vas.push_back(request.pages[i].va);
        page_of_va.push_back(static_cast<uint32_t>(i));
        for (const uint64_t alias : request.pages[i].alias_vas) {
            vas.push_back(alias);
            page_of_va.push_back(static_cast<uint32_t>(i));
        }
    }

    if (!EnsureStallHandler()) {
        std::lock_guard<std::mutex> lock(impl.mutex);
        AddPromoterFailure();
        return Status::Error(StatusCode::DeviceError,
                             "The promotion stall handler could not be installed");
    }

    HANDLE section = CreateSection(plan.section_bytes);
    if (!section) {
        std::lock_guard<std::mutex> lock(impl.mutex);
        AddPromoterFailure();
        return Status::Error(StatusCode::OutOfMemory, "The promotion section could not be made");
    }

    // The session is a shared record: the stall handler holds it by pointer
    // copy under the mutex, so it outlives whichever call published it.
    auto session = std::make_shared<PromotionSession>();
    session->span_base = request.pages.front().va;
    session->vas = vas;
    session->page_of_va = page_of_va;
    session->page_done.resize(pages.size());
    for (auto& flag : session->page_done) {
        flag = std::make_unique<std::atomic<uint32_t>>(0);
    }

    // Published before any page is protected: a write can only fault once its
    // page is read-only, and from that moment the handler knows the session
    // and holds the writer until that page's copy and swap are done. A fault
    // before that moment cannot happen, because the page is still writable.
    SetSessionPublished(session, true);

    if (!ProtectSpan(vas)) {
        // Nothing has been copied or swapped yet. The pages go back to
        // writable first, so no writer can fault on them; the flags are set
        // for any writer the protection already held; and only then does the
        // session leave the handler's list.
        RestoreSpanProtection(vas);
        for (auto& flag : session->page_done) {
            flag->store(1, std::memory_order_release);
        }
        SetSessionPublished(session, false);
        CloseHandle(section);
        std::lock_guard<std::mutex> lock(impl.mutex);
        AddPromoterFailure();
        return Status::Error(StatusCode::DeviceError,
                             "A page of the span could not be protected for the copy");
    }

    uint32_t progressed = 0;
    bool failed = false;
    std::string failure_reason;
    for (uint32_t i = 0; i < pages.size(); ++i) {
        if (!CopyPageIntoSection(section, i, pages[i])) {
            failed = true;
            failure_reason = "A page's bytes could not be copied into the section";
            break;
        }
        if (!SwapPageViews(section, i, pages[i])) {
            failed = true;
            failure_reason = "A page's views could not be swapped to the section";
            break;
        }
        session->page_done[i]->store(1, std::memory_order_release);
        progressed = i + 1;
    }

    if (failed) {
        // Every page the promotion touched - the ones fully swapped and the
        // one that failed, whose primary view may already be unmapped - is
        // given back to the page store with the bytes it now holds: the
        // writes that landed while the page was promoted are in the section,
        // so each page's current bytes are copied out of the section and
        // into the store page as part of the restore. A remap the store
        // refuses falls back to the section's own view, so the address keeps
        // showing coherent bytes whatever happened.
        for (uint32_t i = 0; i <= progressed && i < pages.size(); ++i) {
            RestorePageFromSection(section, static_cast<UINT64>(i) * kXMemPageBytes, pages[i],
                                   host);
        }
        // The span goes back to writable before the writers are woken, so a
        // woken writer re-executes its write on a writable page, and the
        // session leaves the handler's list last, so no fault in between is
        // mistaken for something else.
        RestoreSpanProtection(vas);
        for (auto& flag : session->page_done) {
            flag->store(1, std::memory_order_release);
        }
        SetSessionPublished(session, false);
        CloseHandle(section);
        std::lock_guard<std::mutex> lock(impl.mutex);
        AddPromoterFailure();
        return Status::Error(StatusCode::DeviceError, failure_reason);
    }

    RestoreSpanProtection(vas);
    SetSessionPublished(session, false);

    if (out_section) {
        *out_section = section;
    }
    Impl::Record record;
    record.section = section;
    record.bytes = plan.section_bytes;
    record.pages.resize(pages.size());
    for (size_t i = 0; i < pages.size(); ++i) {
        record.pages[i].va = pages[i].va;
        record.pages[i].pfn = pages[i].pfn;
        record.pages[i].aliases = pages[i].aliases;
    }
    std::lock_guard<std::mutex> lock(impl.mutex);
    const uint64_t span_base = request.pages.front().va;
    impl.promoted[span_base] = std::move(record);
    SharedPromoterAddSpan(span_base, reinterpret_cast<uint64_t>(section));
    AddPromoterPromotion(plan.section_bytes);
    return Status::Ok();
}

Status XMemSectionPromoter::Release(uint64_t span_base) {
    Impl& impl = this->impl();
    std::lock_guard<std::mutex> lock(impl.mutex);
    auto it = impl.promoted.find(span_base);
    if (it == impl.promoted.end()) {
        uint64_t shared_section = 0;
        if (SharedPromoterTakeSpan(span_base, &shared_section)) {
            if (shared_section != 0) {
                CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared_section)));
            }
            AddPromoterRelease();
            return Status::Ok();
        }
        return Status::Error(StatusCode::NotFound, "The span is not promoted");
    }
    if (it->second.section) {
        CloseHandle(static_cast<HANDLE>(it->second.section));
    }
    impl.promoted.erase(it);
    SharedPromoterRemoveSpan(span_base);
    AddPromoterRelease();
    return Status::Ok();
}

Status XMemSectionPromoter::Unpromote(uint64_t span_base, const XMemPromotionHost& host) {
    Impl& impl = this->impl();
    Impl::Record record;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        auto it = impl.promoted.find(span_base);
        if (it == impl.promoted.end()) {
            return Status::Error(StatusCode::NotFound, "The span is not promoted");
        }
        record = std::move(it->second);
        impl.promoted.erase(it);
        SharedPromoterRemoveSpan(span_base);
        AddPromoterRelease();
    }
    HANDLE section = static_cast<HANDLE>(record.section);
    if (!section) {
        return Status::Error(StatusCode::DeviceError, "The promoted span holds no section");
    }
    // Every page goes back to the page store's view, aliases included, with
    // the bytes it now holds: the writes that landed while the span was
    // promoted are in the section, and each page's current bytes are copied
    // back into the store page as part of the restore.
    //
    // The restore runs under the same stall protocol the promotion ran, so a
    // write that lands mid-restore is held until its own page is whole again
    // instead of tearing it: the session is published and the pages held
    // read-only while each page is copied back, and a page is released as its
    // restore finishes. If the stall handler cannot be installed, the restore
    // runs anyway - a write that lands mid-copy could then tear one page,
    // which is said here rather than hidden.
    std::vector<uint64_t> vas;
    std::vector<uint32_t> page_of_va;
    for (size_t i = 0; i < record.pages.size(); ++i) {
        vas.push_back(record.pages[i].va);
        page_of_va.push_back(static_cast<uint32_t>(i));
        for (const uint64_t alias : record.pages[i].aliases) {
            vas.push_back(alias);
            page_of_va.push_back(static_cast<uint32_t>(i));
        }
    }
    auto session = std::make_shared<PromotionSession>();
    session->span_base = span_base;
    session->vas = vas;
    session->page_of_va = page_of_va;
    session->page_done.resize(record.pages.size());
    for (auto& flag : session->page_done) {
        flag = std::make_unique<std::atomic<uint32_t>>(0);
    }
    SetSessionPublished(session, true);
    if (!ProtectSpan(vas)) {
        // The pages that were protected go back to writable before anything
        // else happens; the restore below still runs, without the stall.
        RestoreSpanProtection(vas);
    }
    for (size_t i = 0; i < record.pages.size(); ++i) {
        const Impl::RecordPage& page = record.pages[i];
        SwapPage restore;
        restore.va = page.va;
        restore.pfn = page.pfn;
        restore.aliases = page.aliases;
        RestorePageFromSection(section, static_cast<UINT64>(page.va - span_base), restore, host);
        session->page_done[i]->store(1, std::memory_order_release);
    }
    RestoreSpanProtection(vas);
    for (auto& flag : session->page_done) {
        flag->store(1, std::memory_order_release);
    }
    SetSessionPublished(session, false);
    CloseHandle(section);
    return Status::Ok();
}

bool XMemSectionPromoter::IsPromoted(uint64_t span_base) const {
    if (SharedPromoterHasSpan(span_base)) {
        return true;
    }
    std::lock_guard<std::mutex> lock(this->impl().mutex);
    return this->impl().promoted.count(span_base) != 0;
}

XMemPromotionStats XMemSectionPromoter::Stats() const {
    XMemPromotionStats stats;
    ReadPromoterSharedStats(&stats);
    return stats;
}

#else  // !_WIN32

struct XMemSectionPromoter::Impl {};

XMemSectionPromoter& XMemSectionPromoter::Instance() {
    static XMemSectionPromoter promoter;
    return promoter;
}

XMemSectionPromoter::Impl& XMemSectionPromoter::impl() {  // static
    static Impl impl;
    return impl;
}

Status XMemSectionPromoter::Promote(const XMemPromotionRequest&, const XMemPromotionHost&, void**) {
    return Status::Error(StatusCode::NotImplemented, "Section promotion needs Windows");
}

Status XMemSectionPromoter::Release(uint64_t) {
    return Status::Error(StatusCode::NotImplemented, "Section promotion needs Windows");
}

Status XMemSectionPromoter::Unpromote(uint64_t, const XMemPromotionHost&) {
    return Status::Error(StatusCode::NotImplemented, "Section promotion needs Windows");
}

bool XMemSectionPromoter::IsPromoted(uint64_t) const { return false; }

XMemPromotionStats XMemSectionPromoter::Stats() const { return {}; }

#endif

XMemPromotionStats ReadXMemSectionPromoterStatsFromFreshViewForTest() {
    XMemPromotionStats stats;
#if defined(_WIN32)
    const std::wstring name = std::wstring(L"Local\\BlackwallXMemSectionPromoter-") +
                              std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedPromoterBlock), name.c_str());
    if (mapping == nullptr) {
        return stats;
    }
    void* mapped = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedPromoterBlock));
    if (mapped == nullptr) {
        CloseHandle(mapping);
        return stats;
    }
    SharedPromoterBlock& block = *static_cast<SharedPromoterBlock*>(mapped);
    stats.promotions = LoadPromoterCounter(&block.promotions);
    stats.promotion_failures = LoadPromoterCounter(&block.promotion_failures);
    stats.releases = LoadPromoterCounter(&block.releases);
    stats.promoted_bytes = LoadPromoterCounter(&block.promoted_bytes);
    stats.stalled_writes = LoadPromoterCounter(&block.stalled_writes);
    UnmapViewOfFile(mapped);
    CloseHandle(mapping);
#endif
    return stats;
}

bool ReadXMemSectionPromoterIsPromotedFromFreshViewForTest(uint64_t span_base) {
#if defined(_WIN32)
    const std::wstring name = std::wstring(L"Local\\BlackwallXMemSectionPromoter-") +
                              std::to_wstring(GetCurrentProcessId());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedPromoterBlock), name.c_str());
    if (mapping == nullptr) {
        return false;
    }
    void* mapped = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedPromoterBlock));
    if (mapped == nullptr) {
        CloseHandle(mapping);
        return false;
    }
    SharedPromoterBlock& block = *static_cast<SharedPromoterBlock*>(mapped);
    bool found = false;
    LockSharedPromoter(block);
    for (uint32_t i = 0; i < kSharedPromoterMaxSpans; ++i) {
        if (block.spans[i].occupied != 0 && block.spans[i].span_base == span_base) {
            found = true;
            break;
        }
    }
    UnlockSharedPromoter(block);
    UnmapViewOfFile(mapped);
    CloseHandle(mapping);
    return found;
#else
    (void)span_base;
    return false;
#endif
}

}  // namespace blackwall
