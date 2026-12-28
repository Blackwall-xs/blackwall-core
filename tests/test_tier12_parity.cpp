// Blackwall — Tier 1 & Tier 2 console parity unit tests.
// SPDX-License-Identifier: GPL-3.0-or-later
// Covers: InitializeApiImplEx2, app lifecycle notifications, 5 new QueryApiImpl areas
// (XStore, XGameUI, XPersistentLocalStorage, XDisplay, XSpeechSynthesizer),
// xapu.dll, chad.dll, xg_xs XGSuggestSwizzleMode/XGCreateTextureComputer,
// console xmem.dll physical page table / query / working set / transfer,
// all 12 MSVC-mangled XboxBvhBuilder C++ ABI exports, and Zen 2 console_insn decoder & VEH.

#include "blackwall/audio/chad_abi.h"
#include "blackwall/audio/xapu_abi.h"
#include "blackwall/gdk/xgameruntime_abi.h"
#include "blackwall/gpu/xg_xs_abi.h"
#include "blackwall/loader/console_insn.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#  include <windows.h>
#endif

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::cerr << "[test_tier12_parity] FAILED: " #cond " at line "        \
                      << __LINE__ << "\n";                                        \
            return 1;                                                             \
        }                                                                         \
    } while (0)

namespace {

struct Guid {
    uint32_t d1;
    uint16_t d2;
    uint16_t d3;
    uint8_t d4[8];
};

template <typename Fn>
Fn Slot(void* obj, int index) {
    void** vtbl = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vtbl[index]);
}

void BLACKWALL_GDK_CALLBACK DummyAppStateCb(uint8_t, void*) {}

void SetEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value != nullptr ? value : "");
#else
    if (value != nullptr) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

}  // namespace

int main() {
    // 1. InitializeApiImplEx2 & App Lifecycle Notifications
    CHECK(InitializeApiImplEx2(26100, 1, 0, nullptr) == XGR_S_OK);
    {
        uintptr_t reg1 = 0, reg2 = 0;
        CHECK(RegisterAppStateChangeNotification(nullptr, nullptr, &reg1) != 0u);
        CHECK(RegisterAppStateChangeNotification(&DummyAppStateCb, nullptr, &reg1) == 0u);
        CHECK(reg1 != 0);
        UnregisterAppStateChangeNotification(reg1);

        CHECK(RegisterAppConstrainedChangeNotification(&DummyAppStateCb, nullptr, &reg2) == 0u);
        CHECK(reg2 != 0 && reg2 != reg1);
        UnregisterAppConstrainedChangeNotification(reg2);
    }

    // 2. Five new QueryApiImpl runtime areas
    {
        using FnRelease = uint32_t(BLACKWALL_GDK_CALLBACK*)(void*);

        // XStore
        constexpr Guid kApiStore = {0x0DD112ACu, 0x7C24u, 0x448Cu, {0xB9, 0x2B, 0x39, 0x60, 0xFB, 0x5B, 0xD3, 0x0C}};
        constexpr Guid kIidStore2026 = {0xB09D803Cu, 0x2414u, 0x4A05u, {0x82, 0xC6, 0x66, 0xDF, 0xDC, 0x9E, 0x9A, 0x44}};
        void* store = nullptr;
        CHECK(QueryApiImpl(&kApiStore, &kIidStore2026, &store) == XGR_S_OK && store != nullptr);

        using FnCreateCtx = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, void*, void**);
        using FnClose = void(BLACKWALL_GDK_CALLBACK*)(void*, void*);
        using FnGameLicAsync = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, void*, XAsyncBlock*);
        struct StoreGameLic {
            char sku[18];
            bool active;
            bool trial_owned;
            bool disc;
            bool trial;
            uint32_t rem;
            char uid[64];
            int64_t exp;
        };
        using FnGameLicRes = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XAsyncBlock*, StoreGameLic*);
        using FnPkgId = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, size_t, char*);

        void* ctx = nullptr;
        CHECK(Slot<FnCreateCtx>(store, 3)(store, nullptr, &ctx) == XGR_S_OK && ctx != nullptr);
        XAsyncBlock ab{};
        CHECK(Slot<FnGameLicAsync>(store, 28)(store, ctx, &ab) == XGR_S_OK);
        StoreGameLic lic{};
        CHECK(Slot<FnGameLicRes>(store, 29)(store, &ab, &lic) == XGR_S_OK);
        CHECK(lic.active);
        char pkg_id[128] = {};
        CHECK(Slot<FnPkgId>(store, 65)(store, "0001", sizeof(pkg_id), pkg_id) == XGR_S_OK);
        CHECK(std::strlen(pkg_id) > 0);
        Slot<FnClose>(store, 4)(store, ctx);
        CHECK(Slot<FnRelease>(store, 2)(store) == 0u);

        // XGameUI
        constexpr Guid kApiGameUi = {0xDFCD4649u, 0x4FF8u, 0x4043u, {0xBA, 0x07, 0x35, 0xD6, 0x07, 0xDF, 0x98, 0xB0}};
        constexpr Guid kIidGameUi2026 = {0xEAF669DFu, 0x5542u, 0x4590u, {0x99, 0xA3, 0x8D, 0xC0, 0x61, 0xF8, 0x37, 0xCC}};
        void* ui = nullptr;
        CHECK(QueryApiImpl(&kApiGameUi, &kIidGameUi2026, &ui) == XGR_S_OK && ui != nullptr);
        using FnTextAsync = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XAsyncBlock*, const char*, const char*, const char*, uint32_t, uint32_t);
        using FnTextSize = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XAsyncBlock*, uint32_t*);
        using FnTextRes = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XAsyncBlock*, uint32_t, char*, uint32_t*);
        XAsyncBlock ui_ab{};
        CHECK(Slot<FnTextAsync>(ui, 17)(ui, &ui_ab, "Name", "Enter", "Player1", 0, 32) == XGR_S_OK);
        CHECK(XAsyncGetStatus(&ui_ab, true) == XGR_S_OK);
        uint32_t tsz = 0;
        CHECK(Slot<FnTextSize>(ui, 18)(ui, &ui_ab, &tsz) == XGR_S_OK && tsz == 8u);
        char tbuf[32] = {};
        uint32_t tused = 0;
        CHECK(Slot<FnTextRes>(ui, 19)(ui, &ui_ab, sizeof(tbuf), tbuf, &tused) == XGR_S_OK);
        CHECK(std::strcmp(tbuf, "Player1") == 0);
        CHECK(Slot<FnRelease>(ui, 2)(ui) == 0u);

        // XPersistentLocalStorage
        constexpr Guid kApiStorage = {0xF4FAF4D4u, 0x2D04u, 0x4FCEu, {0xB3, 0xE0, 0x47, 0x4A, 0x71, 0x3A, 0x3E, 0x84}};
        constexpr Guid kIidStorage2026 = {0x41A4E10Cu, 0x5A7Eu, 0x41D9u, {0x8C, 0x37, 0x37, 0xBD, 0xE6, 0x2A, 0x07, 0xD6}};
        void* pls = nullptr;
        CHECK(QueryApiImpl(&kApiStorage, &kIidStorage2026, &pls) == XGR_S_OK && pls != nullptr);
        using FnPathSize = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, size_t*);
        using FnPath = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, size_t, char*, size_t*);
        size_t psz = 0;
        CHECK(Slot<FnPathSize>(pls, 3)(pls, &psz) == XGR_S_OK && psz > 1u);
        std::string pbuf(psz, '\0');
        CHECK(Slot<FnPath>(pls, 4)(pls, pbuf.size(), pbuf.data(), nullptr) == XGR_S_OK);
        CHECK(Slot<FnRelease>(pls, 2)(pls) == 0u);

        // XDisplay (HDR + Shell + Capture)
        constexpr Guid kApiHdr = {0x03F0FE74u, 0xFDD9u, 0x4E5Cu, {0xB6, 0x30, 0xF9, 0x33, 0x9C, 0x47, 0xAC, 0xC5}};
        constexpr Guid kIidHdr = {0x35F07670u, 0x706Eu, 0x4BFBu, {0x94, 0x76, 0x09, 0x07, 0x98, 0xC5, 0xEB, 0xF3}};
        void* hdr = nullptr;
        CHECK(QueryApiImpl(&kApiHdr, &kIidHdr, &hdr) == XGR_S_OK && hdr != nullptr);
        using FnTryHdr = int32_t(BLACKWALL_GDK_CALLBACK*)(void*, uint32_t*, void*);
        uint32_t hdr_mode = 99u;
        CHECK(Slot<FnTryHdr>(hdr, 3)(hdr, &hdr_mode, nullptr) == XGR_S_OK && hdr_mode == 0u);
        CHECK(Slot<FnRelease>(hdr, 2)(hdr) == 0u);

        constexpr Guid kApiShell = {0x1B339674u, 0x328Du, 0x4283u, {0xA2, 0x00, 0x31, 0x71, 0xF1, 0x8D, 0x36, 0x39}};
        void* shell = nullptr;
        CHECK(QueryApiImpl(&kApiShell, &kApiShell, &shell) == XGR_S_OK && shell != nullptr);
        // There is no shell to launch a URI in: the slot reports E_NOTIMPL
        // instead of claiming the launch succeeded.
        using FnLaunchUri = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XUserHandle, const char*);
        CHECK(Slot<FnLaunchUri>(shell, 3)(shell, nullptr, "https://example.invalid") == XGR_E_NOTIMPL);
        CHECK(Slot<FnRelease>(shell, 2)(shell) == 0u);

        constexpr Guid kApiCapture = {0xA4F1AEE2u, 0x4BF1u, 0x4485u, {0xB0, 0x08, 0xA7, 0xC2, 0x6D, 0x52, 0xAC, 0x27}};
        void* cap = nullptr;
        CHECK(QueryApiImpl(&kApiCapture, &kApiCapture, &cap) == XGR_S_OK && cap != nullptr);
        using FnScreenshot = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*);
        // Issue #1227: with no presented frame behind it the Capture slot
        // fails closed (the bridge is not loaded in this device-free test) and
        // records no path; the slot's written-path getter stays empty.
        CHECK(Slot<FnScreenshot>(cap, 3)(cap, "shot.png") == XGR_E_FAIL);
        using FnPathSize = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, size_t*);
        size_t cap_path_size = 0;
        CHECK(Slot<FnPathSize>(cap, 4)(cap, &cap_path_size) == XGR_E_NOTFOUND);
        CHECK(Slot<FnRelease>(cap, 2)(cap) == 0u);

        // XSpeechSynthesizer
        constexpr Guid kApiSpeech = {0x3E241977u, 0x6237u, 0x41E9u, {0x85, 0x59, 0x10, 0x2C, 0x2D, 0x99, 0x83, 0xF1}};
        constexpr Guid kIidSpeech = {0xD722B373u, 0x8C4Du, 0x4692u, {0x9E, 0x51, 0xD6, 0xAD, 0x9B, 0x37, 0xAA, 0x7D}};
        void* speech = nullptr;
        CHECK(QueryApiImpl(&kApiSpeech, &kIidSpeech, &speech) == XGR_S_OK && speech != nullptr);
        using FnSpeechCreate = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, void**);
        using FnSpeechStream = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, void*, const char*, void**);
        using FnSpeechSize = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, void*, size_t*);
        void* synth = nullptr;
        void* stream = nullptr;
        size_t sbytes = 0;
        CHECK(Slot<FnSpeechCreate>(speech, 9)(speech, &synth) == XGR_S_OK && synth != nullptr);
        CHECK(Slot<FnSpeechStream>(speech, 13)(speech, synth, "Hello", &stream) == XGR_S_OK && stream != nullptr);
        CHECK(Slot<FnSpeechSize>(speech, 15)(speech, stream, &sbytes) == XGR_S_OK && sbytes == 44u);
        CHECK(Slot<FnRelease>(speech, 2)(speech) == 0u);
    }

    // 2b. GDK runtime COM parity (#151): the XPackage mount / chunk / monitor /
    //     write-stats slots and the XNetworking slots answer from the offline
    //     state instead of E_NOTIMPL.
    {
        using FnRelease = uint32_t(BLACKWALL_GDK_CALLBACK*)(void*);

        // -- XPackage {AF406016}, asked for by the later interface id a title
        //    built against a newer GDK uses.
        constexpr Guid kApiPackage = {0xAF406016u, 0xE850u, 0x4AA8u, {0xA8, 0x8D, 0x2F, 0x3D, 0xCB, 0x9D, 0xAC, 0x7E}};
        constexpr Guid kIidPackageLater = {0xF92D8712u, 0x2B27u, 0x4D8Au, {0xBF, 0x01, 0x11, 0xA6, 0xF8, 0xE3, 0xEB, 0x42}};
        void* package = nullptr;
        CHECK(QueryApiImpl(&kApiPackage, &kIidPackageLater, &package) == XGR_S_OK && package != nullptr);

        using FnIsPackaged = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, bool*);
        using FnPackageId = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, size_t, char*);
        using FnPackageKind = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, uint32_t*);
        using FnFindChunk = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, uint32_t, const void*, uint32_t*);
        using FnEstimate = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, uint32_t, const void*, uint64_t*, void*);
        using FnCreateMonitor = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, uint32_t, const void*, uint32_t, XTaskQueueHandle, uint64_t*);
        using FnProgress = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, uint64_t, XPackageInstallationProgress*);
        using FnRegProgress = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, uint64_t, XTaskQueueHandle, void*, void*, XTaskQueueRegistrationToken*);
        using FnUnregProgress = bool(BLACKWALL_GDK_CALLBACK*)(void*, XTaskQueueRegistrationToken, bool);
        using FnCloseMonitor = bool(BLACKWALL_GDK_CALLBACK*)(void*, uint64_t);
        using FnMount = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, uint64_t*);
        using FnMountAsync = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, XAsyncBlock*);
        using FnMountResult = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XAsyncBlock*, uint64_t*);
        using FnCloseMount = bool(BLACKWALL_GDK_CALLBACK*)(void*, uint64_t);
        using FnMountPathSize = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, uint64_t, size_t*);
        using FnMountPath = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, uint64_t, size_t, char*, size_t*);
        using FnWriteStats = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XPackageWriteStats*);
        using FnInstall = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, uint32_t,
                                                              const XPackageChunkSelector*, uint32_t, bool,
                                                              XTaskQueueHandle, uint64_t*);
        using FnUninstallPackage = bool(BLACKWALL_GDK_CALLBACK*)(void*, const char*);

        bool packaged = false;
        CHECK(Slot<FnIsPackaged>(package, 3)(package, &packaged) == XGR_S_OK && packaged);
        char package_id[128] = {};
        CHECK(Slot<FnPackageId>(package, 4)(package, sizeof(package_id), package_id) == XGR_S_OK);
        CHECK(std::strlen(package_id) > 0u);
        char too_small[4] = {};
        CHECK(Slot<FnPackageId>(package, 4)(package, sizeof(too_small), too_small) ==
              static_cast<XGameResult>(0x8007007Au));
        uint32_t package_kind = 99u;
        CHECK(Slot<FnPackageKind>(package, 5)(package, package_id, &package_kind) == XGR_S_OK &&
              package_kind == 0u);
        CHECK(Slot<FnPackageKind>(package, 5)(package, package_id, nullptr) == XGR_E_POINTER);

        // Chunk availability: the running package is installed and Ready, and
        // anything else cannot be downloaded at all, so a title never waits on
        // an install the shim cannot perform.
        uint32_t availability = 99u;
        CHECK(Slot<FnFindChunk>(package, 8)(package, package_id, 0, nullptr, &availability) == XGR_S_OK);
        CHECK(availability == XPackageChunkAvailability_Ready);
        CHECK(Slot<FnFindChunk>(package, 8)(package, "Blackwall.Other_1.0.0.0_x64__8wekyb3d8bbwe", 0,
                                          nullptr, &availability) == XGR_S_OK);
        CHECK(availability == XPackageChunkAvailability_Unavailable);
        CHECK(Slot<FnFindChunk>(package, 8)(package, package_id, 1, nullptr, &availability) ==
              XGR_E_INVALIDARG);
        CHECK(Slot<FnFindChunk>(package, 8)(package, package_id, 0, nullptr, nullptr) == XGR_E_POINTER);

        uint64_t download_size = 1ull;
        CHECK(Slot<FnEstimate>(package, 9)(package, package_id, 0, nullptr, &download_size, nullptr) ==
              XGR_S_OK);
        CHECK(download_size == 0ull);

        // Installation monitor: complete and launchable on its first read, with
        // a progress registration that hands out a token the unregister accepts.
        uint64_t monitor = 0;
        CHECK(Slot<FnCreateMonitor>(package, 13)(package, package_id, 0, nullptr, 250u, nullptr,
                                                 &monitor) == XGR_S_OK);
        CHECK(monitor != 0ull);
        XPackageInstallationProgress progress{};
        CHECK(Slot<FnProgress>(package, 12)(package, monitor, &progress) == XGR_S_OK);
        CHECK(progress.launchable == 1u);
        CHECK(progress.totalChunks > 0u && progress.installedChunks == progress.totalChunks);
        CHECK(Slot<FnProgress>(package, 12)(package, 0ull, &progress) == XGR_E_HANDLE);
        XTaskQueueRegistrationToken progress_token{};
        CHECK(Slot<FnRegProgress>(package, 16)(package, monitor, nullptr, nullptr,
                                               reinterpret_cast<void*>(0x1), &progress_token) == XGR_S_OK);
        CHECK(progress_token.token != 0ull);
        CHECK(Slot<FnUnregProgress>(package, 38)(package, progress_token, false));
        CHECK(Slot<FnCloseMonitor>(package, 15)(package, monitor));
        CHECK(!Slot<FnCloseMonitor>(package, 15)(package, monitor));

        // Mount, its path, and the close that stops the handle resolving.
        uint64_t mount = 0;
        CHECK(Slot<FnMount>(package, 23)(package, package_id, &mount) == XGR_S_OK && mount != 0ull);
        size_t path_size = 0;
        CHECK(Slot<FnMountPathSize>(package, 27)(package, mount, &path_size) == XGR_S_OK && path_size > 1u);
        std::string mount_path(path_size, '\0');
        size_t path_used = 0;
        CHECK(Slot<FnMountPath>(package, 31)(package, mount, mount_path.size(), mount_path.data(),
                                             &path_used) == XGR_S_OK);
        CHECK(path_used == path_size && mount_path.back() == '\0');
        char short_path[2] = {};
        CHECK(Slot<FnMountPath>(package, 31)(package, mount, sizeof(short_path), short_path, nullptr) ==
              static_cast<XGameResult>(0x8007007Au));
        CHECK(Slot<FnCloseMount>(package, 26)(package, mount));
        CHECK(Slot<FnMountPathSize>(package, 27)(package, mount, &path_size) == XGR_E_HANDLE);

        XAsyncBlock mount_async{};
        uint64_t async_mount = 0;
        CHECK(Slot<FnMountAsync>(package, 24)(package, package_id, &mount_async) == XGR_S_OK);
        CHECK(XAsyncGetStatus(&mount_async, true) == XGR_S_OK);
        CHECK(Slot<FnMountResult>(package, 25)(package, &mount_async, &async_mount) == XGR_S_OK);
        CHECK(async_mount != 0ull);
        CHECK(Slot<FnCloseMount>(package, 26)(package, async_mount));
        CHECK(Slot<FnMountAsync>(package, 24)(package, nullptr, &mount_async) == XGR_E_INVALIDARG);

        // Write stats: nothing has been written on the package's behalf.
        XPackageWriteStats write_stats{};
        write_stats.bytesWritten = 7ull;
        write_stats.writeCount = 3u;
        CHECK(Slot<FnWriteStats>(package, 32)(package, &write_stats) == XGR_S_OK);
        CHECK(write_stats.bytesWritten == 0ull && write_stats.writeCount == 0u);
        CHECK(Slot<FnWriteStats>(package, 32)(package, nullptr) == XGR_E_POINTER);

        // The install and uninstall slots (issue #636) answer from the same
        // offline model: the running package's chunks are already held, so the
        // install succeeds with a complete monitor, and uninstalling the running
        // package answers the documented false.
        const XPackageChunkSelector tag_selector{XPackageChunkSelectorType_Tag, 0u, "BigMaps"};
        uint64_t install_monitor = 0;
        CHECK(Slot<FnInstall>(package, 17)(package, package_id, 1, &tag_selector, 1000u, false,
                                           nullptr, &install_monitor) == XGR_S_OK);
        CHECK(install_monitor != 0ull);
        XPackageInstallationProgress installed{};
        CHECK(Slot<FnProgress>(package, 12)(package, install_monitor, &installed) == XGR_S_OK);
        CHECK(installed.launchable == 1u && installed.installedChunks == installed.totalChunks);
        CHECK(Slot<FnCloseMonitor>(package, 15)(package, install_monitor));
        CHECK(!Slot<FnUninstallPackage>(package, 34)(package, package_id));
        CHECK(Slot<FnRelease>(package, 2)(package) == 0u);

        // -- XNetworking {37E56907}: a network that is up and unrestricted.
        constexpr Guid kApiNetwork = {0x37E56907u, 0x2F10u, 0x41E8u,
                                      {0xB7, 0x2F, 0x36, 0xED, 0xB1, 0x85, 0x33, 0x1A}};
        constexpr Guid kIidNetworkLater = {0xBF2346B2u, 0x39AFu, 0x4658u,
                                           {0xB5, 0xEA, 0x44, 0x71, 0x3C, 0x7E, 0x83, 0xB3}};
        void* network = nullptr;
        CHECK(QueryApiImpl(&kApiNetwork, &kIidNetworkLater, &network) == XGR_S_OK && network != nullptr);

        using FnPort = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, uint16_t*);
        using FnLevel = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, uint32_t*);
        using FnHint = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, void*);
        using FnBoolOut = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, bool*);
        using FnNetRegister = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XTaskQueueHandle, void*, void*,
                                                                   XTaskQueueRegistrationToken*);
        using FnNetUnregister = bool(BLACKWALL_GDK_CALLBACK*)(void*, XTaskQueueRegistrationToken, bool);
        using FnNetAsync = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, XAsyncBlock*);
        using FnAsyncSize = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XAsyncBlock*, size_t*);
        using FnPortResult = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XAsyncBlock*, uint16_t*);
        using FnSecurityResult = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, XAsyncBlock*, size_t, void*, size_t*);

        uint16_t port = 0;
        CHECK(Slot<FnPort>(network, 5)(network, nullptr, &port) == XGR_S_OK && port == 3074u);
        CHECK(Slot<FnPort>(network, 5)(network, nullptr, nullptr) == XGR_E_POINTER);
        // Connectivity is gated on BLACKWALL_NET_HOST_SOCKETS: with host sockets
        // off (the default) the shim is on its offline fallback and reports
        // local-only connectivity, and only an exact "1" reports internet access.
        auto* get_level = Slot<FnLevel>(network, 8);
        auto* get_hint = Slot<FnHint>(network, 15);
        SetEnvVar("BLACKWALL_NET_HOST_SOCKETS", "");
        uint32_t level = 0;
        CHECK(get_level(network, &level) == XGR_S_OK && level == 1u);  // local-only
        uint8_t offline_hint[16] = {};
        CHECK(get_hint(network, offline_hint) == XGR_S_OK);
        CHECK(offline_hint[0] == 1u && offline_hint[1] == 0u && offline_hint[0x0c] == 1u);
        CHECK(get_level(network, nullptr) == XGR_E_POINTER);

        SetEnvVar("BLACKWALL_NET_HOST_SOCKETS", "1");
        CHECK(get_level(network, &level) == XGR_S_OK && level == 2u);
        uint8_t hint[16] = {};
        CHECK(get_hint(network, hint) == XGR_S_OK);
        CHECK(hint[0] == 2u && hint[1] == 0u && hint[0x0c] == 1u);
        uint32_t cost = 99u;
        CHECK(Slot<FnLevel>(network, 13)(network, &cost) == XGR_S_OK && cost == 0u);
        bool initialized = false;
        CHECK(Slot<FnBoolOut>(network, 9)(network, &initialized) == XGR_S_OK && initialized);
        CHECK(get_hint(network, nullptr) == XGR_E_POINTER);

        // Any value other than exact "1" (such as "0" or "true") stays offline.
        SetEnvVar("BLACKWALL_NET_HOST_SOCKETS", "true");
        CHECK(get_level(network, &level) == XGR_S_OK && level == 1u);
        SetEnvVar("BLACKWALL_NET_HOST_SOCKETS", "");

        // Certificate verification has no TLS stack behind it, so the slot
        // refuses as unimplemented instead of claiming a verified chain.
        using FnVerifyCert = XGameResult(BLACKWALL_GDK_CALLBACK*)(void*, const char*, const void*);
        CHECK(Slot<FnVerifyCert>(network, 20)(network, "example.invalid", nullptr) == XGR_E_NOTIMPL);

        // The three change notifications hand out tokens and accept them back.
        XTaskQueueRegistrationToken level_token{};
        CHECK(Slot<FnNetRegister>(network, 6)(network, nullptr, nullptr, reinterpret_cast<void*>(0x1),
                                              &level_token) == XGR_S_OK);
        CHECK(Slot<FnNetUnregister>(network, 7)(network, level_token, false));
        XTaskQueueRegistrationToken hint_token{};
        CHECK(Slot<FnNetRegister>(network, 14)(network, nullptr, nullptr, reinterpret_cast<void*>(0x1),
                                               &hint_token) == XGR_S_OK);
        CHECK(hint_token.token != level_token.token);
        CHECK(Slot<FnNetUnregister>(network, 22)(network, hint_token, true));
        XTaskQueueRegistrationToken port_token{};
        CHECK(Slot<FnNetRegister>(network, 21)(network, nullptr, nullptr, reinterpret_cast<void*>(0x1),
                                              &port_token) == XGR_S_OK);
        CHECK(Slot<FnNetUnregister>(network, 17)(network, port_token, false));
        CHECK(Slot<FnNetRegister>(network, 6)(network, nullptr, nullptr, nullptr, &level_token) ==
              XGR_E_INVALIDARG);

        // The async port query answers the same port the synchronous one does.
        XAsyncBlock port_async{};
        uint16_t async_port = 0;
        CHECK(Slot<FnNetAsync>(network, 16)(network, nullptr, &port_async) == XGR_S_OK);
        CHECK(XAsyncGetStatus(&port_async, true) == XGR_S_OK);
        size_t port_size = 0;
        CHECK(Slot<FnAsyncSize>(network, 18)(network, &port_async, &port_size) == XGR_S_OK &&
              port_size == sizeof(uint16_t));
        CHECK(Slot<FnPortResult>(network, 19)(network, &port_async, &async_port) == XGR_S_OK &&
              async_port == 3074u);

        // The security description is reported, not refused: no restriction.
        XAsyncBlock security_async{};
        uint8_t security[32] = {};
        size_t security_size = 0;
        size_t security_used = 0;
        CHECK(Slot<FnNetAsync>(network, 10)(network, nullptr, &security_async) == XGR_S_OK);
        CHECK(XAsyncGetStatus(&security_async, true) == XGR_S_OK);
        CHECK(Slot<FnAsyncSize>(network, 11)(network, &security_async, &security_size) == XGR_S_OK &&
              security_size == 16u);
        CHECK(Slot<FnSecurityResult>(network, 12)(network, &security_async, sizeof(security), security,
                                                 &security_used) == XGR_S_OK);
        CHECK(security_used == 16u && security[0] == 0u);

        CHECK(Slot<FnRelease>(network, 2)(network) == 0u);
    }

    // 2c. Typed offline XWinRT projections (#151): a modelled class answers a
    //     class-shaped interface instead of an empty IInspectable shell.
    {
        void* factory = nullptr;
        CHECK(XWinRTGetActivationFactory("Windows.Storage.ApplicationData",
                                         &XWinRTIid_IActivationFactory, &factory) == XGR_S_OK);
        auto* activation = static_cast<XWinRTIActivationFactory*>(factory);
        XWinRTIInspectable* instance = nullptr;
        CHECK(activation->lpVtbl->ActivateInstance(activation, &instance) == XGR_S_OK &&
              instance != nullptr);

        XWinRTGuid class_iid{};
        XWinRTGuid other_iid{};
        XWinRTGuid again{};
        CHECK(XWinRTTypedInterfaceIid("Windows.Storage.ApplicationData", &class_iid) == XGR_S_OK);
        CHECK(XWinRTTypedInterfaceIid("Windows.Gaming.Input.Gamepad", &other_iid) == XGR_S_OK);
        CHECK(std::memcmp(&class_iid, &other_iid, sizeof(class_iid)) != 0);
        CHECK(XWinRTTypedInterfaceIid("Windows.Storage.ApplicationData", &again) == XGR_S_OK);
        CHECK(std::memcmp(&again, &class_iid, sizeof(again)) == 0);
        CHECK(XWinRTTypedInterfaceIid(nullptr, &again) == XGR_E_POINTER);
        CHECK(XWinRTTypedInterfaceIid("", &again) == XGR_E_INVALIDARG);

        // The class's own projection: the same object, read back through the
        // typed vtable, reports the snapshot GetOfflineClassInfo reports.
        void* typed = nullptr;
        CHECK(instance->lpVtbl->QueryInterface(instance, &class_iid, &typed) == XGR_S_OK);
        CHECK(typed == instance);
        auto* projection = static_cast<XWinRTTypedInterface*>(typed);
        uint32_t typed_kind = 99u;
        uint32_t typed_count = 99u;
        bool is_offline = false;
        CHECK(projection->lpVtbl->GetClassKind(projection, &typed_kind) == XGR_S_OK &&
              typed_kind == XWinRTOfflineClassKind_Storage);
        CHECK(projection->lpVtbl->GetItemCount(projection, &typed_count) == XGR_S_OK &&
              typed_count == 1u);
        CHECK(projection->lpVtbl->GetIsOffline(projection, &is_offline) == XGR_S_OK && is_offline);
        CHECK(projection->lpVtbl->GetClassKind(projection, nullptr) == XGR_E_POINTER);
        CHECK(projection->lpVtbl->GetItemCount(projection, nullptr) == XGR_E_POINTER);
        CHECK(projection->lpVtbl->GetIsOffline(projection, nullptr) == XGR_E_POINTER);

        // The shared projection answers too, and another class's id does not.
        CHECK(instance->lpVtbl->QueryInterface(instance, &XWinRTIid_ITypedOfflineObject, &typed) ==
              XGR_S_OK && typed == instance);
        typed = reinterpret_cast<void*>(0x1);
        CHECK(instance->lpVtbl->QueryInterface(instance, &other_iid, &typed) == XGR_E_NOINTERFACE);
        CHECK(typed == nullptr);

        // Three references are held: the instance handed out by the factory and
        // the two QueryInterface answers above.
        CHECK(instance->lpVtbl->Release(instance) == 2u);
        CHECK(instance->lpVtbl->Release(instance) == 1u);
        CHECK(instance->lpVtbl->Release(instance) == 0u);
        CHECK(activation->lpVtbl->IInspectable.Release(static_cast<XWinRTIInspectable*>(factory)) == 0u);

        // A class the shim models as "no device attached" projects that number.
        void* gamepad_factory = nullptr;
        CHECK(XWinRTGetActivationFactory("Windows.Gaming.Input.Gamepad", &XWinRTIid_IActivationFactory,
                                         &gamepad_factory) == XGR_S_OK);
        auto* gamepad_activation = static_cast<XWinRTIActivationFactory*>(gamepad_factory);
        XWinRTIInspectable* gamepad = nullptr;
        CHECK(gamepad_activation->lpVtbl->ActivateInstance(gamepad_activation, &gamepad) == XGR_S_OK);
        CHECK(gamepad->lpVtbl->QueryInterface(gamepad, &other_iid, &typed) == XGR_S_OK);
        projection = static_cast<XWinRTTypedInterface*>(typed);
        CHECK(projection->lpVtbl->GetClassKind(projection, &typed_kind) == XGR_S_OK &&
              typed_kind == XWinRTOfflineClassKind_InputDevice);
        CHECK(projection->lpVtbl->GetItemCount(projection, &typed_count) == XGR_S_OK &&
              typed_count == 0u);
        CHECK(gamepad->lpVtbl->Release(gamepad) == 1u);
        CHECK(gamepad->lpVtbl->Release(gamepad) == 0u);
        CHECK(gamepad_activation->lpVtbl->IInspectable.Release(
                  static_cast<XWinRTIInspectable*>(gamepad_factory)) == 0u);
    }

    // 3. xapu.dll & chad.dll audio co-processor shims
    {
        XAPU_CONNECT_INPUT in{};
        in.Size = sizeof(in);
        in.MaxPendingCommands = 64u;
        XAPU_CONNECT_OUTPUT out{};
        out.Size = sizeof(out);
        XAPU_CONNECTION_HANDLE apu = nullptr;
        CHECK(XApuConnect(&in, &out, &apu) == 0 && apu != nullptr);

        uint8_t payload[16] = {1, 2, 3, 4};
        XAPU_COMMAND_ID cmd{};
        cmd.CommandType = 1u;
        cmd.StreamId = 7u;
        cmd.UserContext = 0x42ull;
        cmd.InputBuffer = payload;
        cmd.InputSize = sizeof(payload);
        uint32_t total = 0;
        CHECK(XApuEnqueueCommand(apu, &cmd, &total) == 0 && total == 1u);

        uint32_t res_count = 0;
        CHECK(XApuGetResultCount(apu, &res_count) == 1u && res_count == 1u);
        XAPU_RESULT pkt{};
        CHECK(XApuDequeueResult(apu, &pkt) == 0 && pkt.StreamId == 7u && pkt.UserContext == 0x42ull && pkt.Status == 0);
        CHECK(XApuDisconnect(apu) == 0);

        XDSP_HANDLE dsp = nullptr;
        CHECK(XDspConnectWithMaximumStreamLimit(nullptr, 0u, 2u, 64u, 8u, &dsp) == 0 && dsp != nullptr);
        XDSP_STREAM_DESC sdesc{2u, 48000u, 256u, 0u};
        const XDSP_STREAM_STATUS* sstatus = nullptr;
        XDSP_STREAM_HANDLE stream = nullptr;
        CHECK(XDspActivate(dsp, &sdesc, &sstatus, &stream) == 0 && stream != nullptr && sstatus != nullptr);

        float in_pcm[4] = {0.25f, -0.5f, 0.75f, 1.0f};
        float out_pcm[4] = {};
        XDSP_COMMAND dcmd{1u, 0u, in_pcm, out_pcm, 4u, 0u};
        uint32_t ticket = 0;
        CHECK(XDspSubmitCommand(stream, &dcmd, &ticket) == 0 && ticket >= 1u);
        CHECK(sstatus->CompletedTicket == ticket);
        CHECK(XDspDeactivate(stream) == 0);
        CHECK(XDspDisconnect(dsp) == 0);
    }

    // 4. xg_xs XGSuggestSwizzleMode & XGCreateTextureComputer
    {
        XG_RESOURCE_DESC rdesc{};
        rdesc.Dimension = 3u;  // Texture2D
        rdesc.Width = 256u;
        rdesc.Height = 256u;
        rdesc.DepthOrArraySize = 1u;
        rdesc.MipLevels = 9u;
        rdesc.Format = 28u;  // R8G8B8A8_UNORM
        rdesc.SampleDesc.Count = 1u;
        uint32_t swiz = 0;
        CHECK(XGSuggestSwizzleMode(&rdesc, 0u, &swiz) == 0);
        CHECK(swiz == XG_SWIZZLE_MODE_4KB_S || swiz == 27u);
        void* comp = nullptr;
        CHECK(XGCreateTextureComputer(&rdesc, &comp) == 0 && comp != nullptr);
        using RefFn = uint32_t(BLACKWALL_XG_CALL*)(void*);
        using SizeFn = uint64_t(BLACKWALL_XG_CALL*)(void*);
        CHECK(Slot<SizeFn>(comp, 3)(comp) == 0x56000ull);
        CHECK(Slot<RefFn>(comp, 1)(comp) == 0u);
    }

    // 5. Console xmem.dll physical page table, query, working set, transfer
    {
        CHECK(XMemIsToolsMemAvailable() == 0);

        size_t count = 2u;
        size_t pages[2] = {};
        CHECK(XMemAllocatePhysicalPages(3ull, &count, pages) == 1);
        CHECK(pages[0] != 0 && (pages[0] % 16u) == 0u);
        CHECK(pages[1] == pages[0] + 16u);

        // Reserve 128 KiB 64 KiB-page placeholder and map the 2 physical pages into it.
        constexpr uint32_t kReserve64k = 0x00002000u | 0x20400000u;
        void* base = XMemVirtualAlloc(nullptr, 2u * 65536u, kReserve64k, 3ull, 0x01u);
        CHECK(base != nullptr);
        CHECK(XMemMapPhysicalPages(base, 2u, pages) == base);
        auto* bytes = static_cast<uint8_t*>(base);
        bytes[0] = 0xA5u;
        bytes[65536u] = 0x5Au;
        CHECK(bytes[0] == 0xA5u && bytes[65536u] == 0x5Au);

        XMEM_MEMORY_BASIC_INFORMATION mbi{};
        CHECK(XMemVirtualQuery(nullptr, base, &mbi) == 1);
        CHECK(mbi.XMemFlags == 3ull);

        XMEM_WORKING_SET_STATISTICS ws0{};
        CHECK(XMemGetWorkingSetStatistics(0u, &ws0) == 1);
        CHECK(ws0.TitleLimit > 0 && ws0.PhysicalPages >= 2u);

        CHECK(XMemTransferMemory(0u, 1024u * 1024u) == 1);  // rounds up to 2 MiB
        XMEM_WORKING_SET_STATISTICS ws1{};
        CHECK(XMemGetWorkingSetStatistics(0u, &ws1) == 1);
        CHECK(ws0.TitleLimit - ws1.TitleLimit == 2u * 1024u * 1024u);

        CHECK(XMemMapPhysicalPages(base, 2u, nullptr) == base);  // unmap
        void* scatter_addrs[2] = {base, static_cast<uint8_t*>(base) + 65536u};
        size_t scatter_pages[2] = {pages[1], pages[0]};
        CHECK(XMemMapPhysicalPagesScatter(scatter_addrs, 2u, scatter_pages) == 1);
        CHECK(XMemMapPhysicalPages(base, 2u, nullptr) == base);
        CHECK(XMemFreePhysicalPages(2u, pages) == 1);
        CHECK(XMemVirtualFree(base, 0u, 0x8000u));
    }

    // 6. Dynamically verify xmem.dll & all 16 MSVC-mangled XboxBvhBuilder.dll exports
#if defined(_WIN32)
    {
        HMODULE xmem_dll = LoadLibraryA("xmem.dll");
        CHECK(xmem_dll != nullptr);
        CHECK(GetProcAddress(xmem_dll, "XMemAllocatePhysicalPages") != nullptr);
        CHECK(GetProcAddress(xmem_dll, "XMemMapPhysicalPagesScatter") != nullptr);
        CHECK(GetProcAddress(xmem_dll, "XMemVirtualQuery") != nullptr);
        CHECK(GetProcAddress(xmem_dll, "XMemGetWorkingSetStatistics") != nullptr);
        CHECK(GetProcAddress(xmem_dll, "XMemTransferMemory") != nullptr);
        CHECK(GetProcAddress(xmem_dll, "XMemIsToolsMemAvailable") != nullptr);
        FreeLibrary(xmem_dll);

        HMODULE bvh_dll = LoadLibraryA("XboxBvhBuilder.dll");
        CHECK(bvh_dll != nullptr);
        const char* kMangledExports[16] = {
            "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z",
            "??1XboxBvhBuilder@@QEAA@XZ",
            "?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z",
            "?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z",
            "?BuildRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@IPEBUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC@@@Z",
            "?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@IPEBUD3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z",
            "?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_K1W4D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE@@@Z",
            "?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z",
            "?RehydrateRaytracingAccelerationStructureBatchedX@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
            "?RehydrateRaytracingAccelerationStructureX@XboxBvhBuilder@@QEAAJPEAUID3D12Device11@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
            "?ValidateRehydrateAccelerationStructureBuildDesc@XboxBvhBuilder@@QEAAJPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
            "?CpuValidateResultX@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
            "?BuildRaytracingAccelerationStructureBatchedX@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
            "?SerializeRaytracingAccelerationStructureX@XboxBvhBuilder@@QEAAJ_KPEAX_KPEA_K@Z",
            "?RehydrateRaytracingAccelerationStructureFromBlobX@XboxBvhBuilder@@QEAAJ_KPEBX_K_K@Z",
            "?DiscardRaytracingAccelerationStructureX@XboxBvhBuilder@@QEAAJ_K@Z",
        };
        for (const char* sym : kMangledExports) {
            CHECK(GetProcAddress(bvh_dll, sym) != nullptr);
        }

        using CtorFn = void*(*)(void*, void*, bool);
        using DtorFn = void(*)(void*);
        using PrebuildFn = void(*)(void*, const void*, const void*, void*);
        auto ctor = reinterpret_cast<CtorFn>(GetProcAddress(bvh_dll, kMangledExports[0]));
        auto dtor = reinterpret_cast<DtorFn>(GetProcAddress(bvh_dll, kMangledExports[1]));
        auto prebuild = reinterpret_cast<PrebuildFn>(GetProcAddress(bvh_dll, kMangledExports[3]));

        uint64_t obj[3] = {1, 2, 3};
        CHECK(ctor(obj, reinterpret_cast<void*>(0x1234), true) == obj);
        struct Inputs { uint32_t t, f, n, l; uint64_t p; } in{1, 1, 16, 0, 0};
        struct Info { uint64_t res, scratch, upd; } info{};
        prebuild(obj, &in, nullptr, &info);
        CHECK(info.res >= 4096u && info.scratch >= 4096u && info.upd > 0);
        dtor(obj);
        FreeLibrary(bvh_dll);
    }
#endif

    // 7. Zen 2 console_insn decoder, SSE4a bitfield helpers, and VEH registration
    {
        using namespace blackwall::console_insn;

        CHECK(EvalExtrq(0x123456789ABCDEF0ull, 8, 16) == 0xBCull);
        CHECK(EvalExtrq(0x123456789ABCDEF0ull, 0, 0) == 0x123456789ABCDEF0ull);
        CHECK(EvalExtrq(0x8000000000000000ull, 1, 63) == 1ull);
        CHECK(EvalInsertq(0xFFFFFFFFFFFFFFFFull, 0xABull, 8, 8) == 0xFFFFFFFFFFFFABFFull);
        CHECK(EvalInsertq(0ull, 0x1FFull, 4, 60) == 0xF000000000000000ull);
        CHECK(EvalInsertq(0x1111ull, 0xDEADBEEF00000000ull, 0, 0) == 0xDEADBEEF00000000ull);

        const uint8_t clzero[] = {0x0F, 0x01, 0xFC};
        auto d = Decode(clzero, sizeof(clzero));
        CHECK(d && d->kind == Kind::Clzero && d->length == 3u);

        const uint8_t clzero_loop[] = {0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40, 0x4C, 0x39, 0xD0, 0x72, 0xF4};
        d = Decode(clzero_loop, sizeof(clzero_loop));
        CHECK(d && d->kind == Kind::ClzeroLoop && d->length == 12u && d->reg == 10u);

        const uint8_t rdpru[] = {0x0F, 0x01, 0xFD};
        d = Decode(rdpru, sizeof(rdpru));
        CHECK(d && d->kind == Kind::Rdpru && d->length == 3u);

        const uint8_t monitorx[] = {0x0F, 0x01, 0xFA};
        d = Decode(monitorx, sizeof(monitorx));
        CHECK(d && d->kind == Kind::Monitorx && d->length == 3u);

        const uint8_t mwaitx[] = {0x0F, 0x01, 0xFB};
        d = Decode(mwaitx, sizeof(mwaitx));
        CHECK(d && d->kind == Kind::Mwaitx && d->length == 3u);

        const uint8_t clwb_sib[] = {0x66, 0x0F, 0xAE, 0x74, 0x24, 0x08};
        d = Decode(clwb_sib, sizeof(clwb_sib));
        CHECK(d && d->kind == Kind::Clwb && d->length == 6u);

        const uint8_t rdpid_r9[] = {0xF3, 0x41, 0x0F, 0xC7, 0xF9};
        d = Decode(rdpid_r9, sizeof(rdpid_r9));
        CHECK(d && d->kind == Kind::Rdpid && d->length == 5u && d->reg == 9u);

        const uint8_t insertq_imm[] = {0xF2, 0x0F, 0x78, 0xC1, 0x08, 0x10};
        d = Decode(insertq_imm, sizeof(insertq_imm));
        CHECK(d && d->kind == Kind::Insertq && !d->has_src && d->dst == 0u && d->src == 1u && d->len == 8u && d->idx == 16u);

        const uint8_t extrq_reg[] = {0x66, 0x0F, 0x79, 0xCA};
        d = Decode(extrq_reg, sizeof(extrq_reg));
        CHECK(d && d->kind == Kind::Extrq && d->has_src && d->dst == 1u && d->src == 2u);

        const uint8_t invalid_f3[] = {0xF2, 0xF3, 0x0F, 0x78, 0xC1, 0x10, 0x10};
        CHECK(!Decode(invalid_f3, sizeof(invalid_f3)).has_value());

#if defined(_WIN32)
        CHECK(InstallVectoredHandler());
        // Execute a real 12-byte CLZERO loop + RET in RWX memory to verify both
        // native AMD execution and Intel VEH emulation + self-patching.
        void* code_buf = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        void* zero_buf = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        CHECK(code_buf != nullptr && zero_buf != nullptr);
        std::memset(zero_buf, 0xAA, 256);
        // Align code_buf + 16 so the 12-byte loop never crosses a 16-byte boundary
        uint8_t* fn_bytes = static_cast<uint8_t*>(code_buf) + 16;
        // void fn(void* start_rcx, void* end_rdx)
        //   48 89 C8        mov rax, rcx
        //   0F 01 FC        clzero
        //   48 83 C0 40     add rax, 0x40
        //   48 39 D0        cmp rax, rdx
        //   72 F4           jb -12
        //   C3              ret
        const uint8_t prog[] = {
            0x48, 0x89, 0xC8,
            0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40, 0x48, 0x39, 0xD0, 0x72, 0xF4,
            0xC3,
        };
        std::memcpy(fn_bytes, prog, sizeof(prog));
        FlushInstructionCache(GetCurrentProcess(), fn_bytes, sizeof(prog));
        using ZeroLoopFn = void(*)(void*, void*);
        auto zero_fn = reinterpret_cast<ZeroLoopFn>(fn_bytes);
        zero_fn(zero_buf, static_cast<uint8_t*>(zero_buf) + 128);
        for (int i = 0; i < 128; ++i) {
            CHECK(static_cast<uint8_t*>(zero_buf)[i] == 0u);
        }
        CHECK(static_cast<uint8_t*>(zero_buf)[128] == 0xAAu);
        // Run a second time to verify the patched stub (if VEH patched) also works!
        std::memset(zero_buf, 0x55, 128);
        zero_fn(zero_buf, static_cast<uint8_t*>(zero_buf) + 128);
        for (int i = 0; i < 128; ++i) {
            CHECK(static_cast<uint8_t*>(zero_buf)[i] == 0u);
        }
        (void)PatchedSiteCount();
        VirtualFree(zero_buf, 0, MEM_RELEASE);
        VirtualFree(code_buf, 0, MEM_RELEASE);
        RemoveVectoredHandler();
#endif
    }

    UninitializeApiImpl();
    std::cout << "[test_tier12_parity] PASSED\n";
    return 0;
}
