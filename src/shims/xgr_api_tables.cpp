// Blackwall — xgameruntime QueryApiImpl tables.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Slot layouts were read from the console runtime: each table is IUnknown
// followed by the listed methods, and every method takes the table as its
// first argument.
#include "xgr_api_tables.h"
#include "xgr_task_queue.h"

#include "blackwall/gdk/xgameruntime_abi.h"
#include "blackwall/kernel/xruntime.h"
#include "blackwall/runtime/save_roots.h"
#include "blackwall/runtime/virtual_drive.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace blackwall::xgr {
namespace {

struct Guid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};

constexpr Guid kIidIUnknown = {0x00000000u, 0x0000u, 0x0000u, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
// XGameGetXboxTitleId.
constexpr Guid kApiGame = {0x973A344Eu, 0x24BFu, 0x4D0Fu, {0x84, 0x57, 0x56, 0xC5, 0x34, 0x89, 0x2B, 0x29}};
// XUser.
constexpr Guid kApiUser = {0x01ACD177u, 0x91F9u, 0x4763u, {0xA3, 0x8E, 0xCC, 0xBB, 0x55, 0xCE, 0x32, 0xE0}};
// Second interface of the XUser API: XUserGetGamertag with a component.
constexpr Guid kIidUserGamertag = {0xCEF4FAC0u, 0x7676u, 0x4A94u, {0xA1, 0x19, 0x4C, 0x43, 0xF9, 0xEB, 0x5B, 0x74}};
// XGameSave.
constexpr Guid kApiGameSave = {0x704C3F58u, 0xE629u, 0x4CC2u, {0xB1, 0x97, 0x30, 0x51, 0x1B, 0x99, 0x6F, 0xE2}};
// XSystemGetConsoleId, XSystemGetXboxLiveSandboxId.
constexpr Guid kApiSystem = {0xE349BD1Au, 0xFC20u, 0x4E40u, {0xB9, 0x9C, 0x41, 0x78, 0xCC, 0x6B, 0x40, 0x9F}};
// Interface ids a title built against a later GDK asks for instead of the
// API's own id. Its calls (XGame slot 3; XUser slots 3, 4, 7, 8, 9, 11, 23,
// 24, 25, 34) pass the same arguments as the main tables take.
constexpr Guid kIidGameLater = {0x2549F142u, 0x6419u, 0x4A06u, {0x97, 0xB5, 0x93, 0x1A, 0xAB, 0x7C, 0x2F, 0x34}};
constexpr Guid kIidUserLater = {0x079415E3u, 0x6727u, 0x437Fu, {0x8E, 0x9D, 0x8F, 0x8F, 0x9B, 0x24, 0x39, 0xF7}};
// For these the console object answers both ids with one table.
constexpr Guid kIidGameSaveLater = {0x704C3F58u, 0xE629u, 0x4CC2u, {0xB1, 0x97, 0x30, 0x51, 0x1B, 0x99, 0x6E, 0xE2}};
constexpr Guid kIidSystemLater = {0x67CE4BFCu, 0xB1D1u, 0x4AC7u, {0xBC, 0x3A, 0xCB, 0x92, 0x19, 0xA9, 0x7A, 0x85}};
// XGameRuntimeIsFeatureAvailable.
constexpr Guid kApiFeature = {0x8836FE87u, 0xEDB9u, 0x4FE3u, {0x8D, 0xAD, 0x05, 0xF0, 0xD2, 0xCD, 0x5B, 0x40}};
// XGameEventWrite.
constexpr Guid kApiGameEvent = {0xBBFBDCC7u, 0xBFE7u, 0x409Bu, {0xA5, 0xCA, 0xED, 0xF0, 0x54, 0x96, 0x0B, 0x4D}};
// XPackage, and the latest of the interface ids its console object answers.
constexpr Guid kApiPackage = {0xAF406016u, 0xE850u, 0x4AA8u, {0xA8, 0x8D, 0x2F, 0x3D, 0xCB, 0x9D, 0xAC, 0x7E}};
constexpr Guid kIidPackageLater = {0xF92D8712u, 0x2B27u, 0x4D8Au, {0xBF, 0x01, 0x11, 0xA6, 0xF8, 0xE3, 0xEB, 0x42}};
// An earlier XPackage interface id the title asks by during start-up; its
// slot order differs from the latest one (see kPackageEarlierVtbl below).
constexpr Guid kIidPackageEarlier = {0x0B9D556Eu, 0xAB70u, 0x43F4u, {0xBA, 0xA0, 0x99, 0x99, 0xAC, 0x4C, 0xB0, 0x40}};

// Tier 1 QueryApiImpl areas: XStore, XGameUI, XPersistentLocalStorage, XDisplay
// and XSpeech.  Each area has its API id and the latest interface id its
// console object answers.
constexpr Guid kApiStore = {0x0DD112ACu, 0x7C24u, 0x448Cu, {0xB9, 0x2B, 0x39, 0x60, 0xFB, 0x5B, 0xD3, 0x0C}};
constexpr Guid kIidStore2026 = {0xB09D803Cu, 0x2414u, 0x4A05u, {0x82, 0xC6, 0x66, 0xDF, 0xDC, 0x9E, 0x9A, 0x44}};
constexpr Guid kIidStoreDurables = {0x2D42FEA5u, 0xE71Du, 0x4B76u, {0x97, 0xCD, 0xC5, 0x0A, 0xFB, 0xB3, 0xAE, 0x5D}};

constexpr Guid kApiGameUi = {0xDFCD4649u, 0x4FF8u, 0x4043u, {0xBA, 0x07, 0x35, 0xD6, 0x07, 0xDF, 0x98, 0xB0}};
constexpr Guid kIidGameUi2026 = {0xEAF669DFu, 0x5542u, 0x4590u, {0x99, 0xA3, 0x8D, 0xC0, 0x61, 0xF8, 0x37, 0xCC}};

constexpr Guid kApiStorage = {0xF4FAF4D4u, 0x2D04u, 0x4FCEu, {0xB3, 0xE0, 0x47, 0x4A, 0x71, 0x3A, 0x3E, 0x84}};
constexpr Guid kIidStorage = {0xD29411DFu, 0x0794u, 0x4553u, {0x8B, 0x27, 0x95, 0xFC, 0x02, 0xD0, 0xF7, 0x5D}};
constexpr Guid kIidStorage2026 = {0x41A4E10Cu, 0x5A7Eu, 0x41D9u, {0x8C, 0x37, 0x37, 0xBD, 0xE6, 0x2A, 0x07, 0xD6}};

constexpr Guid kApiHdr = {0x03F0FE74u, 0xFDD9u, 0x4E5Cu, {0xB6, 0x30, 0xF9, 0x33, 0x9C, 0x47, 0xAC, 0xC5}};
constexpr Guid kIidHdr = {0x35F07670u, 0x706Eu, 0x4BFBu, {0x94, 0x76, 0x09, 0x07, 0x98, 0xC5, 0xEB, 0xF3}};
constexpr Guid kApiShell = {0x1B339674u, 0x328Du, 0x4283u, {0xA2, 0x00, 0x31, 0x71, 0xF1, 0x8D, 0x36, 0x39}};
constexpr Guid kApiCapture = {0xA4F1AEE2u, 0x4BF1u, 0x4485u, {0xB0, 0x08, 0xA7, 0xC2, 0x6D, 0x52, 0xAC, 0x27}};
constexpr Guid kIidCapture2026 = {0x22E672D7u, 0xB4E3u, 0x406Cu, {0xBD, 0x50, 0x8F, 0x0D, 0x25, 0x23, 0x6F, 0x9E}};

constexpr Guid kApiSpeech = {0x3E241977u, 0x6237u, 0x41E9u, {0x85, 0x59, 0x10, 0x2C, 0x2D, 0x99, 0x83, 0xF1}};
constexpr Guid kIidSpeech = {0xD722B373u, 0x8C4Du, 0x4692u, {0x9E, 0x51, 0xD6, 0xAD, 0x9B, 0x37, 0xAA, 0x7D}};

constexpr XGameResult kNoInterface = static_cast<XGameResult>(0x80004002u);
constexpr XGameResult kNotImplemented = static_cast<XGameResult>(0x80004001u);
constexpr XGameResult kInsufficientBuffer = static_cast<XGameResult>(0x8007007Au);
constexpr size_t kConsoleIdBytes = 39;      // XSystemConsoleIdBytes
constexpr size_t kSandboxIdMaxBytes = 16;   // XSystemXboxLiveSandboxIdMaxBytes

bool Equal(const void* a, const Guid& b) { return a && std::memcmp(a, &b, sizeof(Guid)) == 0; }

// The start-up QI trace (TableQueryInterface below) prints the requested iid
// with this: data1:data2:data3 and the first four tail bytes are enough to
// recognise one of the constants at the top of this file.
void TraceGuid(const void* guid_ptr, char* out, size_t out_size) {
    Guid g{};
    if (guid_ptr) std::memcpy(&g, guid_ptr, sizeof(Guid));
    std::snprintf(out, out_size, "{0x%08X-0x%04X-0x%04X-0x%02X%02X%02X%02X}", g.data1, g.data2, g.data3,
                  g.data4[0], g.data4[1], g.data4[2], g.data4[3]);
}

bool Trace() {
    const char* v = std::getenv("BLACKWALL_TRACE");
    return v && v[0] != '\0' && v[0] != '0';
}

using Slot = void (*)();

struct Table {
    const Slot* vtbl;
    std::atomic<uint32_t> refs{1};
    Guid api;
    Guid iid;
};

// The vtable for interface `riid` of API `api_id`, or nullptr.
const Slot* FindVtbl(const void* api_id, const void* riid, Guid* iid);
void* NewTable(const Slot* vtbl, const void* api_id, const Guid& iid);
// The cached, shared table for interface `riid` of API `api_id`, or nullptr.
// Defined at the bottom of this file, next to the cache it serves.
void* TableFor(const void* api_id, const void* riid);

XGameResult BLACKWALL_GDK_CALLBACK TableQueryInterface(void* self, const void* riid, void** out) {
    if (!out) return XGR_E_POINTER;
    *out = nullptr;
    if (!riid) return XGR_E_POINTER;
    auto* table = static_cast<Table*>(self);
    // Start-up diagnosis: the first QIs a title makes against a
    // table name themselves in the trace, whatever the trace flags say, so a
    // wrong-slot call shows its shape instead of corrupting the caller.
    static std::atomic<uint32_t> qi_traced{0};
    if (qi_traced.fetch_add(1, std::memory_order_relaxed) < 32u) {
        char riid_str[80] = {};
        TraceGuid(riid, riid_str, sizeof(riid_str));
        std::fprintf(stderr, "[Blackwall][xgr-table] QI(table=%p api-ord=%u, iid=%s)\n",
                     self, static_cast<unsigned>(table->api.data1 & 0xFFFFu), riid_str);
        std::fflush(stderr);
    }
    if (Equal(riid, table->iid) || Equal(riid, kIidIUnknown)) {
        table->refs.fetch_add(1, std::memory_order_relaxed);
        *out = self;
        return XGR_S_OK;
    }
    // Another interface of the same API is its own table object, shared with
    // every other requester of the same (api, interface) pair, so pointer
    // identity holds across QueryInterface too.
    *out = TableFor(&table->api, riid);
    if (!*out) return kNoInterface;
    return XGR_S_OK;
}

uint32_t BLACKWALL_GDK_CALLBACK TableAddRef(void* self) {
    return static_cast<Table*>(self)->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t BLACKWALL_GDK_CALLBACK TableRelease(void* self) {
    auto* table = static_cast<Table*>(self);
    // The tables are process-lifetime singletons (the QueryApiImpl cache
    // answers every later query with the same object), so a release only
    // drops the caller's reference and never destroys.
    return table->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
}

// {973A344E} slot 3.
XGameResult BLACKWALL_GDK_CALLBACK GameGetXboxTitleId(void* /*self*/, uint32_t* title_id) {
    const XGameResult hr = XGameGetXboxTitleId(title_id);
    if (Trace()) {
        std::fprintf(stderr, "[Blackwall][xgameruntime] XGameGetXboxTitleId -> 0x%08X (0x%08X)\n",
                     static_cast<unsigned>(hr), title_id ? static_cast<unsigned>(*title_id) : 0u);
    }
    return hr;
}

// {E349BD1A} slot 3. The console always answers with exactly 39 bytes.
XGameResult BLACKWALL_GDK_CALLBACK SystemGetConsoleId(void* /*self*/, size_t size, char* buffer, size_t* used) {
    if (!buffer) return XGR_E_POINTER;
    if (size < kConsoleIdBytes) return kInsufficientBuffer;
    char id[kConsoleIdBytes] = {};
    size_t id_used = 0;
    const XGameResult hr = XSystemGetConsoleId(sizeof(id), id, &id_used);
    if (hr != XGR_S_OK) return hr;
    for (size_t i = std::strlen(id); i + 1 < kConsoleIdBytes; ++i) id[i] = '0';
    id[kConsoleIdBytes - 1] = '\0';
    std::memcpy(buffer, id, kConsoleIdBytes);
    if (used) *used = kConsoleIdBytes;
    return XGR_S_OK;
}

// {E349BD1A} slot 4.
XGameResult BLACKWALL_GDK_CALLBACK SystemGetXboxLiveSandboxId(void* /*self*/, size_t size, char* buffer,
                                                              size_t* used) {
    if (!buffer) return XGR_E_POINTER;
    if (size < kSandboxIdMaxBytes) return kInsufficientBuffer;
    return XSystemGetXboxLiveSandboxId(size, buffer, used);
}

const Slot kGameVtbl[] = {
    reinterpret_cast<Slot>(&TableQueryInterface),
    reinterpret_cast<Slot>(&TableAddRef),
    reinterpret_cast<Slot>(&TableRelease),
    reinterpret_cast<Slot>(&GameGetXboxTitleId),
};

const Slot kSystemVtbl[] = {
    reinterpret_cast<Slot>(&TableQueryInterface),
    reinterpret_cast<Slot>(&TableAddRef),
    reinterpret_cast<Slot>(&TableRelease),
    reinterpret_cast<Slot>(&SystemGetConsoleId),
    reinterpret_cast<Slot>(&SystemGetXboxLiveSandboxId),
};

// {01ACD177}: XUser, in the declaration order of the public XUser.h. The
// console table was matched against that order at slots 5, 6, 9, 13, 22, 30,
// 32, 33 and 34; slots without an implementation log their name and fail.
constexpr int kUserSlots = 37;
constexpr const char* kUserSlotNames[kUserSlots] = {
    "QueryInterface", "AddRef", "Release",
    "XUserDuplicateHandle", "XUserCloseHandle", "XUserCompare", "XUserGetMaxUsers",
    "XUserAddAsync", "XUserAddResult", "XUserGetLocalId", "XUserFindUserByLocalId",
    "XUserGetId", "XUserFindUserById", "XUserGetIsGuest", "XUserGetState",
    "XUserGetGamertag", "XUserGetGamerPictureAsync", "XUserGetGamerPictureResultSize",
    "XUserGetGamerPictureResult", "XUserGetAgeGroup", "XUserCheckPrivilege",
    "XUserResolvePrivilegeWithUiAsync", "XUserResolvePrivilegeWithUiResult",
    "XUserGetTokenAndSignatureAsync", "XUserGetTokenAndSignatureResultSize",
    "XUserGetTokenAndSignatureResult", "XUserGetTokenAndSignatureUtf16Async",
    "XUserGetTokenAndSignatureUtf16ResultSize", "XUserGetTokenAndSignatureUtf16Result",
    "XUserResolveIssueWithUiAsync", "XUserResolveIssueWithUiResult",
    "XUserResolveIssueWithUiUtf16Async", "XUserResolveIssueWithUiUtf16Result",
    "XUserRegisterForChangeEvent", "XUserUnregisterForChangeEvent",
    "XUserGetSignOutDeferral", "XUserCloseSignOutDeferralHandle",
};

XGameResult LogUnimplemented(const char* name, const char* api, int slot, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    std::fprintf(stderr, "[Blackwall][xgameruntime] %s (ApiImpl{%s} slot %d)(0x%llx, 0x%llx, 0x%llx) -> E_NOTIMPL\n",
                 name, api, slot, static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
                 static_cast<unsigned long long>(a3));
    std::fflush(stderr);
    return kNotImplemented;
}

template <int Index>
XGameResult BLACKWALL_GDK_CALLBACK UserUnimplemented(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    return LogUnimplemented(kUserSlotNames[Index], "01ACD177", Index, a1, a2, a3);
}

XGameResult BLACKWALL_GDK_CALLBACK UserDuplicateHandle(void*, XUserHandle user, XUserHandle* duplicate) {
    return XUserDuplicateHandle(user, duplicate);
}

void BLACKWALL_GDK_CALLBACK UserCloseHandle(void*, XUserHandle user) { XUserCloseHandle(user); }

// Zero when both handles refer to the same user.
int32_t BLACKWALL_GDK_CALLBACK UserCompare(void*, XUserHandle a, XUserHandle b) { return XUserCompare(a, b); }

XGameResult BLACKWALL_GDK_CALLBACK UserGetMaxUsers(void*, uint32_t* max_users) { return XUserGetMaxUsers(max_users); }

XGameResult BLACKWALL_GDK_CALLBACK UserAddAsync(void*, XUserAddOptions options, XAsyncBlock* async) {
    const XGameResult hr = XUserAddAsync(options, async);
    if (Trace()) {
        std::fprintf(stderr, "[Blackwall][xgameruntime] XUserAddAsync(options=%u, async=%p) -> 0x%08X\n",
                     static_cast<unsigned>(options), static_cast<void*>(async), static_cast<unsigned>(hr));
    }
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK UserAddResult(void*, XAsyncBlock* async, XUserHandle* user) {
    const XGameResult hr = XUserAddResult(async, user);
    if (Trace()) {
        std::fprintf(stderr, "[Blackwall][xgameruntime] XUserAddResult(async=%p) -> 0x%08X\n",
                     static_cast<void*>(async), static_cast<unsigned>(hr));
    }
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetLocalId(void*, XUserHandle user, XUserLocalId* local_id) {
    return XUserGetLocalId(user, local_id);
}

XGameResult BLACKWALL_GDK_CALLBACK UserFindUserByLocalId(void*, XUserLocalId local_id, XUserHandle* user) {
    return XUserFindUserByLocalId(local_id, user);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetId(void*, XUserHandle user, uint64_t* id) { return XUserGetId(user, id); }

XGameResult BLACKWALL_GDK_CALLBACK UserFindUserById(void*, uint64_t id, XUserHandle* user) {
    return XUserFindUserById(id, user);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetIsGuest(void*, XUserHandle user, bool* is_guest) {
    return XUserGetIsGuest(user, is_guest);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetState(void*, XUserHandle user, XUserState* state) {
    return XUserGetState(user, state);
}

// {CEF4FAC0} slot 3. The console checks the buffer against the component's
// maximum size, whatever the actual gamertag length.
XGameResult BLACKWALL_GDK_CALLBACK UserGetGamertagComponent(void*, XUserHandle user, uint32_t component, size_t size,
                                                            char* gamertag, size_t* used) {
    constexpr size_t kMaxBytes[] = {16, 97, 15, 101};  // classic, modern, modern suffix, unique modern
    if (used) *used = 0;
    if (component > 3) return XGR_E_INVALIDARG;
    if (size < kMaxBytes[component]) return kInsufficientBuffer;
    return XUserGetGamertag(user, static_cast<XUserGamertagComponent>(component), size, gamertag, used);
}

// {01ACD177} slot 15: the original signature without a component; the
// console forwards it to the method above with the classic component.
XGameResult BLACKWALL_GDK_CALLBACK UserGetGamertag(void* self, XUserHandle user, size_t size, char* gamertag,
                                                   size_t* used) {
    return UserGetGamertagComponent(self, user, 0, size, gamertag, used);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetGamerPictureAsync(void*, XUserHandle user, XUserGamerPictureSize pic_size,
                                                            XAsyncBlock* async) {
    return XUserGetGamerPictureAsync(user, pic_size, async);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetGamerPictureResultSize(void*, XAsyncBlock* async, size_t* size) {
    return XUserGetGamerPictureResultSize(async, size);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetGamerPictureResult(void*, XAsyncBlock* async, size_t size, void* buffer,
                                                             size_t* used) {
    return XUserGetGamerPictureResult(async, size, buffer, used);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetAgeGroup(void*, XUserHandle user, XUserAgeGroup* age_group) {
    return XUserGetAgeGroup(user, age_group);
}

XGameResult BLACKWALL_GDK_CALLBACK UserCheckPrivilege(void*, XUserHandle user, XUserPrivilegeOptions options,
                                                      XUserPrivilege privilege, bool* has_privilege,
                                                      XUserPrivilegeDenyReason* reason) {
    return XUserCheckPrivilege(user, options, privilege, has_privilege, reason);
}

XGameResult BLACKWALL_GDK_CALLBACK UserResolvePrivilegeWithUiAsync(void*, XUserHandle user,
                                                                   XUserPrivilegeOptions options,
                                                                   XUserPrivilege privilege, XAsyncBlock* async) {
    return XUserResolvePrivilegeWithUiAsync(user, options, privilege, async);
}

XGameResult BLACKWALL_GDK_CALLBACK UserResolvePrivilegeWithUiResult(void*, XAsyncBlock* async) {
    return XUserResolvePrivilegeWithUiResult(async);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetTokenAndSignatureAsync(
    void*, XUserHandle user, XUserGetTokenAndSignatureOptions options, const char* method, const char* url,
    size_t header_count, const XUserGetTokenAndSignatureHttpHeader* headers, size_t body_size,
    const void* body_buffer, XAsyncBlock* async) {
    return XUserGetTokenAndSignatureAsync(user, options, method, url, header_count, headers, body_size, body_buffer,
                                          async);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetTokenAndSignatureResultSize(void*, XAsyncBlock* async, size_t* size) {
    return XUserGetTokenAndSignatureResultSize(async, size);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetTokenAndSignatureResult(
    void*, XAsyncBlock* async, size_t buffer_size, void* buffer, XUserGetTokenAndSignatureData** ptr_to_buffer,
    size_t* buffer_used) {
    return XUserGetTokenAndSignatureResult(async, buffer_size, buffer, ptr_to_buffer, buffer_used);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetTokenAndSignatureUtf16Async(
    void*, XUserHandle user, XUserGetTokenAndSignatureOptions options, const wchar_t* method, const wchar_t* url,
    size_t header_count, const XUserGetTokenAndSignatureUtf16HttpHeader* headers, size_t body_size,
    const void* body_buffer, XAsyncBlock* async) {
    return XUserGetTokenAndSignatureUtf16Async(user, options, method, url, header_count, headers, body_size,
                                               body_buffer, async);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetTokenAndSignatureUtf16ResultSize(void*, XAsyncBlock* async, size_t* size) {
    return XUserGetTokenAndSignatureUtf16ResultSize(async, size);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetTokenAndSignatureUtf16Result(
    void*, XAsyncBlock* async, size_t buffer_size, void* buffer, XUserGetTokenAndSignatureUtf16Data** ptr_to_buffer,
    size_t* buffer_used) {
    return XUserGetTokenAndSignatureUtf16Result(async, buffer_size, buffer, ptr_to_buffer, buffer_used);
}

XGameResult BLACKWALL_GDK_CALLBACK UserResolveIssueWithUiAsync(void*, XUserHandle user, const char* url,
                                                               XAsyncBlock* async) {
    return XUserResolveIssueWithUiAsync(user, url, async);
}

XGameResult BLACKWALL_GDK_CALLBACK UserResolveIssueWithUiResult(void*, XAsyncBlock* async) {
    return XUserResolveIssueWithUiResult(async);
}

XGameResult BLACKWALL_GDK_CALLBACK UserResolveIssueWithUiUtf16Async(void*, XUserHandle user, const wchar_t* url,
                                                                    XAsyncBlock* async) {
    return XUserResolveIssueWithUiUtf16Async(user, url, async);
}

XGameResult BLACKWALL_GDK_CALLBACK UserResolveIssueWithUiUtf16Result(void*, XAsyncBlock* async) {
    return XUserResolveIssueWithUiUtf16Result(async);
}

XGameResult BLACKWALL_GDK_CALLBACK UserRegisterForChangeEvent(void*, XTaskQueueHandle queue, void* context,
                                                              XUserChangeEventCallback* callback,
                                                              XTaskQueueRegistrationToken* token) {
    return XUserRegisterForChangeEvent(queue, context, callback, token);
}

bool BLACKWALL_GDK_CALLBACK UserUnregisterForChangeEvent(void*, XTaskQueueRegistrationToken token, bool wait) {
    return XUserUnregisterForChangeEvent(token, wait);
}

XGameResult BLACKWALL_GDK_CALLBACK UserGetSignOutDeferral(void*, XUserSignOutDeferralHandle* deferral) {
    return XUserGetSignOutDeferral(deferral);
}

void BLACKWALL_GDK_CALLBACK UserCloseSignOutDeferralHandle(void*, XUserSignOutDeferralHandle deferral) {
    XUserCloseSignOutDeferralHandle(deferral);
}

template <size_t... I>
std::array<Slot, kUserSlots> MakeUserVtbl(std::index_sequence<I...>) {
    std::array<Slot, kUserSlots> vtbl = {reinterpret_cast<Slot>(&UserUnimplemented<static_cast<int>(I)>)...};
    vtbl[0] = reinterpret_cast<Slot>(&TableQueryInterface);
    vtbl[1] = reinterpret_cast<Slot>(&TableAddRef);
    vtbl[2] = reinterpret_cast<Slot>(&TableRelease);
    vtbl[3] = reinterpret_cast<Slot>(&UserDuplicateHandle);
    vtbl[4] = reinterpret_cast<Slot>(&UserCloseHandle);
    vtbl[5] = reinterpret_cast<Slot>(&UserCompare);
    vtbl[6] = reinterpret_cast<Slot>(&UserGetMaxUsers);
    vtbl[7] = reinterpret_cast<Slot>(&UserAddAsync);
    vtbl[8] = reinterpret_cast<Slot>(&UserAddResult);
    vtbl[9] = reinterpret_cast<Slot>(&UserGetLocalId);
    vtbl[10] = reinterpret_cast<Slot>(&UserFindUserByLocalId);
    vtbl[11] = reinterpret_cast<Slot>(&UserGetId);
    vtbl[12] = reinterpret_cast<Slot>(&UserFindUserById);
    vtbl[13] = reinterpret_cast<Slot>(&UserGetIsGuest);
    vtbl[14] = reinterpret_cast<Slot>(&UserGetState);
    vtbl[15] = reinterpret_cast<Slot>(&UserGetGamertag);
    vtbl[16] = reinterpret_cast<Slot>(&UserGetGamerPictureAsync);
    vtbl[17] = reinterpret_cast<Slot>(&UserGetGamerPictureResultSize);
    vtbl[18] = reinterpret_cast<Slot>(&UserGetGamerPictureResult);
    vtbl[19] = reinterpret_cast<Slot>(&UserGetAgeGroup);
    vtbl[20] = reinterpret_cast<Slot>(&UserCheckPrivilege);
    vtbl[21] = reinterpret_cast<Slot>(&UserResolvePrivilegeWithUiAsync);
    vtbl[22] = reinterpret_cast<Slot>(&UserResolvePrivilegeWithUiResult);
    vtbl[23] = reinterpret_cast<Slot>(&UserGetTokenAndSignatureAsync);
    vtbl[24] = reinterpret_cast<Slot>(&UserGetTokenAndSignatureResultSize);
    vtbl[25] = reinterpret_cast<Slot>(&UserGetTokenAndSignatureResult);
    vtbl[26] = reinterpret_cast<Slot>(&UserGetTokenAndSignatureUtf16Async);
    vtbl[27] = reinterpret_cast<Slot>(&UserGetTokenAndSignatureUtf16ResultSize);
    vtbl[28] = reinterpret_cast<Slot>(&UserGetTokenAndSignatureUtf16Result);
    vtbl[29] = reinterpret_cast<Slot>(&UserResolveIssueWithUiAsync);
    vtbl[30] = reinterpret_cast<Slot>(&UserResolveIssueWithUiResult);
    vtbl[31] = reinterpret_cast<Slot>(&UserResolveIssueWithUiUtf16Async);
    vtbl[32] = reinterpret_cast<Slot>(&UserResolveIssueWithUiUtf16Result);
    vtbl[33] = reinterpret_cast<Slot>(&UserRegisterForChangeEvent);
    vtbl[34] = reinterpret_cast<Slot>(&UserUnregisterForChangeEvent);
    vtbl[35] = reinterpret_cast<Slot>(&UserGetSignOutDeferral);
    vtbl[36] = reinterpret_cast<Slot>(&UserCloseSignOutDeferralHandle);
    return vtbl;
}
const std::array<Slot, kUserSlots> kUserVtbl = MakeUserVtbl(std::make_index_sequence<kUserSlots>{});

const Slot kUserGamertagVtbl[] = {
    reinterpret_cast<Slot>(&TableQueryInterface),
    reinterpret_cast<Slot>(&TableAddRef),
    reinterpret_cast<Slot>(&TableRelease),
    reinterpret_cast<Slot>(&UserGetGamertagComponent),
};

// {704C3F58}: XGameSave, in the declaration order of the public XGameSave.h.
// The console code names slots 3, 7, 13, 14, 15, 18, 19 and 20 in its error
// reports, and the order of the others was matched by argument shape.
// Slots 30-32 are XGameSaveFiles.h in the same way: the console names slot
// 32, and a title's calls to 30 and 31 pass the Async/Result arguments.
constexpr int kGameSaveSlots = 33;
constexpr const char* kGameSaveSlotNames[kGameSaveSlots] = {
    "QueryInterface", "AddRef", "Release",
    "XGameSaveInitializeProvider", "XGameSaveInitializeProviderAsync", "XGameSaveInitializeProviderResult",
    "XGameSaveCloseProvider", "XGameSaveGetRemainingQuota", "XGameSaveGetRemainingQuotaAsync",
    "XGameSaveGetRemainingQuotaResult", "XGameSaveDeleteContainer", "XGameSaveDeleteContainerAsync",
    "XGameSaveDeleteContainerResult", "XGameSaveGetContainerInfo", "XGameSaveEnumerateContainerInfo",
    "XGameSaveEnumerateContainerInfoByName", "XGameSaveCreateContainer", "XGameSaveCloseContainer",
    "XGameSaveEnumerateBlobInfo", "XGameSaveEnumerateBlobInfoByName", "XGameSaveReadBlobData",
    "XGameSaveReadBlobDataAsync", "XGameSaveReadBlobDataResult", "XGameSaveCreateUpdate",
    "XGameSaveCloseUpdate", "XGameSaveSubmitBlobWrite", "XGameSaveSubmitBlobDelete",
    "XGameSaveSubmitUpdate", "XGameSaveSubmitUpdateAsync", "XGameSaveSubmitUpdateResult",
    "XGameSaveFilesGetFolderWithUiAsync", "XGameSaveFilesGetFolderWithUiResult",
    "XGameSaveFilesGetRemainingQuota",
};

template <int Index>
XGameResult BLACKWALL_GDK_CALLBACK GameSaveUnimplemented(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    return LogUnimplemented(kGameSaveSlotNames[Index], "704C3F58", Index, a1, a2, a3);
}

void TraceGameSave(const char* name, XGameResult hr) {
    if (!Trace()) return;
    std::fprintf(stderr, "[Blackwall][xgameruntime] %s -> 0x%08X\n", name, static_cast<unsigned>(hr));
}

XGameResult BLACKWALL_GDK_CALLBACK SaveInitializeProvider(void*, XUserHandle user, const char* configuration_id,
                                                          bool sync_on_demand, XGameSaveProviderHandle* provider) {
    const XGameResult hr = XGameSaveInitializeProvider(user, configuration_id, sync_on_demand, provider);
    TraceGameSave("XGameSaveInitializeProvider", hr);
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveInitializeProviderAsync(void*, XUserHandle user, const char* configuration_id,
                                                               bool sync_on_demand, XAsyncBlock* async) {
    const XGameResult hr = XGameSaveInitializeProviderAsync(user, configuration_id, sync_on_demand, async);
    TraceGameSave("XGameSaveInitializeProviderAsync", hr);
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveInitializeProviderResult(void*, XAsyncBlock* async,
                                                                XGameSaveProviderHandle* provider) {
    return XGameSaveInitializeProviderResult(async, provider);
}

void BLACKWALL_GDK_CALLBACK SaveCloseProvider(void*, XGameSaveProviderHandle provider) {
    XGameSaveCloseProvider(provider);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveGetRemainingQuota(void*, XGameSaveProviderHandle provider, int64_t* quota) {
    return XGameSaveGetRemainingQuota(provider, quota);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveGetRemainingQuotaAsync(void*, XGameSaveProviderHandle provider,
                                                                XAsyncBlock* async) {
    const XGameResult hr = XGameSaveGetRemainingQuotaAsync(provider, async);
    TraceGameSave("XGameSaveGetRemainingQuotaAsync", hr);
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveGetRemainingQuotaResult(void*, XAsyncBlock* async, int64_t* quota) {
    return XGameSaveGetRemainingQuotaResult(async, quota);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveDeleteContainer(void*, XGameSaveProviderHandle provider, const char* name) {
    const XGameResult hr = XGameSaveDeleteContainer(provider, name);
    TraceGameSave("XGameSaveDeleteContainer", hr);
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveDeleteContainerAsync(void*, XGameSaveProviderHandle provider, const char* name,
                                                              XAsyncBlock* async) {
    const XGameResult hr = XGameSaveDeleteContainerAsync(provider, name, async);
    TraceGameSave("XGameSaveDeleteContainerAsync", hr);
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveDeleteContainerResult(void*, XAsyncBlock* async) {
    return XGameSaveDeleteContainerResult(async);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveEnumerateContainerInfo(void*, XGameSaveProviderHandle provider, void* context,
                                                              XGameSaveContainerInfoCallback* callback) {
    const XGameResult hr = XGameSaveEnumerateContainerInfo(provider, context, callback);
    TraceGameSave("XGameSaveEnumerateContainerInfo", hr);
    return hr;
}

// Slots 13, 15 and 19 filter the full enumeration by name or name prefix. The
// enumeration reports stored names, so the filter compares in that form.
template <typename Info, typename Callback>
struct SaveNameFilter {
    std::string name;
    bool exact;
    void* context;
    Callback* callback;

    static bool BLACKWALL_GDK_CALLBACK Thunk(const Info* info, void* filter_ptr) {
        auto* filter = static_cast<SaveNameFilter*>(filter_ptr);
        const char* name = info && info->name ? info->name : "";
        const bool match = filter->exact ? filter->name == name
                                         : std::strncmp(name, filter->name.c_str(), filter->name.size()) == 0;
        return match ? filter->callback(info, filter->context) : true;
    }
};
using SaveContainerFilter = SaveNameFilter<XGameSaveContainerInfo, XGameSaveContainerInfoCallback>;
using SaveBlobFilter = SaveNameFilter<XGameSaveBlobInfo, XGameSaveBlobInfoCallback>;

// An empty prefix matches every name.
std::string StoredSavePrefix(const char* prefix) {
    return prefix && *prefix ? StoredSaveName(prefix) : std::string();
}

XGameResult BLACKWALL_GDK_CALLBACK SaveGetContainerInfo(void*, XGameSaveProviderHandle provider, const char* name,
                                                        void* context, XGameSaveContainerInfoCallback* callback) {
    if (!name || !callback) return XGR_E_INVALIDARG;
    SaveContainerFilter filter{StoredSaveName(name), true, context, callback};
    return XGameSaveEnumerateContainerInfo(provider, &filter, &SaveContainerFilter::Thunk);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveEnumerateContainerInfoByName(void*, XGameSaveProviderHandle provider,
                                                                    const char* prefix, void* context,
                                                                    XGameSaveContainerInfoCallback* callback) {
    if (!callback) return XGR_E_INVALIDARG;
    SaveContainerFilter filter{StoredSavePrefix(prefix), false, context, callback};
    return XGameSaveEnumerateContainerInfo(provider, &filter, &SaveContainerFilter::Thunk);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveCreateContainer(void*, XGameSaveProviderHandle provider, const char* name,
                                                       XGameSaveContainerHandle* container) {
    const XGameResult hr = XGameSaveCreateContainer(provider, name, container);
    TraceGameSave("XGameSaveCreateContainer", hr);
    return hr;
}

void BLACKWALL_GDK_CALLBACK SaveCloseContainer(void*, XGameSaveContainerHandle container) {
    XGameSaveCloseContainer(container);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveEnumerateBlobInfo(void*, XGameSaveContainerHandle container, void* context,
                                                         XGameSaveBlobInfoCallback* callback) {
    return XGameSaveEnumerateBlobInfo(container, context, callback);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveEnumerateBlobInfoByName(void*, XGameSaveContainerHandle container,
                                                               const char* prefix, void* context,
                                                               XGameSaveBlobInfoCallback* callback) {
    if (!callback) return XGR_E_INVALIDARG;
    SaveBlobFilter filter{StoredSavePrefix(prefix), false, context, callback};
    return XGameSaveEnumerateBlobInfo(container, &filter, &SaveBlobFilter::Thunk);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveReadBlobData(void*, XGameSaveContainerHandle container, const char** names,
                                                    uint32_t* count, size_t blobs_size, XGameSaveBlob* blobs) {
    const XGameResult hr = XGameSaveReadBlobData(container, names, count, blobs_size, blobs);
    TraceGameSave("XGameSaveReadBlobData", hr);
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveReadBlobDataAsync(void*, XGameSaveContainerHandle container,
                                                         const char** names, uint32_t count, XAsyncBlock* async) {
    const XGameResult hr = XGameSaveReadBlobDataAsync(container, names, count, async);
    TraceGameSave("XGameSaveReadBlobDataAsync", hr);
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveReadBlobDataResult(void*, XAsyncBlock* async, size_t blobs_size,
                                                          XGameSaveBlob* blobs, uint32_t* count) {
    return XGameSaveReadBlobDataResult(async, blobs_size, blobs, count);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveCreateUpdate(void*, XGameSaveContainerHandle container,
                                                    const char* display_name, XGameSaveUpdateHandle* update) {
    return XGameSaveCreateUpdate(container, display_name, update);
}

void BLACKWALL_GDK_CALLBACK SaveCloseUpdate(void*, XGameSaveUpdateHandle update) { XGameSaveCloseUpdate(update); }

XGameResult BLACKWALL_GDK_CALLBACK SaveSubmitBlobWrite(void*, XGameSaveUpdateHandle update, const char* blob_name,
                                                       const uint8_t* data, size_t byte_count) {
    return XGameSaveSubmitBlobWrite(update, blob_name, data, byte_count);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveSubmitBlobDelete(void*, XGameSaveUpdateHandle update, const char* blob_name) {
    return XGameSaveSubmitBlobDelete(update, blob_name);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveSubmitUpdate(void*, XGameSaveUpdateHandle update) {
    const XGameResult hr = XGameSaveSubmitUpdate(update);
    TraceGameSave("XGameSaveSubmitUpdate", hr);
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveSubmitUpdateAsync(void*, XGameSaveUpdateHandle update, XAsyncBlock* async) {
    const XGameResult hr = XGameSaveSubmitUpdateAsync(update, async);
    TraceGameSave("XGameSaveSubmitUpdateAsync", hr);
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveSubmitUpdateResult(void*, XAsyncBlock* async) {
    return XGameSaveSubmitUpdateResult(async);
}

XGameResult BLACKWALL_GDK_CALLBACK SaveFilesGetFolderWithUiAsync(void*, XUserHandle user, const char* configuration_id,
                                                                 XAsyncBlock* async) {
    const XGameResult hr = XGameSaveFilesGetFolderWithUiAsync(user, configuration_id, async);
    TraceGameSave("XGameSaveFilesGetFolderWithUiAsync", hr);
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveFilesGetFolderWithUiResult(void*, XAsyncBlock* async, size_t folder_size,
                                                                  char* folder) {
    const XGameResult hr = XGameSaveFilesGetFolderWithUiResult(async, folder_size, folder);
    if (Trace()) {
        std::fprintf(stderr, "[Blackwall][xgameruntime] XGameSaveFilesGetFolderWithUiResult -> 0x%08X (%s)\n",
                     static_cast<unsigned>(hr), hr == XGR_S_OK ? folder : "");
    }
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK SaveFilesGetRemainingQuota(void*, XUserHandle user, const char* configuration_id,
                                                              int64_t* quota) {
    return XGameSaveFilesGetRemainingQuota(user, configuration_id, quota);
}

template <size_t... I>
std::array<Slot, kGameSaveSlots> MakeGameSaveVtbl(std::index_sequence<I...>) {
    std::array<Slot, kGameSaveSlots> vtbl = {reinterpret_cast<Slot>(&GameSaveUnimplemented<static_cast<int>(I)>)...};
    vtbl[0] = reinterpret_cast<Slot>(&TableQueryInterface);
    vtbl[1] = reinterpret_cast<Slot>(&TableAddRef);
    vtbl[2] = reinterpret_cast<Slot>(&TableRelease);
    vtbl[3] = reinterpret_cast<Slot>(&SaveInitializeProvider);
    vtbl[4] = reinterpret_cast<Slot>(&SaveInitializeProviderAsync);
    vtbl[5] = reinterpret_cast<Slot>(&SaveInitializeProviderResult);
    vtbl[6] = reinterpret_cast<Slot>(&SaveCloseProvider);
    vtbl[7] = reinterpret_cast<Slot>(&SaveGetRemainingQuota);
    vtbl[8] = reinterpret_cast<Slot>(&SaveGetRemainingQuotaAsync);
    vtbl[9] = reinterpret_cast<Slot>(&SaveGetRemainingQuotaResult);
    vtbl[10] = reinterpret_cast<Slot>(&SaveDeleteContainer);
    vtbl[11] = reinterpret_cast<Slot>(&SaveDeleteContainerAsync);
    vtbl[12] = reinterpret_cast<Slot>(&SaveDeleteContainerResult);
    vtbl[13] = reinterpret_cast<Slot>(&SaveGetContainerInfo);
    vtbl[14] = reinterpret_cast<Slot>(&SaveEnumerateContainerInfo);
    vtbl[15] = reinterpret_cast<Slot>(&SaveEnumerateContainerInfoByName);
    vtbl[16] = reinterpret_cast<Slot>(&SaveCreateContainer);
    vtbl[17] = reinterpret_cast<Slot>(&SaveCloseContainer);
    vtbl[18] = reinterpret_cast<Slot>(&SaveEnumerateBlobInfo);
    vtbl[19] = reinterpret_cast<Slot>(&SaveEnumerateBlobInfoByName);
    vtbl[20] = reinterpret_cast<Slot>(&SaveReadBlobData);
    vtbl[21] = reinterpret_cast<Slot>(&SaveReadBlobDataAsync);
    vtbl[22] = reinterpret_cast<Slot>(&SaveReadBlobDataResult);
    vtbl[23] = reinterpret_cast<Slot>(&SaveCreateUpdate);
    vtbl[24] = reinterpret_cast<Slot>(&SaveCloseUpdate);
    vtbl[25] = reinterpret_cast<Slot>(&SaveSubmitBlobWrite);
    vtbl[26] = reinterpret_cast<Slot>(&SaveSubmitBlobDelete);
    vtbl[27] = reinterpret_cast<Slot>(&SaveSubmitUpdate);
    vtbl[28] = reinterpret_cast<Slot>(&SaveSubmitUpdateAsync);
    vtbl[29] = reinterpret_cast<Slot>(&SaveSubmitUpdateResult);
    vtbl[30] = reinterpret_cast<Slot>(&SaveFilesGetFolderWithUiAsync);
    vtbl[31] = reinterpret_cast<Slot>(&SaveFilesGetFolderWithUiResult);
    vtbl[32] = reinterpret_cast<Slot>(&SaveFilesGetRemainingQuota);
    return vtbl;
}
const std::array<Slot, kGameSaveSlots> kGameSaveVtbl = MakeGameSaveVtbl(std::make_index_sequence<kGameSaveSlots>{});

// {8836FE87} slot 3, the table's only method. The console knows features 0
// to 21 (the public XGameRuntimeFeature values) and has them all; 10,
// XNetworking, depends on its network stack being up, which it is here.
constexpr uint32_t kLastRuntimeFeature = 21;

bool BLACKWALL_GDK_CALLBACK FeatureIsAvailable(void* /*self*/, uint32_t feature) {
    const bool available = feature <= kLastRuntimeFeature;
    if (Trace()) {
        std::fprintf(stderr, "[Blackwall][xgameruntime] XGameRuntimeIsFeatureAvailable(%u) -> %d\n",
                     static_cast<unsigned>(feature), available ? 1 : 0);
    }
    return available;
}

const Slot kFeatureVtbl[] = {
    reinterpret_cast<Slot>(&TableQueryInterface),
    reinterpret_cast<Slot>(&TableAddRef),
    reinterpret_cast<Slot>(&TableRelease),
    reinterpret_cast<Slot>(&FeatureIsAvailable),
};

// {BBFBDCC7} slot 3, the table's only method. There is no service to send
// the event to, so it is accepted and dropped.
XGameResult BLACKWALL_GDK_CALLBACK GameEventWrite(void* /*self*/, XUserHandle user, const char* /*service_config_id*/,
                                                  const char* /*play_session_id*/, const char* event_name,
                                                  const char* /*dimensions_json*/, const char* /*measurements_json*/) {
    const XGameResult hr = user && event_name ? XGR_S_OK : XGR_E_INVALIDARG;
    if (Trace()) {
        std::fprintf(stderr, "[Blackwall][xgameruntime] XGameEventWrite(%s) -> 0x%08X\n",
                     event_name ? event_name : "<null>", static_cast<unsigned>(hr));
    }
    return hr;
}

const Slot kGameEventVtbl[] = {
    reinterpret_cast<Slot>(&TableQueryInterface),
    reinterpret_cast<Slot>(&TableAddRef),
    reinterpret_cast<Slot>(&TableRelease),
    reinterpret_cast<Slot>(&GameEventWrite),
};

// {AF406016}: XPackage. The console object answers seven interface ids with
// one 39-entry table. Three methods are identified, by a title's calls and
// by the console code behind the slot; in the console table 20, 28 and 35
// are one function, as are 21, 29 and 36. The other slots follow the public
// XPackage.h declaration order, which is what the console table is a copy of.
// Four slots are confirmed against a title's calls and are marked as such; the
// rest are placed by that order, so a title that reaches them gets an offline
// answer instead of E_NOTIMPL.
//   11       XPackageGetUserLocale(size, buffer)                       (confirmed)
//   20/28/35 XPackageEnumeratePackages(kind, scope, context, callback)  (confirmed)
//   21/29/36 XPackageRegisterPackageInstalled(queue, ctx, cb, token)   (confirmed)
//   22/30/37 XPackageUnregisterPackageInstalled(token, wait)           (confirmed)
//
// What the offline shim models: one package (the one this runner is running)
// that is fully installed, is not enumerated because a title enumerates to find
// add-on content and there is none, and can be mounted. Nothing can be
// downloaded, so every chunk of any other package answers Unavailable rather
// than Installable. The install-chunk slots answer against that same model:
// the running package's chunk set is already held, so the request completes
// with a finished installation monitor, and any other package is not installed,
// so it answers the documented not-installed code (issue #636).
constexpr int kPackageSlots = 39;

namespace fs = std::filesystem;

// Defined beside the XStore table further down; the XPackage mount result reads
// the same pending payload a completed XAsyncBlock carries.
XGameResult CopyHleAsyncResult(XAsyncBlock* async, size_t buffer_size, void* buffer, size_t* used);

// The public XPackage.h method each slot stands in for. It is documentation and
// the name the unimplemented log prints, so a title that reaches a slot this
// shim does not answer names itself in the trace.
constexpr const char* kPackageSlotNames[kPackageSlots] = {
    "QueryInterface",                                   // 0
    "AddRef",                                           // 1
    "Release",                                          // 2
    "XPackageIsPackagedProcess",                        // 3
    "XPackageGetCurrentProcessPackageIdentifier",       // 4
    "XPackageGetPackageKind",                           // 5
    "XPackageEnumerateFeatures",                        // 6
    "XPackageEnumerateChunkAvailability",               // 7
    "XPackageFindChunkAvailability",                    // 8
    "XPackageEstimateDownloadSize",                     // 9
    "XPackageChangeChunkInstallOrder",                  // 10
    "XPackageGetUserLocale",                            // 11
    "XPackageGetInstallationProgress",                   // 12
    "XPackageCreateInstallationMonitor",                 // 13
    "XPackageUpdateInstallationMonitor",                 // 14
    "XPackageCloseInstallationMonitorHandle",            // 15
    "XPackageRegisterInstallationProgressChanged",       // 16
    "XPackageInstallChunks",                             // 17
    "XPackageInstallChunksAsync",                        // 18
    "XPackageInstallChunksResult",                       // 19
    "XPackageEnumeratePackages",                         // 20
    "XPackageRegisterPackageInstalled",                  // 21
    "XPackageUnregisterPackageInstalled",                // 22
    "XPackageMount",                                     // 23
    "XPackageMountWithUiAsync",                          // 24
    "XPackageMountWithUiResult",                         // 25
    "XPackageCloseMountHandle",                          // 26
    "XPackageGetMountPathSize",                          // 27
    "XPackageEnumeratePackages",                         // 28
    "XPackageRegisterPackageInstalled",                  // 29
    "XPackageUnregisterPackageInstalled",                // 30
    "XPackageGetMountPath",                              // 31
    "XPackageGetWriteStats",                             // 32
    "XPackageUninstallChunks",                           // 33
    "XPackageUninstallPackage",                          // 34
    "XPackageEnumeratePackages",                         // 35
    "XPackageRegisterPackageInstalled",                  // 36
    "XPackageUnregisterPackageInstalled",                // 37
    "XPackageUnregisterInstallationProgressChanged",     // 38
};

template <int Index>
XGameResult BLACKWALL_GDK_CALLBACK PackageUnimplemented(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    return LogUnimplemented(kPackageSlotNames[Index], "AF406016", Index, a1, a2, a3);
}

// The package the runner is itself running out of. It is the same identity the
// XStore table answers with, so a title that carries it from one area to the
// other sees one package.
constexpr char kCurrentPackageIdentifier[] = "Blackwall.Title_1.0.0.0_x64__8wekyb3d8bbwe";
// Public XPackageKind: the running title rather than add-on content.
constexpr uint32_t kPackageKindMain = 0;

bool IsCurrentPackage(const char* package_identifier) {
    return package_identifier && std::strcmp(package_identifier, kCurrentPackageIdentifier) == 0;
}

// The metadata the three XPackage enumerations read. The running package is the
// one installed package the offline model carries: it is complete (installing
// false), main-kind, version 1.0.0.0, and its layout carries one feature and a
// small chunk set, all of it Ready because the whole package is installed.
// Enumeration callbacks receive pointers into these static records and must
// copy what they keep, as the console documents.
struct OfflinePackageMetadata {
    const char* identifier;
    XVersion version;
    uint32_t kind;
    const char* display_name;
    const char* description;
    const char* publisher;
    const char* store_id;
    const char* title_id;
    const XPackageFeature* features;
    uint32_t feature_count;
    const XPackageChunkSelector* chunks;
    uint32_t chunk_count;
};

const XPackageFeature kCurrentPackageFeatures[] = {
    {"Game", "Blackwall", "Game", false, 0u, nullptr},
};

const XPackageChunkSelector kCurrentPackageChunks[] = {
    {XPackageChunkSelectorType_Language, 0u, "en-US"},
    {XPackageChunkSelectorType_Tag, 0u, "Game"},
    {XPackageChunkSelectorType_Feature, 0u, "Game"},
    {XPackageChunkSelectorType_ChunkId, 1u, nullptr},
};

const OfflinePackageMetadata& CurrentPackageMetadata() {
    static const OfflinePackageMetadata metadata = [] {
        XVersion version{};
        version.major = 1u;
        OfflinePackageMetadata m{};
        m.identifier = kCurrentPackageIdentifier;
        m.version = version;
        m.kind = XPackageKind_Game;
        m.display_name = "Blackwall";
        m.description = "Blackwall offline package";
        m.publisher = "Blackwall";
        m.store_id = "9BLACKWALL0000";
        m.title_id = "00000000";
        m.features = kCurrentPackageFeatures;
        m.feature_count =
            static_cast<uint32_t>(sizeof(kCurrentPackageFeatures) / sizeof(kCurrentPackageFeatures[0]));
        m.chunks = kCurrentPackageChunks;
        m.chunk_count =
            static_cast<uint32_t>(sizeof(kCurrentPackageChunks) / sizeof(kCurrentPackageChunks[0]));
        return m;
    }();
    return metadata;
}

// Every mount and monitor the guest asks for, so the handles it passes back
// resolve and a released handle stops resolving.
struct PackageMountRecord {
    std::string identifier;
    std::string path;
};

std::mutex g_package_mutex;
std::map<uint64_t, PackageMountRecord> g_package_mounts;
std::map<uint64_t, std::string> g_package_monitors;
std::atomic<uint64_t> g_next_package_mount{0x5041434B00000001ull};
std::atomic<uint64_t> g_next_package_monitor{1};
std::atomic<uint64_t> g_package_progress_tokens{0};

// The environment value a name carries, or an empty string when it is unset.
std::string EnvironmentValue(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? value : "";
}

// The synthetic directory a mount falls back to when no package drive or
// package root was published: a runner-owned tree beside the working
// directory, named after the package. Nothing is read from it, and no retail
// path is derived, so the answer is the same on every host.
std::string SyntheticMountDirectory(const std::string& identifier) {
    std::error_code ec;
    const fs::path root = fs::path("packages") / identifier;
    const fs::path absolute = fs::absolute(root, ec);
    return (ec ? root : absolute).string();
}

// The directory a mount answers with. The running package mounts at the
// content root the boot published: the mapped package drive's root when a
// drive was mapped (BLACKWALL_PACKAGE_DRIVE), else the absolute package
// folder (BLACKWALL_PACKAGE_ROOT). With neither published, a shim call
// outside a boot, the synthetic packages/<identifier> directory stands in.
// Any other identifier is not an installed package: OpenMount refuses it
// with the not-installed code before this is called, and a direct call keeps
// the synthetic directory answer.
std::string MountPathFor(const std::string& identifier) {
    if (IsCurrentPackage(identifier.c_str())) {
        const std::string content_root = vfs::ResolvePackageContentRoot(
            EnvironmentValue("BLACKWALL_PACKAGE_DRIVE"),
            EnvironmentValue("BLACKWALL_PACKAGE_ROOT"));
        if (!content_root.empty()) return content_root;
    }
    return SyntheticMountDirectory(identifier);
}

// Slot 3. The runner always acts as a packaged process: it has an installation
// identity it can report through slot 4.
XGameResult BLACKWALL_GDK_CALLBACK PackageIsPackagedProcess(void* /*self*/, bool* is_packaged) {
    if (!is_packaged) return XGR_E_POINTER;
    *is_packaged = true;
    return XGR_S_OK;
}

// Slot 4.
XGameResult BLACKWALL_GDK_CALLBACK PackageGetCurrentProcessPackageIdentifier(void* /*self*/, size_t size,
                                                                              char* identifier) {
    if (!identifier) return XGR_E_POINTER;
    const size_t needed = sizeof(kCurrentPackageIdentifier);
    if (size < needed) return kInsufficientBuffer;
    std::memcpy(identifier, kCurrentPackageIdentifier, needed);
    return XGR_S_OK;
}

// Slot 5. Only the running package exists, and it is the main one.
XGameResult BLACKWALL_GDK_CALLBACK PackageGetPackageKind(void* /*self*/, const char* identifier,
                                                          uint32_t* kind) {
    if (!identifier || !kind) return XGR_E_POINTER;
    if (!IsCurrentPackage(identifier)) return XGR_E_INVALIDARG;
    *kind = kPackageKindMain;
    return XGR_S_OK;
}

// Slot 6. The features the running package's metadata carries are handed to
// the callback one at a time; a false return stops the enumeration early.
XGameResult BLACKWALL_GDK_CALLBACK PackageEnumerateFeatures(void* /*self*/, const char* identifier,
                                                             void* context, void* callback) {
    if (!callback) return XGR_E_INVALIDARG;
    if (identifier && !IsCurrentPackage(identifier)) return XGR_E_INVALIDARG;
    const OfflinePackageMetadata& metadata = CurrentPackageMetadata();
    const auto invoke = reinterpret_cast<XPackageFeatureEnumerationCallback>(callback);
    for (uint32_t i = 0; i < metadata.feature_count; ++i) {
        if (!invoke(context, &metadata.features[i])) break;
    }
    return XGR_S_OK;
}

// Slots 7, 8 and 9: chunk availability, the single-chunk answer and the
// download estimate. The running package is installed, so its chunks are Ready
// and there is nothing to download; any other package cannot be downloaded at
// all, which is Unavailable rather than Installable because no store answers
// here. With no selectors the enumeration walks the package metadata's chunk
// list; with selectors it answers each one as Ready for the installed package.
XGameResult BLACKWALL_GDK_CALLBACK PackageEnumerateChunkAvailability(void* /*self*/, const char* identifier,
                                                                    uint32_t selector_count,
                                                                    const void* selectors, void* context,
                                                                    void* callback) {
    if (!callback) return XGR_E_INVALIDARG;
    if (identifier && !IsCurrentPackage(identifier)) return XGR_E_INVALIDARG;
    const auto invoke = reinterpret_cast<XPackageChunkAvailabilityCallback>(callback);
    if (selector_count == 0u || selectors == nullptr) {
        const OfflinePackageMetadata& metadata = CurrentPackageMetadata();
        for (uint32_t i = 0; i < metadata.chunk_count; ++i) {
            if (!invoke(context, &metadata.chunks[i], XPackageChunkAvailability_Ready)) break;
        }
        return XGR_S_OK;
    }
    const auto* list = static_cast<const XPackageChunkSelector*>(selectors);
    for (uint32_t i = 0; i < selector_count; ++i) {
        if (!invoke(context, &list[i], XPackageChunkAvailability_Ready)) break;
    }
    return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK PackageFindChunkAvailability(void* /*self*/, const char* identifier,
                                                                uint32_t selector_count, const void* selectors,
                                                                uint32_t* availability) {
    if (!availability) return XGR_E_POINTER;
    if (!identifier || (selector_count > 0 && !selectors)) return XGR_E_INVALIDARG;
    *availability = IsCurrentPackage(identifier) ? XPackageChunkAvailability_Ready
                                                 : XPackageChunkAvailability_Unavailable;
    if (Trace()) {
        std::fprintf(stderr,
                     "[Blackwall][xgameruntime] XPackageFindChunkAvailability(%s, %u selector(s)) -> 0x%08X "
                     "(availability=%u)\n",
                     identifier, static_cast<unsigned>(selector_count), 0u, *availability);
    }
    return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK PackageEstimateDownloadSize(void* /*self*/, const char* identifier,
                                                               uint32_t /*selector_count*/,
                                                               const void* /*selectors*/, uint64_t* download_size,
                                                               void* /*future_selectors*/) {
    if (!download_size) return XGR_E_POINTER;
    if (!identifier) return XGR_E_INVALIDARG;
    if (!IsCurrentPackage(identifier)) return XGR_E_INVALIDARG;
    *download_size = 0;  // installed: there is nothing left to download
    return XGR_S_OK;
}

// Slot 10. Nothing is pending, so there is no order to change.
XGameResult BLACKWALL_GDK_CALLBACK PackageChangeChunkInstallOrder(void* /*self*/, const char* identifier,
                                                                  uint32_t /*selector_count*/,
                                                                  const void* /*selectors*/) {
    return identifier && IsCurrentPackage(identifier) ? XGR_S_OK : XGR_E_INVALIDARG;
}

// Slots 12 to 16 and 38: the installation monitor. The whole package is
// installed, so a monitor is launchable on its first read and its byte and
// chunk counters are equal.
void FillInstallationProgress(XPackageInstallationProgress* progress) {
    std::memset(progress, 0, sizeof(*progress));
    progress->totalChunks = 1;
    progress->installedChunks = 1;
    progress->launchable = 1;
}

// One monitor record per handle, shared by the monitor creation slot and the
// install-chunk slots so an install hands back a handle the progress, update,
// registration and close slots all accept.
XGameResult RegisterInstallationMonitor(const char* identifier, uint64_t* monitor) {
    if (!identifier || !*identifier) return XGR_E_INVALIDARG;
    const uint64_t handle = g_next_package_monitor.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_package_mutex);
        g_package_monitors[handle] = identifier;
    }
    *monitor = handle;
    return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK PackageCreateInstallationMonitor(void* /*self*/, const char* identifier,
                                                                    uint32_t /*selector_count*/,
                                                                    const void* /*selectors*/,
                                                                    uint32_t /*minimum_update_interval_ms*/,
                                                                    XTaskQueueHandle /*queue*/,
                                                                    uint64_t* monitor) {
    if (!monitor) return XGR_E_POINTER;
    *monitor = 0;
    return RegisterInstallationMonitor(identifier, monitor);
}

bool MonitorExists(uint64_t monitor) {
    std::lock_guard<std::mutex> lock(g_package_mutex);
    return g_package_monitors.find(monitor) != g_package_monitors.end();
}

XGameResult BLACKWALL_GDK_CALLBACK PackageGetInstallationProgress(void* /*self*/, uint64_t monitor,
                                                                  XPackageInstallationProgress* progress) {
    if (!progress) return XGR_E_POINTER;
    if (!MonitorExists(monitor)) return XGR_E_HANDLE;
    FillInstallationProgress(progress);
    return XGR_S_OK;
}

// The install state cannot change offline, so a refresh is accepted and
// changes nothing.
XGameResult BLACKWALL_GDK_CALLBACK PackageUpdateInstallationMonitor(void* /*self*/, uint64_t monitor) {
    return MonitorExists(monitor) ? XGR_S_OK : XGR_E_HANDLE;
}

bool BLACKWALL_GDK_CALLBACK PackageCloseInstallationMonitorHandle(void* /*self*/, uint64_t monitor) {
    std::lock_guard<std::mutex> lock(g_package_mutex);
    return g_package_monitors.erase(monitor) != 0;
}

// The progress never changes, so the callback is never invoked; the
// registration only hands out a token.
XGameResult BLACKWALL_GDK_CALLBACK PackageRegisterInstallationProgressChanged(void* /*self*/, uint64_t monitor,
                                                                            XTaskQueueHandle /*queue*/,
                                                                            void* /*context*/, void* callback,
                                                                            XTaskQueueRegistrationToken* token) {
    if (!callback || !token) return XGR_E_INVALIDARG;
    if (!MonitorExists(monitor)) return XGR_E_HANDLE;
    token->token = g_package_progress_tokens.fetch_add(1, std::memory_order_relaxed) + 1;
    return XGR_S_OK;
}

bool BLACKWALL_GDK_CALLBACK PackageUnregisterInstallationProgressChanged(void* /*self*/,
                                                                        XTaskQueueRegistrationToken token,
                                                                        bool /*wait*/) {
    return token.token != 0 && token.token <= g_package_progress_tokens.load(std::memory_order_relaxed);
}

// Slots 17 to 19: install chunks, its async pair and the result that reads the
// async back. The offline model holds one chunk set, the running package's,
// and it is already installed, so an install against it completes at once with
// a monitor whose first read is complete and launchable; nothing is downloaded
// and no other package exists, so an install for any other identifier completes
// with the documented not-installed result and hands back no monitor.
XGameResult InstallOfflineChunks(const char* identifier, uint64_t* monitor) {
    *monitor = 0;
    if (!IsCurrentPackage(identifier)) return XGR_E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER;
    return RegisterInstallationMonitor(identifier, monitor);
}

XGameResult BLACKWALL_GDK_CALLBACK PackageInstallChunks(void* /*self*/, const char* identifier,
                                                         uint32_t selector_count,
                                                         const XPackageChunkSelector* selectors,
                                                         uint32_t /*minimum_update_interval_ms*/,
                                                         bool /*suppress_user_confirmation*/,
                                                         XTaskQueueHandle /*queue*/, uint64_t* monitor) {
    if (!monitor) return XGR_E_POINTER;
    *monitor = 0;
    if (!identifier || !*identifier || (selector_count > 0 && !selectors)) return XGR_E_INVALIDARG;
    const XGameResult hr = InstallOfflineChunks(identifier, monitor);
    if (Trace()) {
        std::fprintf(stderr,
                     "[Blackwall][xgameruntime] XPackageInstallChunks(%s, %u selector(s)) -> 0x%08X "
                     "(handle=%llu)\n",
                     identifier, static_cast<unsigned>(selector_count), static_cast<unsigned>(hr),
                     static_cast<unsigned long long>(*monitor));
    }
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK PackageInstallChunksAsync(void* /*self*/, const char* identifier,
                                                              uint32_t selector_count,
                                                              const XPackageChunkSelector* selectors,
                                                              uint32_t /*minimum_update_interval_ms*/,
                                                              bool /*suppress_user_confirmation*/,
                                                              XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    if (!identifier || !*identifier || (selector_count > 0 && !selectors)) return XGR_E_INVALIDARG;
    const std::string package(identifier);
    return ::xgr::BeginHleAsync(async, [package](::xgr::HleAsyncState* st) {
        uint64_t monitor = 0;
        const XGameResult hr = InstallOfflineChunks(package.c_str(), &monitor);
        st->result_payload.resize(hr == XGR_S_OK ? sizeof(monitor) : 0);
        if (hr == XGR_S_OK) std::memcpy(st->result_payload.data(), &monitor, sizeof(monitor));
        ::xgr::CompleteHleAsync(st, hr, st->result_payload.size());
    });
}

XGameResult BLACKWALL_GDK_CALLBACK PackageInstallChunksResult(void* /*self*/, XAsyncBlock* async,
                                                               uint64_t* monitor) {
    if (!async || !monitor) return XGR_E_INVALIDARG;
    *monitor = 0;
    size_t used = 0;
    return CopyHleAsyncResult(async, sizeof(*monitor), monitor, &used);
}

// Slots 23 to 27 and 31: mount. Mounting an installation that is already on
// the disk is a lookup, so both the deprecated synchronous mount and the async
// one return a handle the first time they are asked. The running package is
// the only installation in the offline model: any other identifier is refused
// with the documented not-installed code and hands back no handle.
XGameResult OpenMount(const char* identifier, uint64_t* mount) {
    if (!mount) return XGR_E_POINTER;
    *mount = 0;
    if (!identifier || !*identifier) return XGR_E_INVALIDARG;
    if (!IsCurrentPackage(identifier)) return XGR_E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER;
    PackageMountRecord record;
    record.identifier = identifier;
    record.path = MountPathFor(record.identifier);
    const uint64_t handle = g_next_package_mount.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_package_mutex);
        g_package_mounts[handle] = std::move(record);
    }
    *mount = handle;
    return XGR_S_OK;
}

bool MountPath(uint64_t mount, std::string* path) {
    std::lock_guard<std::mutex> lock(g_package_mutex);
    const auto it = g_package_mounts.find(mount);
    if (it == g_package_mounts.end()) return false;
    if (path) *path = it->second.path;
    return true;
}

XGameResult BLACKWALL_GDK_CALLBACK PackageMount(void* /*self*/, const char* identifier, uint64_t* mount) {
    const XGameResult hr = OpenMount(identifier, mount);
    if (Trace()) {
        std::fprintf(stderr, "[Blackwall][xgameruntime] XPackageMount(%s) -> 0x%08X (handle=%llu)\n",
                     identifier ? identifier : "<null>", static_cast<unsigned>(hr),
                     static_cast<unsigned long long>(mount ? *mount : 0ull));
    }
    return hr;
}

XGameResult BLACKWALL_GDK_CALLBACK PackageMountWithUiAsync(void* /*self*/, const char* identifier,
                                                           XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    if (!identifier || !*identifier) return XGR_E_INVALIDARG;
    const std::string package(identifier);
    return ::xgr::BeginHleAsync(async, [package](::xgr::HleAsyncState* st) {
        uint64_t handle = 0;
        const XGameResult hr = OpenMount(package.c_str(), &handle);
        st->result_payload.resize(hr == XGR_S_OK ? sizeof(handle) : 0);
        if (hr == XGR_S_OK) std::memcpy(st->result_payload.data(), &handle, sizeof(handle));
        ::xgr::CompleteHleAsync(st, hr, st->result_payload.size());
    });
}

XGameResult BLACKWALL_GDK_CALLBACK PackageMountWithUiResult(void* /*self*/, XAsyncBlock* async, uint64_t* mount) {
    if (!async || !mount) return XGR_E_INVALIDARG;
    *mount = 0;
    size_t used = 0;
    return CopyHleAsyncResult(async, sizeof(*mount), mount, &used);
}

bool BLACKWALL_GDK_CALLBACK PackageCloseMountHandle(void* /*self*/, uint64_t mount) {
    std::lock_guard<std::mutex> lock(g_package_mutex);
    return g_package_mounts.erase(mount) != 0;
}

XGameResult BLACKWALL_GDK_CALLBACK PackageGetMountPathSize(void* /*self*/, uint64_t mount, size_t* size) {
    if (!size) return XGR_E_POINTER;
    std::string path;
    if (!MountPath(mount, &path)) return XGR_E_HANDLE;
    *size = path.size() + 1;
    return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK PackageGetMountPath(void* /*self*/, uint64_t mount, size_t size, char* path,
                                                       size_t* used) {
    if (!path) return XGR_E_POINTER;
    std::string mounted;
    if (!MountPath(mount, &mounted)) return XGR_E_HANDLE;
    const size_t needed = mounted.size() + 1;
    if (used) *used = needed;
    if (size < needed) return kInsufficientBuffer;
    std::memcpy(path, mounted.c_str(), needed);
    return XGR_S_OK;
}

// Slot 32. The shim reads no guest output stream, so nothing has been written
// on the package's behalf and every figure is zero.
XGameResult BLACKWALL_GDK_CALLBACK PackageGetWriteStats(void* /*self*/, XPackageWriteStats* stats) {
    if (!stats) return XGR_E_POINTER;
    std::memset(stats, 0, sizeof(*stats));
    return XGR_S_OK;
}

// Slots 33 and 34: uninstall chunks and uninstall package. The only installation
// on disk is the running title package, and every chunk it holds is needed for
// it to function, so neither call removes anything. A chunk selector that names
// only the integer chunk id is refused with E_INVALIDARG, as the public XPackage
// documentation states; a tag, language or feature selector needs its name
// string, which sits at the same offset as the tag in the selector layout this
// shim models; any other identifier is a package that is not installed.
// Uninstalling the running package itself answers the documented false,
// because the package is in use.
bool ValidUninstallSelector(const XPackageChunkSelector& selector) {
    switch (selector.type) {
        case XPackageChunkSelectorType_Language:
        case XPackageChunkSelectorType_Feature:
        case XPackageChunkSelectorType_Tag:
            return selector.tag && *selector.tag;
        case XPackageChunkSelectorType_ChunkId:
        default:
            return false;
    }
}

XGameResult BLACKWALL_GDK_CALLBACK PackageUninstallChunks(void* /*self*/, const char* identifier,
                                                           uint32_t selector_count,
                                                           const XPackageChunkSelector* selectors) {
    if (!identifier || !*identifier || (selector_count > 0 && !selectors)) return XGR_E_INVALIDARG;
    for (uint32_t i = 0; i < selector_count; ++i) {
        if (!ValidUninstallSelector(selectors[i])) return XGR_E_INVALIDARG;
    }
    if (!IsCurrentPackage(identifier)) return XGR_E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER;
    if (Trace()) {
        std::fprintf(stderr,
                     "[Blackwall][xgameruntime] XPackageUninstallChunks(%s, %u selector(s)) -> 0x%08X "
                     "(running package: nothing removed)\n",
                     identifier, static_cast<unsigned>(selector_count), 0u);
    }
    return XGR_S_OK;
}

bool BLACKWALL_GDK_CALLBACK PackageUninstallPackage(void* /*self*/, const char* identifier) {
    if (Trace()) {
        std::fprintf(stderr,
                     "[Blackwall][xgameruntime] XPackageUninstallPackage(%s) -> false "
                     "(the running package is in use)\n",
                     identifier ? identifier : "<null>");
    }
    return false;
}

XGameResult BLACKWALL_GDK_CALLBACK PackageGetUserLocale(void* /*self*/, size_t size, char* locale) {
    const XGameResult hr = XPackageGetUserLocale(size, locale);
    if (Trace()) {
        std::fprintf(stderr, "[Blackwall][xgameruntime] XPackageGetUserLocale -> 0x%08X (%s)\n",
                     static_cast<unsigned>(hr), hr == XGR_S_OK ? locale : "");
    }
    return hr;
}

// The offline package model's enumeration. A Game enumeration is answered from
// the running package's metadata for every scope (the package is always its
// own only, related and publisher match); a Content or PublisherContent
// enumeration has no packages here. The callback's false return stops early.
XGameResult BLACKWALL_GDK_CALLBACK PackageEnumeratePackages(void* /*self*/, uint32_t kind, uint32_t scope,
                                                            void* context, void* callback) {
    if (!callback) return XGR_E_INVALIDARG;
    const OfflinePackageMetadata& metadata = CurrentPackageMetadata();
    uint32_t enumerated = 0u;
    if (kind == static_cast<uint32_t>(XPackageKind_Game)) {
        XPackageDetails details{};
        details.packageIdentifier = metadata.identifier;
        details.version = metadata.version;
        details.kind = metadata.kind;
        details.displayName = metadata.display_name;
        details.description = metadata.description;
        details.publisher = metadata.publisher;
        details.storeId = metadata.store_id;
        details.installing = false;
        details.index = 0u;
        details.count = 1u;
        details.ageRestricted = false;
        details.titleID = metadata.title_id;
        const auto invoke = reinterpret_cast<XPackageEnumerationCallback>(callback);
        invoke(context, &details);
        enumerated = 1u;
    }
    if (Trace()) {
        std::fprintf(stderr,
                     "[Blackwall][xgameruntime] XPackageEnumeratePackages(kind=%u, scope=%u) -> %u package(s)\n",
                     static_cast<unsigned>(kind), static_cast<unsigned>(scope),
                     static_cast<unsigned>(enumerated));
    }
    return XGR_S_OK;
}

// Nothing is ever installed while the title runs, so the callback is never
// invoked; the registration only hands out a token.
std::atomic<uint64_t> g_package_installed_tokens{0};

XGameResult BLACKWALL_GDK_CALLBACK PackageRegisterPackageInstalled(void* /*self*/, XTaskQueueHandle /*queue*/,
                                                                   void* /*context*/, void* callback,
                                                                   XTaskQueueRegistrationToken* token) {
    if (!callback || !token) return XGR_E_INVALIDARG;
    token->token = g_package_installed_tokens.fetch_add(1, std::memory_order_relaxed) + 1;
    return XGR_S_OK;
}

bool BLACKWALL_GDK_CALLBACK PackageUnregisterPackageInstalled(void* /*self*/, XTaskQueueRegistrationToken token,
                                                            bool /*wait*/) {
    return token.token != 0 && token.token <= g_package_installed_tokens.load(std::memory_order_relaxed);
}

template <size_t... I>
std::array<Slot, kPackageSlots> MakePackageVtbl(std::index_sequence<I...>) {
    std::array<Slot, kPackageSlots> vtbl = {reinterpret_cast<Slot>(&PackageUnimplemented<static_cast<int>(I)>)...};
    vtbl[0] = reinterpret_cast<Slot>(&TableQueryInterface);
    vtbl[1] = reinterpret_cast<Slot>(&TableAddRef);
    vtbl[2] = reinterpret_cast<Slot>(&TableRelease);
    vtbl[3] = reinterpret_cast<Slot>(&PackageIsPackagedProcess);
    vtbl[4] = reinterpret_cast<Slot>(&PackageGetCurrentProcessPackageIdentifier);
    vtbl[5] = reinterpret_cast<Slot>(&PackageGetPackageKind);
    vtbl[6] = reinterpret_cast<Slot>(&PackageEnumerateFeatures);
    vtbl[7] = reinterpret_cast<Slot>(&PackageEnumerateChunkAvailability);
    vtbl[8] = reinterpret_cast<Slot>(&PackageFindChunkAvailability);
    vtbl[9] = reinterpret_cast<Slot>(&PackageEstimateDownloadSize);
    vtbl[10] = reinterpret_cast<Slot>(&PackageChangeChunkInstallOrder);
    vtbl[11] = reinterpret_cast<Slot>(&PackageGetUserLocale);
    vtbl[12] = reinterpret_cast<Slot>(&PackageGetInstallationProgress);
    vtbl[13] = reinterpret_cast<Slot>(&PackageCreateInstallationMonitor);
    vtbl[14] = reinterpret_cast<Slot>(&PackageUpdateInstallationMonitor);
    vtbl[15] = reinterpret_cast<Slot>(&PackageCloseInstallationMonitorHandle);
    vtbl[16] = reinterpret_cast<Slot>(&PackageRegisterInstallationProgressChanged);
    vtbl[17] = reinterpret_cast<Slot>(&PackageInstallChunks);
    vtbl[18] = reinterpret_cast<Slot>(&PackageInstallChunksAsync);
    vtbl[19] = reinterpret_cast<Slot>(&PackageInstallChunksResult);
    for (int slot : {20, 28, 35}) vtbl[slot] = reinterpret_cast<Slot>(&PackageEnumeratePackages);
    for (int slot : {21, 29, 36}) vtbl[slot] = reinterpret_cast<Slot>(&PackageRegisterPackageInstalled);
    for (int slot : {22, 30, 37}) vtbl[slot] = reinterpret_cast<Slot>(&PackageUnregisterPackageInstalled);
    vtbl[23] = reinterpret_cast<Slot>(&PackageMount);
    vtbl[24] = reinterpret_cast<Slot>(&PackageMountWithUiAsync);
    vtbl[25] = reinterpret_cast<Slot>(&PackageMountWithUiResult);
    vtbl[26] = reinterpret_cast<Slot>(&PackageCloseMountHandle);
    vtbl[27] = reinterpret_cast<Slot>(&PackageGetMountPathSize);
    vtbl[31] = reinterpret_cast<Slot>(&PackageGetMountPath);
    vtbl[32] = reinterpret_cast<Slot>(&PackageGetWriteStats);
    vtbl[33] = reinterpret_cast<Slot>(&PackageUninstallChunks);
    vtbl[34] = reinterpret_cast<Slot>(&PackageUninstallPackage);
    vtbl[38] = reinterpret_cast<Slot>(&PackageUnregisterInstallationProgressChanged);
    return vtbl;
}
const std::array<Slot, kPackageSlots> kPackageVtbl = MakePackageVtbl(std::make_index_sequence<kPackageSlots>{});

// The earlier XPackage interface the title asks by at start-up answers a
// different slot order than the latest one, and a bigger table. A title call
// proves the order differs: after the package QueryInterface call it names,
// slot 4 takes (self, &iid, &out), a QueryInterface shape, and the result
// releases through slot 2. A scan of every title call site that queries this
// pair (eighteen of them) shows slots 3-7, 9, 12, 14, 16-19, 25, 26, 34, 37,
// 38 and 39 in use, so the table is forty entries: handing the latest
// thirty-nine-entry table to the slot-39 call read past its end and the
// title called the garbage pointer.
//
// The slot names follow the public declaration order of the earlier
// XPackage.h as this tree reconstructs it, the way kPackageSlotNames does for
// the latest table. The title-confirmed anchors are IUnknown at slots 0 to 2,
// slot 4 as the re-query method (the title's call takes its &iid and &out
// shape), and slot 39 as XPackageEnumeratePackages (the title's call carries
// its kind, scope, context and callback shape). The other slots follow this
// ordering assumption: the latest order with
// XPackageGetCurrentProcessPackageIdentifier ahead of
// XPackageIsPackagedProcess and one more slot for the re-query, which shifts
// latest slot 5 and up by one (latest 5 GetPackageKind at 6 through latest 34
// UninstallPackage at 35). Applied literally, that rule would put
// XPackageEnumeratePackages at 36 and
// XPackageUnregisterInstallationProgressChanged at 39, so the tail is
// rearranged around the confirmed slot 39: XPackageEnumeratePackages sits at
// 39 (its latest-order position at 36 is freed),
// XPackageUnregisterInstallationProgressChanged takes that freed slot 36, and
// slots 37 and 38 keep XPackageRegisterPackageInstalled and
// XPackageUnregisterPackageInstalled where the shift rule places them
// (latest 36 and 37). Only slots 4 and 39 are confirmed against a title's
// calls; every other slot is the same class of placement as the latest
// table's unconfirmed slots.
//
// Each slot whose name has a handler on the latest table answers through
// that handler, so both tables serve one offline package model: the identity
// queries, features, chunk availability, the download estimate and install
// order, the user locale, the installation monitor and its progress
// registration, the install-chunk slots, package enumeration and install
// notifications, the mount shapes, the mount path, the write stats, the
// uninstall slots and the progress-changed unregistration. An unmapped slot
// names itself in the trace, in this interface's own slot numbering, instead
// of corrupting the caller's stack.
constexpr int kPackageEarlierSlots = 40;

constexpr const char* kPackageEarlierSlotNames[kPackageEarlierSlots] = {
    "QueryInterface",                                // 0
    "AddRef",                                        // 1
    "Release",                                       // 2
    "XPackageGetCurrentProcessPackageIdentifier",    // 3  (reached)
    "QueryInterface",                                // 4  (confirmed shape: (&iid, &out))
    "XPackageIsPackagedProcess",                     // 5  (reached)
    "XPackageGetPackageKind",                        // 6  (reached)
    "XPackageEnumerateFeatures",                     // 7  (reached)
    "XPackageEnumerateChunkAvailability",            // 8
    "XPackageFindChunkAvailability",                 // 9  (reached)
    "XPackageEstimateDownloadSize",                  // 10
    "XPackageChangeChunkInstallOrder",               // 11
    "XPackageGetUserLocale",                         // 12 (reached)
    "XPackageGetInstallationProgress",               // 13
    "XPackageCreateInstallationMonitor",             // 14 (reached)
    "XPackageUpdateInstallationMonitor",             // 15
    "XPackageCloseInstallationMonitorHandle",        // 16 (reached)
    "XPackageRegisterInstallationProgressChanged",   // 17 (reached)
    "XPackageInstallChunks",                         // 18 (reached)
    "XPackageInstallChunksAsync",                    // 19 (reached)
    "XPackageInstallChunksResult",                   // 20
    "XPackageEnumeratePackages",                     // 21
    "XPackageRegisterPackageInstalled",              // 22
    "XPackageUnregisterPackageInstalled",            // 23
    "XPackageMount",                                 // 24
    "XPackageMountWithUiAsync",                      // 25 (reached)
    "XPackageMountWithUiResult",                     // 26 (reached)
    "XPackageCloseMountHandle",                      // 27
    "XPackageGetMountPathSize",                      // 28
    "XPackageEnumeratePackages",                     // 29
    "XPackageRegisterPackageInstalled",              // 30
    "XPackageUnregisterPackageInstalled",            // 31
    "XPackageGetMountPath",                          // 32
    "XPackageGetWriteStats",                         // 33
    "XPackageUninstallChunks",                       // 34 (reached)
    "XPackageUninstallPackage",                      // 35
    "XPackageUnregisterInstallationProgressChanged", // 36 (tail rearrangement: shifted rule put it at 39)
    "XPackageRegisterPackageInstalled",              // 37 (reached)
    "XPackageUnregisterPackageInstalled",            // 38 (reached)
    "XPackageEnumeratePackages",                     // 39 (confirmed shape: kind, scope, context, callback; shifted rule put it at 36)
};

template <int Index>
XGameResult BLACKWALL_GDK_CALLBACK PackageEarlierUnimplemented(void* /*self*/, uintptr_t a1, uintptr_t a2,
                                                                uintptr_t a3) {
    return LogUnimplemented(kPackageEarlierSlotNames[Index], "0B9D556E", Index, a1, a2, a3);
}

template <size_t... I>
std::array<Slot, kPackageEarlierSlots> MakePackageEarlierVtbl(std::index_sequence<I...>) {
    std::array<Slot, kPackageEarlierSlots> vtbl = {
        reinterpret_cast<Slot>(&PackageEarlierUnimplemented<static_cast<int>(I)>)...};
    vtbl[0] = reinterpret_cast<Slot>(&TableQueryInterface);
    vtbl[1] = reinterpret_cast<Slot>(&TableAddRef);
    vtbl[2] = reinterpret_cast<Slot>(&TableRelease);
    vtbl[3] = reinterpret_cast<Slot>(&PackageGetCurrentProcessPackageIdentifier);
    // Slot 4 of the earlier header is its re-query method: same (self, &iid,
    // &out) shape as slot 0, answered by the same QueryInterface handler, so
    // the id it asks for lands on the table of that interface.
    vtbl[4] = reinterpret_cast<Slot>(&TableQueryInterface);
    vtbl[5] = reinterpret_cast<Slot>(&PackageIsPackagedProcess);
    vtbl[6] = reinterpret_cast<Slot>(&PackageGetPackageKind);
    vtbl[7] = reinterpret_cast<Slot>(&PackageEnumerateFeatures);
    vtbl[8] = reinterpret_cast<Slot>(&PackageEnumerateChunkAvailability);
    vtbl[9] = reinterpret_cast<Slot>(&PackageFindChunkAvailability);
    vtbl[10] = reinterpret_cast<Slot>(&PackageEstimateDownloadSize);
    vtbl[11] = reinterpret_cast<Slot>(&PackageChangeChunkInstallOrder);
    vtbl[12] = reinterpret_cast<Slot>(&PackageGetUserLocale);
    vtbl[13] = reinterpret_cast<Slot>(&PackageGetInstallationProgress);
    vtbl[14] = reinterpret_cast<Slot>(&PackageCreateInstallationMonitor);
    vtbl[15] = reinterpret_cast<Slot>(&PackageUpdateInstallationMonitor);
    vtbl[16] = reinterpret_cast<Slot>(&PackageCloseInstallationMonitorHandle);
    vtbl[17] = reinterpret_cast<Slot>(&PackageRegisterInstallationProgressChanged);
    // 18 to 20: install chunks, its async pair and the result that reads it
    // back, answered from the same offline package model as the latest table.
    vtbl[18] = reinterpret_cast<Slot>(&PackageInstallChunks);
    vtbl[19] = reinterpret_cast<Slot>(&PackageInstallChunksAsync);
    vtbl[20] = reinterpret_cast<Slot>(&PackageInstallChunksResult);
    vtbl[21] = reinterpret_cast<Slot>(&PackageEnumeratePackages);
    vtbl[22] = reinterpret_cast<Slot>(&PackageRegisterPackageInstalled);
    vtbl[23] = reinterpret_cast<Slot>(&PackageUnregisterPackageInstalled);
    vtbl[24] = reinterpret_cast<Slot>(&PackageMount);
    vtbl[25] = reinterpret_cast<Slot>(&PackageMountWithUiAsync);
    vtbl[26] = reinterpret_cast<Slot>(&PackageMountWithUiResult);
    vtbl[27] = reinterpret_cast<Slot>(&PackageCloseMountHandle);
    vtbl[28] = reinterpret_cast<Slot>(&PackageGetMountPathSize);
    vtbl[29] = reinterpret_cast<Slot>(&PackageEnumeratePackages);
    vtbl[30] = reinterpret_cast<Slot>(&PackageRegisterPackageInstalled);
    vtbl[31] = reinterpret_cast<Slot>(&PackageUnregisterPackageInstalled);
    vtbl[32] = reinterpret_cast<Slot>(&PackageGetMountPath);
    vtbl[33] = reinterpret_cast<Slot>(&PackageGetWriteStats);
    // 34 and 35: uninstalling chunks or the package, answered the same way as
    // the latest table: nothing is removed and the running package is in use.
    vtbl[34] = reinterpret_cast<Slot>(&PackageUninstallChunks);
    vtbl[35] = reinterpret_cast<Slot>(&PackageUninstallPackage);
    vtbl[36] = reinterpret_cast<Slot>(&PackageUnregisterInstallationProgressChanged);
    // The title's slot-39 call carries (kind, scope, context, callback), the
    // XPackageEnumeratePackages shape. E_NOTIMPL here left the title's package
    // count unset and a later init check failed on it, so the slot answers the
    // same offline enumerate the latest table gives: no packages, S_OK.
    vtbl[37] = reinterpret_cast<Slot>(&PackageRegisterPackageInstalled);
    vtbl[38] = reinterpret_cast<Slot>(&PackageUnregisterPackageInstalled);
    vtbl[39] = reinterpret_cast<Slot>(&PackageEnumeratePackages);
    return vtbl;
}
const std::array<Slot, kPackageEarlierSlots> kPackageEarlierVtbl =
    MakePackageEarlierVtbl(std::make_index_sequence<kPackageEarlierSlots>{});

// ===========================================================================
// XNetworking ({37E56907-2F10-41E8-B72F-36EDB185331A})
//
// The shim reports a network that is up and unrestricted, with no cap of its
// own and no certificate to verify, because the socket transport behind it is a
// host socket the title opens itself. Two method shapes (slots 5, 6, 7, 15, 16
// and 17) were read from a title's calls and are marked as such; the rest are
// placed so the area has no slot left answering E_NOTIMPL.
// ===========================================================================
constexpr Guid kApiNetwork = {0x37E56907u, 0x2F10u, 0x41E8u, {0xB7, 0x2F, 0x36, 0xED, 0xB1, 0x85, 0x33, 0x1A}};
// Interface id a title built against a later GDK asks this API for.
constexpr Guid kIidNetworkLater = {0xBF2346B2u, 0x39AFu, 0x4658u, {0xB5, 0xEA, 0x44, 0x71, 0x3C, 0x7E, 0x83, 0xB3}};
constexpr int kNetworkSlots = 24;

constexpr const char* kNetworkSlotNames[kNetworkSlots] = {
    "QueryInterface",                                   // 0
    "AddRef",                                           // 1
    "Release",                                          // 2
    "XNetworkingInitialize",                            // 3  (confirmed shape)
    "XNetworkingUninitialize",                          // 4  (confirmed shape)
    "XNetworkingQueryPreferredLocalUdpMultiplayerPort",  // 5  (confirmed shape)
    "XNetworkingRegisterConnectivityLevelChanged",       // 6  (confirmed shape)
    "XNetworkingUnregisterConnectivityLevelChanged",     // 7  (confirmed shape)
    "XNetworkingGetConnectivityLevel",                   // 8
    "XNetworkingIsNetworkInitialized",                   // 9
    "XNetworkingQuerySecurityInformationAsync",          // 10
    "XNetworkingQuerySecurityInformationResultSize",     // 11
    "XNetworkingQuerySecurityInformationResult",         // 12
    "XNetworkingGetConnectivityCostPolicy",              // 13
    "XNetworkingRegisterConnectivityHintChanged",        // 14
    "XNetworkingGetConnectivityHint",                    // 15 (confirmed shape)
    "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync",      // 16 (confirmed shape)
    "XNetworkingUnregisterPreferredLocalUdpMultiplayerPortChanged",  // 17 (confirmed shape)
    "XNetworkingQueryPreferredLocalUdpMultiplayerPortResultSize",  // 18
    "XNetworkingQueryPreferredLocalUdpMultiplayerPortResult",      // 19
    "XNetworkingVerifyServerCertificate",                          // 20
    "XNetworkingRegisterPreferredLocalUdpMultiplayerPortChanged",  // 21
    "XNetworkingUnregisterConnectivityHintChanged",               // 22
    "XNetworkingSetConfigurationSetting",                          // 23
};

// The public Xbox Live multiplayer port: the value the console hands a title
// that asks which local UDP port it should listen on.
constexpr uint16_t kPreferredLocalUdpMultiplayerPort = 3074;
// XNetworkingConnectivityHint as the shim models it: 16 bytes, the level in the
// first byte, the cost policy in the second, and the network-initialized flag a
// title polls at +0x0c.
constexpr size_t kConnectivityHintBytes = 16;
constexpr uint8_t kConnectivityLevelLocalOnly = 1;
constexpr uint8_t kConnectivityLevelInternetAccess = 2;
constexpr uint8_t kConnectivityCostUnrestricted = 0;

// The transport only reaches the internet when the host socket path is enabled
// with BLACKWALL_NET_HOST_SOCKETS=1, the same exact value the HTTP shims read.
// Without it the shim answers from its offline fallback.
bool HostSocketsEnabled() { return EnvironmentValue("BLACKWALL_NET_HOST_SOCKETS") == "1"; }

// XNetworkingSecurityInformation: the shim reports no restriction of its own, so
// every field is zero and a title that reads it sees "the host decides".
struct NetworkSecurityInformation {
    uint32_t secureConnectionRequired;
    uint32_t maxConnections;
    uint32_t reserved[2];
};

// Each notification counts from its own base, so a token a title holds names one
// notification only: the token ranges do not overlap.
std::atomic<uint64_t> g_network_level_tokens{0x1000};
std::atomic<uint64_t> g_network_hint_tokens{0x2000};
std::atomic<uint64_t> g_network_port_tokens{0x3000};

XGameResult BLACKWALL_GDK_CALLBACK NetworkInitialize(void* /*self*/) { return XGR_S_OK; }
XGameResult BLACKWALL_GDK_CALLBACK NetworkUninitialize(void* /*self*/) { return XGR_S_OK; }

// Slot 5.
XGameResult BLACKWALL_GDK_CALLBACK NetworkQueryPreferredLocalUdpMultiplayerPort(void* /*self*/,
                                                                                const char* /*package_id*/,
                                                                                uint16_t* port) {
    if (!port) return XGR_E_POINTER;
    *port = kPreferredLocalUdpMultiplayerPort;
    return XGR_S_OK;
}

// Slots 8 and 15: the level on its own and the whole hint. Internet access is
// reported only when host sockets are enabled; otherwise the shim is on its
// offline fallback and reports local-only connectivity.
XGameResult BLACKWALL_GDK_CALLBACK NetworkGetConnectivityLevel(void* /*self*/, uint32_t* level) {
    if (!level) return XGR_E_POINTER;
    *level = HostSocketsEnabled() ? kConnectivityLevelInternetAccess : kConnectivityLevelLocalOnly;
    return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK NetworkGetConnectivityHint(void* /*self*/, void* hint) {
    if (!hint) return XGR_E_POINTER;
    auto* bytes = static_cast<uint8_t*>(hint);
    std::memset(bytes, 0, kConnectivityHintBytes);
    bytes[0] = HostSocketsEnabled() ? kConnectivityLevelInternetAccess : kConnectivityLevelLocalOnly;
    bytes[1] = kConnectivityCostUnrestricted;
    bytes[0x0c] = 1;  // networkInitialized
    return XGR_S_OK;
}

// Slot 9.
XGameResult BLACKWALL_GDK_CALLBACK NetworkIsNetworkInitialized(void* /*self*/, bool* initialized) {
    if (!initialized) return XGR_E_POINTER;
    *initialized = true;
    return XGR_S_OK;
}

// Slot 13: no metered connection is modelled.
XGameResult BLACKWALL_GDK_CALLBACK NetworkGetConnectivityCostPolicy(void* /*self*/, uint32_t* cost) {
    if (!cost) return XGR_E_POINTER;
    *cost = kConnectivityCostUnrestricted;
    return XGR_S_OK;
}

// Slot 20: the shim never terminates TLS itself and has no certificate chain to
// check, so a title that asks is told the operation is not implemented instead
// of being told its certificate was verified.
XGameResult BLACKWALL_GDK_CALLBACK NetworkVerifyServerCertificate(void* /*self*/, const char* /*host*/,
                                                                const void* /*certificate*/) {
    return XGR_E_NOTIMPL;
}

// Slot 23.
XGameResult BLACKWALL_GDK_CALLBACK NetworkSetConfigurationSetting(void* /*self*/, const char* name,
                                                                const char* /*value*/) {
    return name && *name ? XGR_S_OK : XGR_E_INVALIDARG;
}

// Slots 10 to 12: the security description, as one completed payload.
XGameResult BLACKWALL_GDK_CALLBACK NetworkQuerySecurityInformationAsync(void* /*self*/, const char* /*package_id*/,
                                                                      XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    return ::xgr::BeginHleAsync(async, [](::xgr::HleAsyncState* st) {
        st->result_payload.resize(sizeof(NetworkSecurityInformation));
        std::memset(st->result_payload.data(), 0, sizeof(NetworkSecurityInformation));
        ::xgr::CompleteHleAsync(st, XGR_S_OK, sizeof(NetworkSecurityInformation));
    });
}

XGameResult BLACKWALL_GDK_CALLBACK NetworkResultSize(void* /*self*/, XAsyncBlock* async, size_t* size) {
    if (!async || !size) return XGR_E_INVALIDARG;
    *size = 0;
    return XAsyncGetResultSize(async, size);
}

XGameResult BLACKWALL_GDK_CALLBACK NetworkQuerySecurityInformationResult(void* /*self*/, XAsyncBlock* async,
                                                                        size_t size, void* buffer,
                                                                        size_t* used) {
    if (!async || !buffer) return XGR_E_INVALIDARG;
    return CopyHleAsyncResult(async, size, buffer, used);
}

// Slots 16 and 18 to 21: the same port, handed out through the async shape a
// title built against a later GDK uses.
XGameResult BLACKWALL_GDK_CALLBACK NetworkQueryPreferredLocalUdpMultiplayerPortAsync(
    void* /*self*/, const char* /*package_id*/, XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    return ::xgr::BeginHleAsync(async, [](::xgr::HleAsyncState* st) {
        st->result_payload.resize(sizeof(uint16_t));
        const uint16_t port = kPreferredLocalUdpMultiplayerPort;
        std::memcpy(st->result_payload.data(), &port, sizeof(port));
        ::xgr::CompleteHleAsync(st, XGR_S_OK, sizeof(port));
    });
}

XGameResult BLACKWALL_GDK_CALLBACK NetworkQueryPreferredLocalUdpMultiplayerPortResult(
    void* /*self*/, XAsyncBlock* async, uint16_t* port) {
    if (!async || !port) return XGR_E_INVALIDARG;
    *port = 0;
    size_t used = 0;
    return CopyHleAsyncResult(async, sizeof(*port), port, &used);
}

// Slots 6, 7, 14, 17, 21 and 22: the four change notifications. Nothing the
// shim reports changes, so no callback is ever invoked and a registration only
// hands out a token the unregister call accepts again.
XGameResult BLACKWALL_GDK_CALLBACK NetworkRegister(void* /*self*/, XTaskQueueHandle /*queue*/, void* /*context*/,
                                                 void* callback, XTaskQueueRegistrationToken* token,
                                                 std::atomic<uint64_t>* counter) {
    if (!callback || !token) return XGR_E_INVALIDARG;
    token->token = counter->fetch_add(1, std::memory_order_relaxed) + 1;
    return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK NetworkRegisterConnectivityLevelChanged(
    void* self, XTaskQueueHandle queue, void* context, void* callback, XTaskQueueRegistrationToken* token) {
    return NetworkRegister(self, queue, context, callback, token, &g_network_level_tokens);
}

XGameResult BLACKWALL_GDK_CALLBACK NetworkRegisterConnectivityHintChanged(
    void* self, XTaskQueueHandle queue, void* context, void* callback, XTaskQueueRegistrationToken* token) {
    return NetworkRegister(self, queue, context, callback, token, &g_network_hint_tokens);
}

XGameResult BLACKWALL_GDK_CALLBACK NetworkRegisterPreferredLocalUdpMultiplayerPortChanged(
    void* self, XTaskQueueHandle queue, void* context, void* callback, XTaskQueueRegistrationToken* token) {
    return NetworkRegister(self, queue, context, callback, token, &g_network_port_tokens);
}

bool NetworkUnregister(std::atomic<uint64_t>* counter, XTaskQueueRegistrationToken token) {
    return token.token != 0 && token.token <= counter->load(std::memory_order_relaxed);
}

bool BLACKWALL_GDK_CALLBACK NetworkUnregisterConnectivityLevelChanged(void* /*self*/,
                                                                     XTaskQueueRegistrationToken token,
                                                                     bool /*wait*/) {
    return NetworkUnregister(&g_network_level_tokens, token);
}

bool BLACKWALL_GDK_CALLBACK NetworkUnregisterConnectivityHintChanged(void* /*self*/,
                                                                    XTaskQueueRegistrationToken token,
                                                                    bool /*wait*/) {
    return NetworkUnregister(&g_network_hint_tokens, token);
}

bool BLACKWALL_GDK_CALLBACK NetworkUnregisterPreferredLocalUdpMultiplayerPortChanged(
    void* /*self*/, XTaskQueueRegistrationToken token, bool /*wait*/) {
    return NetworkUnregister(&g_network_port_tokens, token);
}

const std::array<Slot, kNetworkSlots> kNetworkVtbl = {
    reinterpret_cast<Slot>(&TableQueryInterface),
    reinterpret_cast<Slot>(&TableAddRef),
    reinterpret_cast<Slot>(&TableRelease),
    reinterpret_cast<Slot>(&NetworkInitialize),                                    // 3
    reinterpret_cast<Slot>(&NetworkUninitialize),                                  // 4
    reinterpret_cast<Slot>(&NetworkQueryPreferredLocalUdpMultiplayerPort),         // 5
    reinterpret_cast<Slot>(&NetworkRegisterConnectivityLevelChanged),              // 6
    reinterpret_cast<Slot>(&NetworkUnregisterConnectivityLevelChanged),            // 7
    reinterpret_cast<Slot>(&NetworkGetConnectivityLevel),                          // 8
    reinterpret_cast<Slot>(&NetworkIsNetworkInitialized),                          // 9
    reinterpret_cast<Slot>(&NetworkQuerySecurityInformationAsync),                 // 10
    reinterpret_cast<Slot>(&NetworkResultSize),                                    // 11
    reinterpret_cast<Slot>(&NetworkQuerySecurityInformationResult),                // 12
    reinterpret_cast<Slot>(&NetworkGetConnectivityCostPolicy),                     // 13
    reinterpret_cast<Slot>(&NetworkRegisterConnectivityHintChanged),               // 14
    reinterpret_cast<Slot>(&NetworkGetConnectivityHint),                           // 15
    reinterpret_cast<Slot>(&NetworkQueryPreferredLocalUdpMultiplayerPortAsync),    // 16
    reinterpret_cast<Slot>(&NetworkUnregisterPreferredLocalUdpMultiplayerPortChanged),  // 17
    reinterpret_cast<Slot>(&NetworkResultSize),                                    // 18
    reinterpret_cast<Slot>(&NetworkQueryPreferredLocalUdpMultiplayerPortResult),   // 19
    reinterpret_cast<Slot>(&NetworkVerifyServerCertificate),                       // 20
    reinterpret_cast<Slot>(&NetworkRegisterPreferredLocalUdpMultiplayerPortChanged),  // 21
    reinterpret_cast<Slot>(&NetworkUnregisterConnectivityHintChanged),             // 22
    reinterpret_cast<Slot>(&NetworkSetConfigurationSetting),                       // 23
};

// ===========================================================================
// XStore ({0DD112AC}) — offline licensed title, 0 DLC/consumables
// ===========================================================================
struct XStoreGameLicense {
    char skuStoreId[18];
    bool isActive;
    bool isTrialOwnedByThisUser;
    bool isDiscLicense;
    bool isTrial;
    uint32_t trialTimeRemainingInSeconds;
    char trialUniqueId[64];
    int64_t expirationDate;
};

static std::atomic<uint64_t> g_next_store_handle{0x57000001ull};
static std::atomic<uint64_t> g_next_reg_token{0x99000001ull};

XGameResult CopyHleAsyncResult(XAsyncBlock* async, size_t buffer_size, void* buffer, size_t* used) {
    if (!async || !buffer) return XGR_E_INVALIDARG;
    const XGameResult status = XAsyncGetStatus(async, true);
    if (status != XGR_S_OK) return status;
    auto st = ::xgr::GetHleAsyncState(async);
    if (!st) return XGR_E_FAIL;
    std::lock_guard<std::mutex> lock(st->mutex);
    const size_t n = st->result_payload.size();
    if (used) *used = n;
    if (buffer_size < n) return kInsufficientBuffer;
    if (n > 0) std::memcpy(buffer, st->result_payload.data(), n);
    ::xgr::ReleaseHleAsyncResult(async);
    return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK StoreCreateContext(void*, void* /*user*/, void** out_ctx) {
    if (!out_ctx) return XGR_E_INVALIDARG;
    *out_ctx = reinterpret_cast<void*>(static_cast<uintptr_t>(g_next_store_handle.fetch_add(1)));
    return XGR_S_OK;
}
void BLACKWALL_GDK_CALLBACK StoreCloseHandle(void*, void*) {}
XGameResult BLACKWALL_GDK_CALLBACK StoreCompleteEmptyAsync(void*, void* /*ctx*/, XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    return ::xgr::BeginHleAsync(async, [](::xgr::HleAsyncState* st) { ::xgr::CompleteHleAsync(st, XGR_S_OK, 0); });
}
XGameResult BLACKWALL_GDK_CALLBACK StoreQueryProductsAsync(
    void*, void* /*ctx*/, uint32_t, const char*, uint32_t, uint32_t, XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    return ::xgr::BeginHleAsync(async, [](::xgr::HleAsyncState* st) {
        void* h = reinterpret_cast<void*>(static_cast<uintptr_t>(g_next_store_handle.fetch_add(1)));
        st->result_payload.resize(sizeof(void*));
        std::memcpy(st->result_payload.data(), &h, sizeof(void*));
        ::xgr::CompleteHleAsync(st, XGR_S_OK, sizeof(void*));
    });
}
XGameResult BLACKWALL_GDK_CALLBACK StoreQueryResult(void*, XAsyncBlock* async, void** out_handle) {
    if (!async || !out_handle) return XGR_E_INVALIDARG;
    *out_handle = nullptr;
    size_t used = 0;
    return CopyHleAsyncResult(async, sizeof(void*), out_handle, &used);
}
XGameResult BLACKWALL_GDK_CALLBACK StoreEnumerateProducts(void*, void*, void*, void*) { return XGR_S_OK; }
bool BLACKWALL_GDK_CALLBACK StoreHasMorePages(void*, void*) { return false; }
bool BLACKWALL_GDK_CALLBACK StoreIsLicenseValid(void*, void*) { return true; }
XGameResult BLACKWALL_GDK_CALLBACK StoreGameLicenseAsync(void*, void* /*ctx*/, XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    return ::xgr::BeginHleAsync(async, [](::xgr::HleAsyncState* st) {
        st->result_payload.resize(sizeof(XStoreGameLicense));
        auto* lic = reinterpret_cast<XStoreGameLicense*>(st->result_payload.data());
        std::memset(lic, 0, sizeof(*lic));
        std::snprintf(lic->skuStoreId, sizeof(lic->skuStoreId), "0001");
        lic->isActive = true;
        lic->expirationDate = 0x7FFFFFFF00000000ll;
        ::xgr::CompleteHleAsync(st, XGR_S_OK, sizeof(XStoreGameLicense));
    });
}
XGameResult BLACKWALL_GDK_CALLBACK StoreGameLicenseResult(void*, XAsyncBlock* async, XStoreGameLicense* out_lic) {
    if (!async || !out_lic) return XGR_E_INVALIDARG;
    size_t used = 0;
    return CopyHleAsyncResult(async, sizeof(*out_lic), out_lic, &used);
}
XGameResult BLACKWALL_GDK_CALLBACK StoreLicenseAsync(void*, void*, const char*, XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    return ::xgr::BeginHleAsync(async, [](::xgr::HleAsyncState* st) {
        void* h = reinterpret_cast<void*>(static_cast<uintptr_t>(g_next_store_handle.fetch_add(1)));
        st->result_payload.resize(sizeof(void*));
        std::memcpy(st->result_payload.data(), &h, sizeof(void*));
        ::xgr::CompleteHleAsync(st, XGR_S_OK, sizeof(void*));
    });
}
XGameResult BLACKWALL_GDK_CALLBACK StoreCountResult(void*, XAsyncBlock* async, uint32_t* out_count) {
    if (!async || !out_count) return XGR_E_INVALIDARG;
    *out_count = 0;
    return XAsyncGetStatus(async, true);
}
XGameResult BLACKWALL_GDK_CALLBACK StoreStatusResult(void*, XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    return XAsyncGetStatus(async, true);
}
XGameResult BLACKWALL_GDK_CALLBACK StoreRegisterEvent(
    void*, void*, XTaskQueueHandle, void*, void*, uint64_t* out_token) {
    if (!out_token) return XGR_E_INVALIDARG;
    *out_token = g_next_reg_token.fetch_add(1);
    return XGR_S_OK;
}
bool BLACKWALL_GDK_CALLBACK StoreUnregisterEvent(void*, void*, uint64_t, bool) { return true; }
XGameResult BLACKWALL_GDK_CALLBACK StoreGetPackageId(void*, const char*, size_t sz, char* out_id) {
    constexpr char kId[] = "Blackwall.Title_1.0.0.0_x64__8wekyb3d8bbwe";
    if (!out_id || sz < sizeof(kId)) return kInsufficientBuffer;
    std::memcpy(out_id, kId, sizeof(kId));
    return XGR_S_OK;
}

constexpr int kStoreSlots = 77;
const std::array<const char*, kStoreSlots> kStoreSlotNames = [] {
    std::array<const char*, kStoreSlots> names{};
    for (auto& name : names) name = "XStoreUnimplemented";
    names[0] = "QueryInterface";
    names[1] = "AddRef";
    names[2] = "Release";
    names[3] = "XStoreCreateContext";
    names[4] = "XStoreCloseHandle";
    names[5] = "XStoreQueryProductsAsync";
    names[6] = "XStoreQueryProductsResult";
    names[9] = "XStoreQueryProductsAsync";
    names[10] = "XStoreQueryProductsResult";
    names[15] = "XStoreEnumerateProducts";
    names[16] = "XStoreHasMorePages";
    names[17] = "XStoreCompleteEmptyAsync";
    names[18] = "XStoreQueryProductsResult";
    names[19] = "XStoreCloseHandle";
    names[20] = "XStoreQueryLicensesAsync";
    names[21] = "XStoreQueryLicensesResult";
    names[22] = "XStoreIsLicenseValid";
    names[23] = "XStoreCloseHandle";
    names[28] = "XStoreQueryGameLicenseAsync";
    names[29] = "XStoreQueryGameLicenseResult";
    names[33] = "XStoreCompleteEmptyAsync";
    names[34] = "XStoreQueryCountResult";
    names[35] = "XStoreCompleteEmptyAsync";
    names[36] = "XStoreQueryCountResult";
    names[49] = "XStoreCompleteEmptyAsync";
    names[50] = "XStoreQueryStatusResult";
    names[53] = "XStoreCompleteEmptyAsync";
    names[54] = "XStoreQueryStatusResult";
    names[55] = "XStoreCompleteEmptyAsync";
    names[56] = "XStoreQueryCountResult";
    names[65] = "XStoreGetPackageId";
    names[66] = "XStoreRegisterEvent";
    names[67] = "XStoreUnregisterEvent";
    names[68] = "XStoreRegisterEvent";
    names[69] = "XStoreUnregisterEvent";
    names[71] = "XStoreQueryLicensesAsync";
    names[72] = "XStoreQueryLicensesResult";
    names[75] = "XStoreCompleteEmptyAsync";
    names[76] = "XStoreQueryStatusResult";
    return names;
}();

template <int Index>
XGameResult BLACKWALL_GDK_CALLBACK StoreUnimplemented(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    return LogUnimplemented(kStoreSlotNames[Index], "0DD112AC", Index, a1, a2, a3);
}

template <size_t... I>
std::array<Slot, kStoreSlots> MakeStoreVtbl(std::index_sequence<I...>) {
    std::array<Slot, kStoreSlots> t = {reinterpret_cast<Slot>(&StoreUnimplemented<static_cast<int>(I)>)...};
    t[0] = reinterpret_cast<Slot>(&TableQueryInterface);
    t[1] = reinterpret_cast<Slot>(&TableAddRef);
    t[2] = reinterpret_cast<Slot>(&TableRelease);
    t[3] = reinterpret_cast<Slot>(&StoreCreateContext);
    t[4] = reinterpret_cast<Slot>(&StoreCloseHandle);
    t[5] = reinterpret_cast<Slot>(&StoreQueryProductsAsync);
    t[6] = reinterpret_cast<Slot>(&StoreQueryResult);
    t[9] = reinterpret_cast<Slot>(&StoreQueryProductsAsync);
    t[10] = reinterpret_cast<Slot>(&StoreQueryResult);
    t[15] = reinterpret_cast<Slot>(&StoreEnumerateProducts);
    t[16] = reinterpret_cast<Slot>(&StoreHasMorePages);
    t[17] = reinterpret_cast<Slot>(&StoreCompleteEmptyAsync);
    t[18] = reinterpret_cast<Slot>(&StoreQueryResult);
    t[19] = reinterpret_cast<Slot>(&StoreCloseHandle);
    t[20] = reinterpret_cast<Slot>(&StoreLicenseAsync);
    t[21] = reinterpret_cast<Slot>(&StoreQueryResult);
    t[22] = reinterpret_cast<Slot>(&StoreIsLicenseValid);
    t[23] = reinterpret_cast<Slot>(&StoreCloseHandle);
    t[28] = reinterpret_cast<Slot>(&StoreGameLicenseAsync);
    t[29] = reinterpret_cast<Slot>(&StoreGameLicenseResult);
    t[33] = reinterpret_cast<Slot>(&StoreCompleteEmptyAsync);
    t[34] = reinterpret_cast<Slot>(&StoreCountResult);
    t[35] = reinterpret_cast<Slot>(&StoreCompleteEmptyAsync);
    t[36] = reinterpret_cast<Slot>(&StoreCountResult);
    t[49] = reinterpret_cast<Slot>(&StoreCompleteEmptyAsync);
    t[50] = reinterpret_cast<Slot>(&StoreStatusResult);
    t[53] = reinterpret_cast<Slot>(&StoreCompleteEmptyAsync);
    t[54] = reinterpret_cast<Slot>(&StoreStatusResult);
    t[55] = reinterpret_cast<Slot>(&StoreCompleteEmptyAsync);
    t[56] = reinterpret_cast<Slot>(&StoreCountResult);
    t[65] = reinterpret_cast<Slot>(&StoreGetPackageId);
    t[66] = reinterpret_cast<Slot>(&StoreRegisterEvent);
    t[67] = reinterpret_cast<Slot>(&StoreUnregisterEvent);
    t[68] = reinterpret_cast<Slot>(&StoreRegisterEvent);
    t[69] = reinterpret_cast<Slot>(&StoreUnregisterEvent);
    t[71] = reinterpret_cast<Slot>(&StoreLicenseAsync);
    t[72] = reinterpret_cast<Slot>(&StoreQueryResult);
    t[75] = reinterpret_cast<Slot>(&StoreCompleteEmptyAsync);
    t[76] = reinterpret_cast<Slot>(&StoreStatusResult);
    return t;
}
const std::array<Slot, kStoreSlots> kStoreVtbl = MakeStoreVtbl(std::make_index_sequence<kStoreSlots>{});

// ===========================================================================
// XGameUI ({DFCD4649}) — offline system dialogs
// ===========================================================================
XGameResult BLACKWALL_GDK_CALLBACK GameUiProfileCardAsync(void*, XAsyncBlock* async, XUserHandle, uint64_t) {
    if (!async) return XGR_E_INVALIDARG;
    return ::xgr::BeginHleAsync(async, [](::xgr::HleAsyncState* st) { ::xgr::CompleteHleAsync(st, XGR_S_OK, 0); });
}
XGameResult BLACKWALL_GDK_CALLBACK GameUiSimpleResult(void*, XAsyncBlock* async) {
    return async ? XAsyncGetStatus(async, true) : XGR_E_INVALIDARG;
}
XGameResult BLACKWALL_GDK_CALLBACK GameUiTextEntryAsync(
    void*, XAsyncBlock* async, const char*, const char*, const char* defaultText, uint32_t, uint32_t) {
    if (!async) return XGR_E_INVALIDARG;
    std::string text = defaultText ? defaultText : "";
    return ::xgr::BeginHleAsync(async, [text](::xgr::HleAsyncState* st) {
        st->result_payload.assign(text.begin(), text.end());
        st->result_payload.push_back('\0');
        ::xgr::CompleteHleAsync(st, XGR_S_OK, st->result_payload.size());
    });
}
XGameResult BLACKWALL_GDK_CALLBACK GameUiTextEntrySize(void*, XAsyncBlock* async, uint32_t* out_size) {
    if (!async || !out_size) return XGR_E_INVALIDARG;
    size_t sz = 0;
    const XGameResult hr = XAsyncGetResultSize(async, &sz);
    *out_size = static_cast<uint32_t>(sz);
    return hr;
}
XGameResult BLACKWALL_GDK_CALLBACK GameUiTextEntryResult(
    void*, XAsyncBlock* async, uint32_t buf_size, char* out_buf, uint32_t* out_used) {
    if (!async || !out_buf) return XGR_E_INVALIDARG;
    size_t used = 0;
    const XGameResult hr = CopyHleAsyncResult(async, buf_size, out_buf, &used);
    if (out_used) *out_used = static_cast<uint32_t>(used);
    return hr;
}

constexpr int kGameUiSlots = 20;
const std::array<const char*, kGameUiSlots> kGameUiSlotNames = [] {
    std::array<const char*, kGameUiSlots> names{};
    for (auto& name : names) name = "XGameUiUnimplemented";
    names[0] = "QueryInterface";
    names[1] = "AddRef";
    names[2] = "Release";
    names[7] = "XGameUiShowProfileCardAsync";
    names[8] = "XGameUiShowProfileCardResult";
    names[17] = "XGameUiShowTextEntryAsync";
    names[18] = "XGameUiShowTextEntryResultSize";
    names[19] = "XGameUiShowTextEntryResult";
    return names;
}();

template <int Index>
XGameResult BLACKWALL_GDK_CALLBACK GameUiUnimplemented(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    return LogUnimplemented(kGameUiSlotNames[Index], "DFCD4649", Index, a1, a2, a3);
}

template <size_t... I>
std::array<Slot, kGameUiSlots> MakeGameUiVtbl(std::index_sequence<I...>) {
    std::array<Slot, kGameUiSlots> t = {
        reinterpret_cast<Slot>(&GameUiUnimplemented<static_cast<int>(I)>)...};
    t[0] = reinterpret_cast<Slot>(&TableQueryInterface);
    t[1] = reinterpret_cast<Slot>(&TableAddRef);
    t[2] = reinterpret_cast<Slot>(&TableRelease);
    t[7] = reinterpret_cast<Slot>(&GameUiProfileCardAsync);
    t[8] = reinterpret_cast<Slot>(&GameUiSimpleResult);
    t[17] = reinterpret_cast<Slot>(&GameUiTextEntryAsync);
    t[18] = reinterpret_cast<Slot>(&GameUiTextEntrySize);
    t[19] = reinterpret_cast<Slot>(&GameUiTextEntryResult);
    return t;
}
const std::array<Slot, kGameUiSlots> kGameUiVtbl =
    MakeGameUiVtbl(std::make_index_sequence<kGameUiSlots>{});

// ===========================================================================
// XPersistentLocalStorage ({F4FAF4D4}) — local persistent scratch dir
// ===========================================================================
struct XPersistentLocalStorageSpaceInfo {
    uint64_t availableFreeBytes;
    uint64_t totalFreeBytes;
    uint64_t usedBytes;
    uint64_t totalBytes;
};

// The PLS table takes no user handle, so the default signed-in user's id keys
// its default folder, the same user the default sign-in hands out.
uint64_t PlsUserXuid() {
    blackwall::XUserProfile profile;
    if (blackwall::XGameRuntimeHle::Instance().GetDefaultUser(profile) && profile.xuid != 0) {
        return profile.xuid;
    }
    return blackwall::kDefaultSaveUserXuid;
}

// Resolved PLS root and its one-time legacy migration, cached for the process.
// The PLS area has no open/close pair, so the cache is per root key (explicit
// BLACKWALL_SAVE_ROOT or the default layout) and only successful roots are
// cached. The space figures are measured on every query.
struct PlsRootCacheEntry {
    std::string path;
};
std::mutex g_pls_root_mutex;
std::map<std::string, PlsRootCacheEntry> g_pls_root_cache;

bool EnsurePlsRoot(std::string* out_path) {
    if (!out_path) return false;
    const std::filesystem::path env_root = blackwall::EnvSaveRoot();
    const uint64_t xuid = PlsUserXuid();
    const std::string key = env_root.string() + "|" + blackwall::SaveUserKey(xuid);
    std::lock_guard<std::mutex> lock(g_pls_root_mutex);
    const auto it = g_pls_root_cache.find(key);
    if (it != g_pls_root_cache.end()) {
        *out_path = it->second.path;
        return true;
    }
    const std::filesystem::path path = blackwall::ResolvePlsRoot(xuid, env_root);
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    bool ok = !ec && std::filesystem::is_directory(path, ec) && !ec;
    if (ok && env_root.empty()) {
        const blackwall::MigrationOutcome outcome = blackwall::MigrateLegacyRootOnce(
            blackwall::ResolveLegacyPlsRoot(), path);
        ok = outcome != blackwall::MigrationOutcome::kFailed;
    }
    if (!ok) {
        return false;
    }
    const std::string stored = path.string();
    g_pls_root_cache.emplace(key, PlsRootCacheEntry{stored});
    *out_path = stored;
    return true;
}

XGameResult BLACKWALL_GDK_CALLBACK PlsPathSize(void*, size_t* out_size) {
    if (!out_size) return XGR_E_INVALIDARG;
    std::string p;
    if (!EnsurePlsRoot(&p)) return XGR_E_FAIL;
    *out_size = p.size() + 1u;
    return XGR_S_OK;
}
XGameResult BLACKWALL_GDK_CALLBACK PlsPath(void*, size_t buf_size, char* out_buf, size_t* out_used) {
    std::string p;
    if (!EnsurePlsRoot(&p)) return XGR_E_FAIL;
    if (!out_buf || buf_size < p.size() + 1u) return kInsufficientBuffer;
    std::memcpy(out_buf, p.c_str(), p.size() + 1u);
    if (out_used) *out_used = p.size() + 1u;
    return XGR_S_OK;
}
XGameResult BLACKWALL_GDK_CALLBACK PlsSpaceInfo(void*, XPersistentLocalStorageSpaceInfo* out_info) {
    if (!out_info) return XGR_E_INVALIDARG;
    std::string p;
    if (!EnsurePlsRoot(&p)) return XGR_E_FAIL;
    blackwall::PlsSpaceFigures figures;
    if (!blackwall::ComputePlsSpace(std::filesystem::path(p), &figures)) {
        return XGR_E_FAIL;
    }
    out_info->availableFreeBytes = figures.available_free_bytes;
    out_info->totalFreeBytes = figures.total_free_bytes;
    out_info->usedBytes = figures.used_bytes;
    out_info->totalBytes = figures.total_bytes;
    return XGR_S_OK;
}
XGameResult BLACKWALL_GDK_CALLBACK PlsPromptSpaceAsync(void*, uint64_t, XAsyncBlock* async) {
    if (!async) return XGR_E_INVALIDARG;
    return ::xgr::BeginHleAsync(async, [](::xgr::HleAsyncState* st) { ::xgr::CompleteHleAsync(st, XGR_S_OK, 0); });
}
XGameResult BLACKWALL_GDK_CALLBACK PlsPromptSpaceResult(void*, XAsyncBlock* async) {
    return async ? XAsyncGetStatus(async, true) : XGR_E_INVALIDARG;
}

const Slot kStorageVtbl[8] = {
    reinterpret_cast<Slot>(&TableQueryInterface),
    reinterpret_cast<Slot>(&TableAddRef),
    reinterpret_cast<Slot>(&TableRelease),
    reinterpret_cast<Slot>(&PlsPathSize),
    reinterpret_cast<Slot>(&PlsPath),
    reinterpret_cast<Slot>(&PlsSpaceInfo),
    reinterpret_cast<Slot>(&PlsPromptSpaceAsync),
    reinterpret_cast<Slot>(&PlsPromptSpaceResult),
};

// ===========================================================================
// XDisplay (HDR {03F0FE74}, Shell {1B339674}, Capture {A4F1AEE2})
// ===========================================================================
int32_t BLACKWALL_GDK_CALLBACK DisplayTryEnableHdr(void*, uint32_t* out_result, void* out_meta) {
    const char* hdr10 = std::getenv("BLACKWALL_HDR10");
    const bool hdr_enabled = hdr10 && hdr10[0] != '\0' && hdr10[0] != '0';
    if (out_result) *out_result = hdr_enabled ? 1u : 0u;  // HDR10 or SDR
    (void)out_meta;
    return XGR_S_OK;
}
// The shim has no shell to hand a URI to, so launching one is refused as
// unimplemented rather than reported as done.
XGameResult BLACKWALL_GDK_CALLBACK DisplayLaunchUri(void*, XUserHandle, const char*) { return XGR_E_NOTIMPL; }
XGameResult BLACKWALL_GDK_CALLBACK DisplayAcquireDeferral(void*, void** out_def) {
    if (!out_def) return XGR_E_INVALIDARG;
    *out_def = reinterpret_cast<void*>(static_cast<uintptr_t>(g_next_store_handle.fetch_add(1)));
    return XGR_S_OK;
}
void BLACKWALL_GDK_CALLBACK DisplayCloseDeferral(void*, void*) {}
// Issue #1227: the XDisplay Capture table. The screenshot itself is the
// d3d12_xs shim's readback of the last presented back buffer: this table
// resolves the bridge from the loaded shim and forwards the request. With no
// shim, or with no swap chain yet, the bridge answers a named refusal and
// writes nothing. Slot 3 requests a capture, slot 4 answers the written path
// size and slot 5 copies the written path out.
using XDisplayCaptureFn = int32_t (*)(const char*, char*, size_t, size_t*, char*, size_t);

XDisplayCaptureFn ResolveXDisplayCapture() {
#if defined(_WIN32)
    HMODULE module = GetModuleHandleW(L"d3d12_xs.dll");
    if (!module) return nullptr;
    return reinterpret_cast<XDisplayCaptureFn>(GetProcAddress(module, "BlackwallXDisplayCapture"));
#else
    return nullptr;
#endif
}

std::mutex g_xdisplay_capture_mutex;
std::string g_xdisplay_last_capture_path;

XGameResult BLACKWALL_GDK_CALLBACK DisplayTakeScreenshot(void*, const char* requested_name) {
    char path[1024] = {};
    size_t used = 0;
    char reason[96] = {};
    int32_t status = 8;  // ScreenshotStatus::kBridgeUnavailable
    XDisplayCaptureFn capture = ResolveXDisplayCapture();
    if (capture) {
        status = capture(requested_name, path, sizeof(path), &used, reason, sizeof(reason));
    } else {
        std::snprintf(reason, sizeof(reason), "capture-bridge-unavailable");
        std::fprintf(stderr, "[Blackwall][xdisplay-capture] refused reason=%s\n", reason);
    }
    {
        std::lock_guard<std::mutex> lock(g_xdisplay_capture_mutex);
        if (status == 0) {
            g_xdisplay_last_capture_path.assign(path, used);
        } else {
            g_xdisplay_last_capture_path.clear();
        }
    }
    return status == 0 ? XGR_S_OK : XGR_E_FAIL;
}

XGameResult BLACKWALL_GDK_CALLBACK DisplayCapturePathSize(void*, size_t* out_size) {
    if (!out_size) return XGR_E_POINTER;
    std::lock_guard<std::mutex> lock(g_xdisplay_capture_mutex);
    if (g_xdisplay_last_capture_path.empty()) return XGR_E_NOTFOUND;
    *out_size = g_xdisplay_last_capture_path.size() + 1;
    return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK DisplayCapturePath(void*, size_t size, char* out, size_t* used) {
    if (!out) return XGR_E_POINTER;
    std::lock_guard<std::mutex> lock(g_xdisplay_capture_mutex);
    if (g_xdisplay_last_capture_path.empty()) {
        if (used) *used = 0;
        return XGR_E_NOTFOUND;
    }
    const size_t needed = g_xdisplay_last_capture_path.size() + 1;
    if (used) *used = needed;
    if (size < needed) return kInsufficientBuffer;
    std::memcpy(out, g_xdisplay_last_capture_path.c_str(), needed);
    return XGR_S_OK;
}

const Slot kHdrVtbl[5] = {
    reinterpret_cast<Slot>(&TableQueryInterface),
    reinterpret_cast<Slot>(&TableAddRef),
    reinterpret_cast<Slot>(&TableRelease),
    reinterpret_cast<Slot>(&DisplayTryEnableHdr),
    reinterpret_cast<Slot>(&DisplayTryEnableHdr),
};
const Slot kShellVtbl[6] = {
    reinterpret_cast<Slot>(&TableQueryInterface),
    reinterpret_cast<Slot>(&TableAddRef),
    reinterpret_cast<Slot>(&TableRelease),
    reinterpret_cast<Slot>(&DisplayLaunchUri),
    reinterpret_cast<Slot>(&DisplayAcquireDeferral),
    reinterpret_cast<Slot>(&DisplayCloseDeferral),
};
const Slot kCaptureVtbl[6] = {
    reinterpret_cast<Slot>(&TableQueryInterface),
    reinterpret_cast<Slot>(&TableAddRef),
    reinterpret_cast<Slot>(&TableRelease),
    reinterpret_cast<Slot>(&DisplayTakeScreenshot),
    reinterpret_cast<Slot>(&DisplayCapturePathSize),
    reinterpret_cast<Slot>(&DisplayCapturePath),
};

// ===========================================================================
// XSpeechSynthesizer ({3E241977}) — offline silent PCM stream
// ===========================================================================
XGameResult BLACKWALL_GDK_CALLBACK SpeechEnumerateVoices(void*, void*, void*) { return XGR_S_OK; }
XGameResult BLACKWALL_GDK_CALLBACK SpeechCreate(void*, void** out_handle) {
    if (!out_handle) return XGR_E_INVALIDARG;
    *out_handle = reinterpret_cast<void*>(static_cast<uintptr_t>(g_next_store_handle.fetch_add(1)));
    return XGR_S_OK;
}
XGameResult BLACKWALL_GDK_CALLBACK SpeechClose(void*, void*) { return XGR_S_OK; }
XGameResult BLACKWALL_GDK_CALLBACK SpeechSetVoice(void*, void*, const char*) { return XGR_S_OK; }
XGameResult BLACKWALL_GDK_CALLBACK SpeechCreateStream(void*, void*, const char*, void** out_stream) {
    if (!out_stream) return XGR_E_INVALIDARG;
    *out_stream = reinterpret_cast<void*>(static_cast<uintptr_t>(g_next_store_handle.fetch_add(1)));
    return XGR_S_OK;
}
XGameResult BLACKWALL_GDK_CALLBACK SpeechStreamSize(void*, void*, size_t* out_size) {
    if (!out_size) return XGR_E_INVALIDARG;
    *out_size = 44u;  // Minimal silent WAV header
    return XGR_S_OK;
}
XGameResult BLACKWALL_GDK_CALLBACK SpeechStreamData(void*, void*, size_t buf_size, void* out_buf, size_t* out_used) {
    if (!out_buf || buf_size < 44u) return kInsufficientBuffer;
    static constexpr uint8_t kRiffWavePcmHeader[44] = {
        'R', 'I', 'F', 'F',
        36, 0, 0, 0,              // RIFF chunk size: 36 + zero data bytes
        'W', 'A', 'V', 'E',
        'f', 'm', 't', ' ',
        16, 0, 0, 0,              // fmt chunk size
        1, 0,                     // PCM
        1, 0,                     // mono
        0x80, 0x3E, 0, 0,         // 16000 Hz
        0x00, 0x7D, 0, 0,         // 32000 bytes per second
        2, 0,                     // block align
        16, 0,                    // bits per sample
        'd', 'a', 't', 'a',
        0, 0, 0, 0,               // zero data bytes
    };
    std::memcpy(out_buf, kRiffWavePcmHeader, sizeof(kRiffWavePcmHeader));
    if (out_used) *out_used = sizeof(kRiffWavePcmHeader);
    return XGR_S_OK;
}

constexpr int kSpeechSlots = 22;
const std::array<const char*, kSpeechSlots> kSpeechSlotNames = [] {
    std::array<const char*, kSpeechSlots> names{};
    for (auto& name : names) name = "XSpeechUnimplemented";
    names[0] = "QueryInterface";
    names[1] = "AddRef";
    names[2] = "Release";
    names[8] = "XSpeechEnumerateVoices";
    names[9] = "XSpeechCreate";
    names[10] = "XSpeechClose";
    names[11] = "XSpeechSetVoice";
    names[12] = "XSpeechSetVoice";
    names[13] = "XSpeechCreateStream";
    names[14] = "XSpeechClose";
    names[15] = "XSpeechStreamSize";
    names[16] = "XSpeechStreamData";
    names[21] = "XSpeechCreateStream";
    return names;
}();

template <int Index>
XGameResult BLACKWALL_GDK_CALLBACK SpeechUnimplemented(void* /*self*/, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    return LogUnimplemented(kSpeechSlotNames[Index], "3E241977", Index, a1, a2, a3);
}

template <size_t... I>
std::array<Slot, kSpeechSlots> MakeSpeechVtbl(std::index_sequence<I...>) {
    std::array<Slot, kSpeechSlots> t = {
        reinterpret_cast<Slot>(&SpeechUnimplemented<static_cast<int>(I)>)...};
    t[0] = reinterpret_cast<Slot>(&TableQueryInterface);
    t[1] = reinterpret_cast<Slot>(&TableAddRef);
    t[2] = reinterpret_cast<Slot>(&TableRelease);
    t[8] = reinterpret_cast<Slot>(&SpeechEnumerateVoices);
    t[9] = reinterpret_cast<Slot>(&SpeechCreate);
    t[10] = reinterpret_cast<Slot>(&SpeechClose);
    t[11] = reinterpret_cast<Slot>(&SpeechSetVoice);
    t[12] = reinterpret_cast<Slot>(&SpeechSetVoice);
    t[13] = reinterpret_cast<Slot>(&SpeechCreateStream);
    t[14] = reinterpret_cast<Slot>(&SpeechClose);
    t[15] = reinterpret_cast<Slot>(&SpeechStreamSize);
    t[16] = reinterpret_cast<Slot>(&SpeechStreamData);
    t[21] = reinterpret_cast<Slot>(&SpeechCreateStream);
    return t;
}
const std::array<Slot, kSpeechSlots> kSpeechVtbl =
    MakeSpeechVtbl(std::make_index_sequence<kSpeechSlots>{});

// Discovery table for API ids nothing implements, enabled with
// BLACKWALL_XGR_DISCOVER=1: every method logs its slot and first arguments
// and fails, so a trace shows which slots a title uses.
constexpr int kDiscoverySlots = 96;

template <int Index>
XGameResult BLACKWALL_GDK_CALLBACK DiscoverySlot(void* self, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    char iid[40] = {};
    const Guid& g = static_cast<Table*>(self)->iid;
    std::snprintf(iid, sizeof(iid), "%08X-%04X-%04X", static_cast<unsigned>(g.data1), g.data2, g.data3);
    std::fprintf(stderr,
                 "[Blackwall][xgameruntime] ApiImpl{%s}::+0x%X (slot %d)(a1=0x%llx, a2=0x%llx, a3=0x%llx) -> E_NOTIMPL\n",
                 iid, Index * 8, Index, static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
                 static_cast<unsigned long long>(a3));
    std::fflush(stderr);
    return kNotImplemented;
}

template <size_t... I>
constexpr std::array<Slot, kDiscoverySlots> MakeDiscoveryVtbl(std::index_sequence<I...>) {
    return {reinterpret_cast<Slot>(&TableQueryInterface), reinterpret_cast<Slot>(&TableAddRef),
            reinterpret_cast<Slot>(&TableRelease), reinterpret_cast<Slot>(&DiscoverySlot<static_cast<int>(I) + 3>)...};
}
const std::array<Slot, kDiscoverySlots> kDiscoveryVtbl = MakeDiscoveryVtbl(std::make_index_sequence<kDiscoverySlots - 3>{});

bool DiscoveryEnabled() {
    const char* v = std::getenv("BLACKWALL_XGR_DISCOVER");
    return v && v[0] != '\0' && v[0] != '0';
}

void* NewTable(const Slot* vtbl, const void* api_id, const Guid& iid) {
    auto* table = new (std::nothrow) Table();
    if (!table) return nullptr;
    table->vtbl = vtbl;
    std::memcpy(&table->api, api_id, sizeof(Guid));
    table->iid = iid;
    return table;
}

const Slot* FindVtbl(const void* api_id, const void* riid, Guid* iid) {
    // An API's main interface has the API's own id.
    const bool main = std::memcmp(api_id, riid, sizeof(Guid)) == 0 || Equal(riid, kIidIUnknown);
    std::memcpy(iid, main ? api_id : riid, sizeof(Guid));
    if (Equal(api_id, kApiGame)) return main || Equal(riid, kIidGameLater) ? kGameVtbl : nullptr;
    if (Equal(api_id, kApiSystem)) return main || Equal(riid, kIidSystemLater) ? kSystemVtbl : nullptr;
    if (Equal(api_id, kApiGameSave)) return main || Equal(riid, kIidGameSaveLater) ? kGameSaveVtbl.data() : nullptr;
    if (Equal(api_id, kApiUser)) {
        if (main || Equal(riid, kIidUserLater)) return kUserVtbl.data();
        return Equal(riid, kIidUserGamertag) ? kUserGamertagVtbl : nullptr;
    }
    if (Equal(api_id, kApiFeature)) return main ? kFeatureVtbl : nullptr;
    if (Equal(api_id, kApiGameEvent)) return main ? kGameEventVtbl : nullptr;
    if (Equal(api_id, kApiPackage)) {
        if (main || Equal(riid, kIidPackageLater)) return kPackageVtbl.data();
        return Equal(riid, kIidPackageEarlier) ? kPackageEarlierVtbl.data() : nullptr;
    }
    if (Equal(api_id, kApiNetwork)) return main || Equal(riid, kIidNetworkLater) ? kNetworkVtbl.data() : nullptr;
    if (Equal(api_id, kApiStore)) {
        return (main || Equal(riid, kIidStore2026) || Equal(riid, kIidStoreDurables)) ? kStoreVtbl.data() : nullptr;
    }
    if (Equal(api_id, kApiGameUi)) return (main || Equal(riid, kIidGameUi2026)) ? kGameUiVtbl.data() : nullptr;
    if (Equal(api_id, kApiStorage)) {
        return (main || Equal(riid, kIidStorage) || Equal(riid, kIidStorage2026)) ? kStorageVtbl : nullptr;
    }
    if (Equal(api_id, kApiHdr)) return (main || Equal(riid, kIidHdr)) ? kHdrVtbl : nullptr;
    if (Equal(api_id, kApiShell)) return main ? kShellVtbl : nullptr;
    if (Equal(api_id, kApiCapture)) return (main || Equal(riid, kIidCapture2026)) ? kCaptureVtbl : nullptr;
    if (Equal(api_id, kApiSpeech)) return (main || Equal(riid, kIidSpeech)) ? kSpeechVtbl.data() : nullptr;
    // An API nothing implements: titles ask for it by a later interface id
    // as often as by its own.
    return DiscoveryEnabled() ? kDiscoveryVtbl.data() : nullptr;
}

// COM pointer identity: QueryApiImpl must answer the same (api, interface)
// pair with the same object every time it is asked, full release cycle or
// not, which is what the console runtime does and what the title's start-up
// check counts on. A fresh table per call made it see two different objects
// for one interface and fail its init check, so the tables are process-
// lifetime singletons keyed by (api id, resolved interface id) - {api, api}
// and {api, IUnknown} land on one object, the way IUnknown folds. The ref
// count only tracks live callers: a release drops the caller's reference and
// never destroys, because the cache answers every later query with the same
// object.
std::mutex g_table_cache_mutex;
std::map<std::string, Table*> g_table_cache;

void* TableFor(const void* api_id, const void* riid) {
    if (!api_id || !riid) return nullptr;
    Guid iid{};
    const Slot* vtbl = FindVtbl(api_id, riid, &iid);
    if (!vtbl) return nullptr;
    std::string key(static_cast<const char*>(api_id), sizeof(Guid));
    key.append(reinterpret_cast<const char*>(&iid), sizeof(Guid));
    std::lock_guard<std::mutex> lock(g_table_cache_mutex);
    const auto it = g_table_cache.find(key);
    if (it != g_table_cache.end()) {
        it->second->refs.fetch_add(1, std::memory_order_relaxed);
        return it->second;
    }
    auto* table = static_cast<Table*>(NewTable(vtbl, api_id, iid));
    if (!table) return nullptr;
    g_table_cache.emplace(std::move(key), table);
    return table;
}

}  // namespace

void* CreateApiTable(const void* api_id, const void* riid) {
    return TableFor(api_id, riid);
}

}  // namespace blackwall::xgr
