// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/middleware/bink2_abi.h"
#include "blackwall/middleware/ffx_abi.h"
#include "blackwall/net/httpclient_abi.h"
#include "blackwall/net/xcurl_abi.h"
#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_middleware_net] FAILED: " #cond                 \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

namespace {

size_t CurlWriteToString(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* dst = static_cast<std::string*>(userdata);
    const size_t total = size * nmemb;
    dst->append(ptr, total);
    return total;
}

}  // namespace

int main() {
    // 1. Bink2Scarlett.dll
    {
        BINK* bnk = BinkOpen("intro_scarlett.bk2", 0);
        SX_CHECK(bnk != nullptr);
        SX_CHECK(bnk->Width == 320 && bnk->Height == 180);
        SX_CHECK(BinkWait(bnk) == 0);
        SX_CHECK(BinkDoFrame(bnk) == 0);

        std::vector<uint8_t> rgba(static_cast<size_t>(bnk->Width) * bnk->Height * 4ull, 0);
        SX_CHECK(BinkCopyToBuffer(
                     bnk, rgba.data(), static_cast<int32_t>(bnk->Width * 4u),
                     bnk->Height, 0, 0, BINKSURFACE32RGBA) == 0);
        SX_CHECK(rgba[3] == 255);

        BinkNextFrame(bnk);
        SX_CHECK(bnk->FrameNum == 2);
        SX_CHECK(BinkDoFrame(bnk) == 0);
        BinkGoto(bnk, 10, 0);
        SX_CHECK(bnk->FrameNum == 10);
        BinkSetSoundOnOff(bnk, 0);
        BinkSetVolume(bnk, 0, 16384);
        SX_CHECK(BinkPause(bnk, 1) == 1);
        SX_CHECK(BinkWait(bnk) == 1);

        BINKSUMMARY sum{};
        BinkGetSummary(bnk, &sum);
        SX_CHECK(sum.Width == 320 && sum.Height == 180);
        SX_CHECK(sum.TotalPlayedFrames == 2);
        BinkClose(bnk);

        // File-backed KB2 container with frame offset table + Y420 planar YCbCr frame
        const auto bk2_path = std::filesystem::temp_directory_path() / "blackwall_test_y420.bk2";
        {
            std::vector<uint8_t> bk2(44 + 8, 0);
            bk2[0] = 'K'; bk2[1] = 'B'; bk2[2] = '2'; bk2[3] = 'j';
            auto put_u32 = [&](size_t off, uint32_t v) {
                bk2[off + 0] = static_cast<uint8_t>(v & 0xFFu);
                bk2[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
                bk2[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
                bk2[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
            };
            put_u32(8, 1);    // Frames = 1
            put_u32(20, 4);   // Width = 4
            put_u32(24, 4);   // Height = 4
            put_u32(28, 60);  // FPS = 60
            put_u32(32, 1);   // FPS div = 1
            put_u32(44, 52u | 1u);  // Frame 0 offset = 52 (keyframe)
            put_u32(48, 52u + 4u + 16u + 4u + 4u);
            // Frame 0 payload: "Y420" + Y(16 bytes=81) + Cb(4 bytes=90) + Cr(4 bytes=240) -> BT.601 red (~238, 1, 14)
            bk2.insert(bk2.end(), {'Y', '4', '2', '0'});
            bk2.insert(bk2.end(), 16, 81u);
            bk2.insert(bk2.end(), 4, 90u);
            bk2.insert(bk2.end(), 4, 240u);
            std::ofstream out(bk2_path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(bk2.data()), static_cast<std::streamsize>(bk2.size()));
        }
        BINK* bnk_y420 = BinkOpen(bk2_path.string().c_str(), 0);
        SX_CHECK(bnk_y420 != nullptr);
        SX_CHECK(bnk_y420->Width == 4 && bnk_y420->Height == 4 && bnk_y420->FrameRate == 60);
        SX_CHECK(BinkDoFrame(bnk_y420) == 0);
        std::vector<uint8_t> y420_rgba(4 * 4 * 4, 0);
        SX_CHECK(BinkCopyToBuffer(bnk_y420, y420_rgba.data(), 16, 4, 0, 0, BINKSURFACE32RGBA) == 0);
        SX_CHECK(y420_rgba[0] > 200 && y420_rgba[1] < 30 && y420_rgba[2] < 30 && y420_rgba[3] == 255);
        BinkClose(bnk_y420);
        std::error_code ec;
        std::filesystem::remove(bk2_path, ec);

        // File-backed KB2 container with Y42A (YCbCr 4:2:0 + Alpha)
        const auto bk2a_path = std::filesystem::temp_directory_path() / "blackwall_test_y42a.bk2";
        {
            std::vector<uint8_t> bk2(44 + 8, 0);
            bk2[0] = 'K'; bk2[1] = 'B'; bk2[2] = '2'; bk2[3] = 'j';
            auto put_u32 = [&](size_t off, uint32_t v) {
                bk2[off + 0] = static_cast<uint8_t>(v & 0xFFu);
                bk2[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
                bk2[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
                bk2[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
            };
            put_u32(8, 1); put_u32(20, 4); put_u32(24, 4); put_u32(28, 30); put_u32(32, 1);
            put_u32(44, 52u | 1u);
            put_u32(48, 52u + 4u + 16u + 4u + 4u + 16u);
            bk2.insert(bk2.end(), {'Y', '4', '2', 'A'});
            bk2.insert(bk2.end(), 16, 128u);
            bk2.insert(bk2.end(), 4, 128u);
            bk2.insert(bk2.end(), 4, 128u);
            bk2.insert(bk2.end(), 16, 0x7Fu);
            std::ofstream out(bk2a_path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(bk2.data()), static_cast<std::streamsize>(bk2.size()));
        }
        BINK* bnk_y42a = BinkOpen(bk2a_path.string().c_str(), 0);
        SX_CHECK(bnk_y42a != nullptr && BinkDoFrame(bnk_y42a) == 0);
        std::vector<uint8_t> y42a_rgba(4 * 4 * 4, 0);
        SX_CHECK(BinkCopyToBuffer(bnk_y42a, y42a_rgba.data(), 16, 4, 0, 0, BINKSURFACE32RGBA) == 0);
        SX_CHECK(y42a_rgba[3] == 0x7Fu);
        BinkClose(bnk_y42a);
        std::filesystem::remove(bk2a_path, ec);
    }

    // 2. amd_fidelityfx_loader_xbox.dll -> amd_fidelityfx_upscaler_xbox.dll
    {
        ffxQueryDescGetProviderVersion ver{};
        ver.header.type = FFX_API_DESC_TYPE_GET_PROVIDER_VERSION;
        SX_CHECK(ffxQuery(nullptr, &ver.header) == FFX_API_RETURN_OK);
        SX_CHECK(ver.versionId != 0 && ver.versionName != nullptr);

        uint32_t rw = 0, rh = 0;
        ffxQueryDescUpscaleGetRenderResolutionFromQualityMode res_q{};
        res_q.header.type = FFX_API_DESC_TYPE_UPSCALE_GET_RENDERRESOLUTION;
        res_q.displayWidth = 3840;
        res_q.displayHeight = 2160;
        res_q.qualityMode = FFX_UPSCALE_QUALITY_MODE_PERFORMANCE;  // 2.0x
        res_q.pOutRenderWidth = &rw;
        res_q.pOutRenderHeight = &rh;
        SX_CHECK(ffxQuery(nullptr, &res_q.header) == FFX_API_RETURN_OK);
        SX_CHECK(rw == 1920 && rh == 1080);

        int32_t phases = 0;
        ffxQueryDescUpscaleGetJitterPhaseCount jp{};
        jp.header.type = FFX_API_DESC_TYPE_UPSCALE_GET_JITTER_PHASE_COUNT;
        jp.renderWidth = 1920;
        jp.displayWidth = 3840;
        jp.pOutPhaseCount = &phases;
        SX_CHECK(ffxQuery(nullptr, &jp.header) == FFX_API_RETURN_OK);
        SX_CHECK(phases == 32);

        float jx = 0.0f, jy = 0.0f;
        ffxQueryDescUpscaleGetJitterOffset jo{};
        jo.header.type = FFX_API_DESC_TYPE_UPSCALE_GET_JITTER_OFFSET;
        jo.index = 0;
        jo.phaseCount = phases;
        jo.pOutX = &jx;
        jo.pOutY = &jy;
        SX_CHECK(ffxQuery(nullptr, &jo.header) == FFX_API_RETURN_OK);
        SX_CHECK(std::fabs(jx) <= 0.5f && std::fabs(jy) <= 0.5f);

        ffxContext ctx = nullptr;
        ffxCreateContextDescUpscale cdesc{};
        cdesc.header.type = FFX_API_DESC_TYPE_UPSCALE_CREATE;
        cdesc.maxRenderWidth = 64;
        cdesc.maxRenderHeight = 64;
        cdesc.maxUpscaleWidth = 128;
        cdesc.maxUpscaleHeight = 128;
        SX_CHECK(ffxCreateContext(&ctx, &cdesc.header, nullptr) == FFX_API_RETURN_OK);
        SX_CHECK(ctx != nullptr);

        ffxConfigureDescUpscale cfg{};
        cfg.header.type = FFX_API_DESC_TYPE_UPSCALE_CONFIGURE;
        cfg.sharpness = 0.75f;
        cfg.enableSharpening = 1;
        SX_CHECK(ffxConfigure(&ctx, &cfg.header) == FFX_API_RETURN_OK);

        std::vector<uint8_t> src(32 * 32 * 4, 0);
        for (uint32_t y = 0; y < 32; ++y) {
            for (uint32_t x = 0; x < 32; ++x) {
                const size_t i = (static_cast<size_t>(y) * 32 + x) * 4;
                src[i + 0] = static_cast<uint8_t>(x * 8);
                src[i + 1] = static_cast<uint8_t>(y * 8);
                src[i + 2] = 200;
                src[i + 3] = 255;
            }
        }
        std::vector<uint8_t> dst(64 * 64 * 4, 0);
        uint64_t hash = 0;
        ffxDispatchDescUpscale dd{};
        dd.header.type = FFX_API_DESC_TYPE_UPSCALE_DISPATCH;
        dd.colorRgba8 = src.data();
        dd.outputRgba8 = dst.data();
        dd.renderWidth = 32;
        dd.renderHeight = 32;
        dd.upscaleWidth = 64;
        dd.upscaleHeight = 64;
        dd.outFrameHash = &hash;
        SX_CHECK(ffxDispatch(&ctx, &dd.header) == FFX_API_RETURN_OK);
        SX_CHECK(hash != 0);
        SX_CHECK(dst[2] == 200 && dst[3] == 255);

        // Verify jitter offset sensitivity and RCAS sharpening toggle produce distinct hashes
        uint64_t hash_jitter = 0;
        dd.jitterOffsetX = 0.25f;
        dd.jitterOffsetY = -0.25f;
        dd.outFrameHash = &hash_jitter;
        SX_CHECK(ffxDispatch(&ctx, &dd.header) == FFX_API_RETURN_OK);
        SX_CHECK(hash_jitter != hash);

        cfg.enableSharpening = 0;
        SX_CHECK(ffxConfigure(&ctx, &cfg.header) == FFX_API_RETURN_OK);
        uint64_t hash_unsharp = 0;
        dd.jitterOffsetX = 0.0f;
        dd.jitterOffsetY = 0.0f;
        dd.outFrameHash = &hash_unsharp;
        SX_CHECK(ffxDispatch(&ctx, &dd.header) == FFX_API_RETURN_OK);
        SX_CHECK(hash_unsharp != hash);

        SX_CHECK(ffxDestroyContext(&ctx, nullptr) == FFX_API_RETURN_OK);

        // GPU compute-shader FSR dispatch (D3D12Backend WARP/HW)
        ffxContext gpu_ctx = nullptr;
        ffxCreateContextDescUpscale gpu_cdesc{};
        gpu_cdesc.header.type = FFX_API_DESC_TYPE_UPSCALE_CREATE;
        gpu_cdesc.flags = FFX_UPSCALE_ENABLE_GPU_COMPUTE;
        gpu_cdesc.maxRenderWidth = 32;
        gpu_cdesc.maxRenderHeight = 32;
        gpu_cdesc.maxUpscaleWidth = 64;
        gpu_cdesc.maxUpscaleHeight = 64;
        SX_CHECK(ffxCreateContext(&gpu_ctx, &gpu_cdesc.header, nullptr) == FFX_API_RETURN_OK);
        std::vector<uint8_t> gpu_dst(64 * 64 * 4, 0);
        uint64_t gpu_hash = 0;
        dd.outputRgba8 = gpu_dst.data();
        dd.outFrameHash = &gpu_hash;
        SX_CHECK(ffxDispatch(&gpu_ctx, &dd.header) == FFX_API_RETURN_OK);
        SX_CHECK(gpu_hash != 0 && gpu_dst[2] == 200 && gpu_dst[3] == 255);
        SX_CHECK(ffxDestroyContext(&gpu_ctx, nullptr) == FFX_API_RETURN_OK);
    }

    // 3. libHttpClient.GDK.dll
    {
        SX_CHECK(HCInitialize(nullptr) == SX_S_OK);
        SX_CHECK(HCIsInitialized() == 1);
        const char* hc_ver = nullptr;
        SX_CHECK(HCGetLibVersion(&hc_ver) == SX_S_OK && hc_ver != nullptr);

        HCHttpCallClearMocks();
        const std::string mock_json = "{\"entitled\":true,\"title\":\"Blackwall\"}";
        SX_CHECK(HCHttpCallRegisterMock(
                     "GET", "https://title.mgt.xboxlive.com/", 200,
                     reinterpret_cast<const uint8_t*>(mock_json.data()),
                     static_cast<uint32_t>(mock_json.size()),
                     "application/json") == SX_S_OK);

        HCCallHandle call = nullptr;
        SX_CHECK(HCHttpCallCreate(&call) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetUrl(call, "GET", "https://title.mgt.xboxlive.com/config") == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetHeader(call, "Accept", "application/json", 1) == SX_S_OK);

        bool completed = false;
        XAsyncBlock async{};
        async.context = &completed;
        async.callback = [](XAsyncBlock* ab) {
            *static_cast<bool*>(ab->context) = true;
        };
        SX_CHECK(HCHttpCallPerformAsync(call, &async) == SX_S_OK);
        SX_CHECK(completed);

        uint32_t status = 0;
        SX_CHECK(HCHttpCallResponseGetStatusCode(call, &status) == SX_S_OK);
        SX_CHECK(status == 200);
        const char* resp_str = nullptr;
        SX_CHECK(HCHttpCallResponseGetResponseString(call, &resp_str) == SX_S_OK);
        SX_CHECK(std::string(resp_str) == mock_json);
        const char* ct = nullptr;
        SX_CHECK(HCHttpCallResponseGetHeader(call, "Content-Type", &ct) == SX_S_OK);
        SX_CHECK(ct && std::string(ct) == "application/json");
        // A mocked response enumerates the same two headers the offline
        // fallback does, in insertion order, through the index API.
        uint32_t mock_header_count = 0;
        SX_CHECK(HCHttpCallResponseGetNumHeaders(call, &mock_header_count) == SX_S_OK);
        SX_CHECK(mock_header_count == 2u);
        const char* mock_name = nullptr;
        const char* mock_value = nullptr;
        SX_CHECK(HCHttpCallResponseGetHeaderAtIndex(call, 0, &mock_name, &mock_value) == SX_S_OK);
        SX_CHECK(mock_name && std::string(mock_name) == "Content-Type");
        SX_CHECK(mock_value && std::string(mock_value) == "application/json");
        mock_name = nullptr;
        mock_value = nullptr;
        SX_CHECK(HCHttpCallResponseGetHeaderAtIndex(call, 1, &mock_name, &mock_value) == SX_S_OK);
        SX_CHECK(mock_name && std::string(mock_name) == "X-Blackwall-Offline");
        SX_CHECK(mock_value && std::string(mock_value) == "1");
        SX_CHECK(HCHttpCallResponseGetHeaderAtIndex(call, 2, &mock_name, &mock_value) ==
                 SX_E_INVALIDARG);
        SX_CHECK(HCHttpCallCloseHandle(call) == SX_S_OK);

        // A queued perform runs through XAsyncRun: XAsyncGetStatus reports the
        // completion, and a large timeout does not overflow the WinHTTP clamp.
        XTaskQueueHandle hc_queue = nullptr;
        SX_CHECK(XTaskQueueCreate(XTaskQueueDispatchMode_ThreadPool,
                                  XTaskQueueDispatchMode_Manual, &hc_queue) == XGR_S_OK);
        HCCallHandle queued_call = nullptr;
        SX_CHECK(HCHttpCallCreate(&queued_call) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetUrl(queued_call, "GET",
                                         "https://title.mgt.xboxlive.com/config") == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetTimeout(queued_call, 0xFFFFFFFFu) == SX_S_OK);
        int queued_callbacks = 0;
        XAsyncBlock queued_async{};
        queued_async.queue = hc_queue;
        queued_async.context = &queued_callbacks;
        queued_async.callback = [](XAsyncBlock* ab) {
            ++*static_cast<int*>(ab->context);
        };
        SX_CHECK(HCHttpCallPerformAsync(queued_call, &queued_async) == SX_S_OK);
        SX_CHECK(XAsyncGetStatus(&queued_async, true) == SX_S_OK);
        SX_CHECK(queued_callbacks == 0);
        SX_CHECK(XTaskQueueDispatch(hc_queue, XTaskQueuePort_Completion, 2000));
        SX_CHECK(queued_callbacks == 1);
        uint32_t queued_status = 0;
        SX_CHECK(HCHttpCallResponseGetStatusCode(queued_call, &queued_status) == SX_S_OK);
        SX_CHECK(queued_status == 200);
        SX_CHECK(HCHttpCallCloseHandle(queued_call) == SX_S_OK);
        XTaskQueueCloseHandle(hc_queue);
        HCCleanup();
    }

    // 3b. libHttpClient.GDK: the 22 exports import routing used to log as stubs
    {
        SX_CHECK(HCInitialize(nullptr) == SX_S_OK);

#if defined(_WIN32)
        // Routing counts an import as a stub when the replacement DLL does not
        // export the name, so ask the built module itself about all 22.
        HMODULE hc_module = GetModuleHandleA("libHttpClient.GDK.dll");
        SX_CHECK(hc_module != nullptr);
        const char* const hc_exports[] = {
            "HCCleanupAsync",
            "HCHttpCallDuplicateHandle",
            "HCHttpCallGetRequestUrl",
            "HCHttpCallRequestGetHeaderAtIndex",
            "HCHttpCallRequestGetNumHeaders",
            "HCHttpCallRequestGetRequestBodyBytes",
            "HCHttpCallRequestGetRetryAllowed",
            "HCHttpCallRequestGetRetryCacheId",
            "HCHttpCallRequestGetRetryDelay",
            "HCHttpCallRequestGetTimeout",
            "HCHttpCallRequestGetTimeoutWindow",
            "HCHttpCallRequestGetUrl",
            "HCHttpCallRequestSetRequestBodyString",
            "HCHttpCallRequestSetRetryAllowed",
            "HCHttpCallRequestSetRetryCacheId",
            "HCHttpCallRequestSetRetryDelay",
            "HCHttpCallRequestSetTimeoutWindow",
            "HCHttpCallResponseGetPlatformNetworkErrorMessage",
            "HCHttpCallSetTracing",
            "HCSettingsGetTraceLevel",
            "HCTraceImplMessage",
            "HCTraceSetEtwEnabled",
        };
        const uint32_t hc_export_count =
            static_cast<uint32_t>(sizeof(hc_exports) / sizeof(hc_exports[0]));
        SX_CHECK(hc_export_count == 22);
        for (const char* name : hc_exports) {
            if (GetProcAddress(hc_module, name) == nullptr) {
                std::cerr << "[test_middleware_net] libHttpClient.GDK does not export " << name
                          << "\n";
                return 1;
            }
        }
#endif

        HCCallHandle probe = nullptr;
        SX_CHECK(HCHttpCallCreate(&probe) == SX_S_OK);

        // The defaults a fresh call reports, and the values it reports after a set.
        uint32_t timeout = 0;
        uint32_t window = 0;
        uint32_t retry_delay = 0;
        uint32_t cache_id = 0;
        bool retry_allowed = false;
        SX_CHECK(HCHttpCallRequestGetTimeout(probe, &timeout) == SX_S_OK && timeout == 30);
        SX_CHECK(HCHttpCallRequestGetTimeoutWindow(probe, &window) == SX_S_OK && window == 20);
        SX_CHECK(HCHttpCallRequestGetRetryDelay(probe, &retry_delay) == SX_S_OK &&
                 retry_delay == 2);
        SX_CHECK(HCHttpCallRequestGetRetryCacheId(probe, &cache_id) == SX_S_OK && cache_id == 0);
        SX_CHECK(HCHttpCallRequestGetRetryAllowed(probe, &retry_allowed) == SX_S_OK &&
                 retry_allowed);

        // A null handle reads the defaults the next call will start from.
        SX_CHECK(HCHttpCallRequestGetTimeout(nullptr, &timeout) == SX_S_OK && timeout == 30);
        SX_CHECK(HCHttpCallRequestGetRetryDelay(nullptr, &retry_delay) == SX_S_OK &&
                 retry_delay == 2);

        SX_CHECK(HCHttpCallRequestSetTimeout(probe, 7) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestGetTimeout(probe, &timeout) == SX_S_OK && timeout == 7);
        SX_CHECK(HCHttpCallRequestSetTimeoutWindow(probe, 45) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestGetTimeoutWindow(probe, &window) == SX_S_OK && window == 45);
        SX_CHECK(HCHttpCallRequestSetRetryAllowed(probe, false) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestGetRetryAllowed(probe, &retry_allowed) == SX_S_OK &&
                 !retry_allowed);
        SX_CHECK(HCHttpCallRequestSetRetryCacheId(probe, 17) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestGetRetryCacheId(probe, &cache_id) == SX_S_OK && cache_id == 17);
        SX_CHECK(HCHttpCallRequestSetRetryDelay(probe, 5) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestGetRetryDelay(probe, &retry_delay) == SX_S_OK &&
                 retry_delay == 5);
        // The GDK documents two seconds as the minimum retry delay.
        SX_CHECK(HCHttpCallRequestSetRetryDelay(probe, 1) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestGetRetryDelay(probe, &retry_delay) == SX_S_OK &&
                 retry_delay == 2);

        // URL, headers and body read back through the accessors the title uses.
        SX_CHECK(HCHttpCallRequestSetUrl(probe, "POST",
                                         "https://title.mgt.xboxlive.com/telemetry") ==
                 SX_S_OK);
        const char* probe_method = nullptr;
        const char* probe_url = nullptr;
        SX_CHECK(HCHttpCallRequestGetUrl(probe, &probe_method, &probe_url) == SX_S_OK);
        SX_CHECK(probe_method && std::string(probe_method) == "POST");
        SX_CHECK(probe_url && std::string(probe_url) ==
                                  "https://title.mgt.xboxlive.com/telemetry");
        const char* url_only = nullptr;
        SX_CHECK(HCHttpCallGetRequestUrl(probe, &url_only) == SX_S_OK);
        SX_CHECK(url_only && std::string(url_only) == "https://title.mgt.xboxlive.com/telemetry");

        SX_CHECK(HCHttpCallRequestSetHeader(probe, "Accept", "application/json", 1) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetHeader(probe, "X-Client", "Blackwall", 1) == SX_S_OK);
        uint32_t request_headers = 0;
        SX_CHECK(HCHttpCallRequestGetNumHeaders(probe, &request_headers) == SX_S_OK);
        SX_CHECK(request_headers == 2);
        const char* req_name = nullptr;
        const char* req_value = nullptr;
        SX_CHECK(HCHttpCallRequestGetHeaderAtIndex(probe, 0, &req_name, &req_value) == SX_S_OK);
        SX_CHECK(req_name && std::string(req_name) == "Accept");
        SX_CHECK(req_value && std::string(req_value) == "application/json");
        SX_CHECK(HCHttpCallRequestGetHeaderAtIndex(probe, 1, &req_name, &req_value) == SX_S_OK);
        SX_CHECK(req_name && std::string(req_name) == "X-Client");
        SX_CHECK(req_value && std::string(req_value) == "Blackwall");
        SX_CHECK(HCHttpCallRequestGetHeaderAtIndex(probe, 2, &req_name, &req_value) ==
                 SX_E_INVALIDARG);

        const std::string probe_body = "{\"ping\":true}";
        SX_CHECK(HCHttpCallRequestSetRequestBodyString(probe, probe_body.c_str()) == SX_S_OK);
        const uint8_t* body_bytes = nullptr;
        uint32_t body_size = 0;
        SX_CHECK(HCHttpCallRequestGetRequestBodyBytes(probe, &body_bytes, &body_size) == SX_S_OK);
        SX_CHECK(body_bytes != nullptr && body_size == probe_body.size());
        SX_CHECK(std::string(reinterpret_cast<const char*>(body_bytes), body_size) == probe_body);

        SX_CHECK(HCHttpCallSetTracing(probe, true) == SX_S_OK);
        SX_CHECK(HCHttpCallSetTracing(nullptr, true) == SX_E_INVALIDARG);

        // Trace level and the level filter: a message above the area's verbosity or
        // above the library level is dropped before it is formatted.
        _putenv_s("BLACKWALL_TRACE", "0");
        HCTraceLevel trace_level = HCTraceLevel_Off;
        SX_CHECK(HCSettingsGetTraceLevel(&trace_level) == SX_S_OK &&
                 trace_level == HCTraceLevel_Off);
        const HCTraceImplArea trace_area{"test_middleware_net", HCTraceLevel_Important};
        HCTraceSetEtwEnabled(true);
        HCTraceImplMessage(&trace_area, HCTraceLevel_Important, "dropped: tracing is %s", "off");
        HCTraceSetEtwEnabled(false);

        _putenv_s("BLACKWALL_TRACE", "1");
        SX_CHECK(HCSettingsGetTraceLevel(&trace_level) == SX_S_OK &&
                 trace_level == HCTraceLevel_Verbose);
        HCTraceImplMessage(nullptr, HCTraceLevel_Error, "dropped: no area");
        HCTraceImplMessage(&trace_area, HCTraceLevel_Verbose, "dropped: area is Important");
        HCTraceImplMessage(&trace_area, HCTraceLevel_Important, "emitted at %s", "important");
        // Longer than the shim's stack buffer, so the second formatting pass runs.
        const std::string trace_long(520, 'w');
        HCTraceImplMessage(&trace_area, HCTraceLevel_Error, "%s", trace_long.c_str());

        // A call asked to be traced writes its own line through the same filter.
        HCCallHandle traced_call = nullptr;
        SX_CHECK(HCHttpCallCreate(&traced_call) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetUrl(traced_call, "GET",
                                        "https://services.blackwall.local/trace") == SX_S_OK);
        SX_CHECK(HCHttpCallSetTracing(traced_call, true) == SX_S_OK);
        SX_CHECK(HCHttpCallPerformAsync(traced_call, nullptr) == SX_S_OK);
        SX_CHECK(HCHttpCallCloseHandle(traced_call) == SX_S_OK);
        _putenv_s("BLACKWALL_TRACE", "");

        // A duplicate handle names the same call and keeps it alive through a close.
        SX_CHECK(HCHttpCallRequestSetUrl(probe, "GET",
                                         "https://title.mgt.xboxlive.com/config") == SX_S_OK);
        HCCallHandle duplicate = HCHttpCallDuplicateHandle(probe);
        SX_CHECK(duplicate == probe);
        SX_CHECK(HCHttpCallDuplicateHandle(nullptr) == nullptr);
        SX_CHECK(HCHttpCallCloseHandle(probe) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestGetUrl(duplicate, &probe_method, &probe_url) == SX_S_OK);
        SX_CHECK(probe_url && std::string(probe_url) ==
                                  "https://title.mgt.xboxlive.com/config");
        SX_CHECK(HCHttpCallCloseHandle(duplicate) == SX_S_OK);
        // The last close released the call, so the handle no longer names one.
        SX_CHECK(HCHttpCallRequestGetUrl(probe, &probe_method, &probe_url) == SX_E_INVALIDARG);

        // An offline call fails at the HTTP layer, so it has no platform error text.
        HCCallHandle offline_probe = nullptr;
        SX_CHECK(HCHttpCallCreate(&offline_probe) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetUrl(offline_probe, "POST",
                                         "https://services.blackwall.local/none") == SX_S_OK);
        SX_CHECK(HCHttpCallPerformAsync(offline_probe, nullptr) == SX_S_OK);
        const char* platform_message = nullptr;
        SX_CHECK(HCHttpCallResponseGetPlatformNetworkErrorMessage(offline_probe, &platform_message) ==
                 SX_S_OK);
        SX_CHECK(platform_message == nullptr);
        SX_CHECK(HCHttpCallCloseHandle(offline_probe) == SX_S_OK);

        // HCCleanupAsync reclaims the library and completes the block it was given.
        SX_CHECK(HCCleanupAsync(nullptr) == SX_E_INVALIDARG);
        int cleanup_callbacks = 0;
        XAsyncBlock cleanup_block{};
        cleanup_block.context = &cleanup_callbacks;
        cleanup_block.callback = [](XAsyncBlock* ab) {
            ++*static_cast<int*>(ab->context);
        };
        SX_CHECK(HCCleanupAsync(&cleanup_block) == SX_S_OK);
        SX_CHECK(cleanup_callbacks == 1);
        SX_CHECK(HCIsInitialized() == 0);
        SX_CHECK(HCHttpCallRequestGetUrl(probe, &probe_method, &probe_url) == SX_E_INVALIDARG);
    }

    // 4. XCurl.dll
    {
        SX_CHECK(curl_global_init(0) == CURLE_OK);
        SX_CHECK(curl_version() != nullptr);
        xcurl_clear_mocks();
        const std::string payload = "{\"telemetry\":\"accepted\"}";
        SX_CHECK(xcurl_register_mock_response(
                     "https://services.blackwall.local/", 200,
                     "application/json", payload.data(), payload.size()) == CURLE_OK);

        CURL* curl = curl_easy_init();
        SX_CHECK(curl != nullptr);
        curl_slist* hdrs = curl_slist_append(nullptr, "X-Client: Blackwall");
        std::string body_out;
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_URL, "https://services.blackwall.local/ping") == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &CurlWriteToString) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_out) == CURLE_OK);
        SX_CHECK(curl_easy_perform(curl) == CURLE_OK);

        long code = 0;
        int64_t dl = 0;
        SX_CHECK(curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK);
        SX_CHECK(curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &dl) == CURLE_OK);
        SX_CHECK(code == 200);
        SX_CHECK(body_out == payload);
        SX_CHECK(dl == static_cast<int64_t>(payload.size()));

        // Multi interface, driven the way a title's update loop does it.
        CURLM* multi = curl_multi_init();
        SX_CHECK(multi != nullptr);
        body_out.clear();
        SX_CHECK(curl_multi_add_handle(multi, curl) == CURLM_OK);
        SX_CHECK(curl_multi_add_handle(multi, curl) == CURLM_ADDED_ALREADY);
        SX_CHECK(curl_multi_add_handle(multi, &body_out) == CURLM_BAD_EASY_HANDLE);
        int numfds = -1;
        SX_CHECK(curl_multi_poll(multi, nullptr, 0, 1000, &numfds) == CURLM_OK);
        SX_CHECK(numfds == 0);
        int running = -1;
        SX_CHECK(curl_multi_perform(multi, &running) == CURLM_OK);
        SX_CHECK(running == 0);
        SX_CHECK(body_out == payload);
        int left = -1;
        CURLMsg* msg = curl_multi_info_read(multi, &left);
        SX_CHECK(msg != nullptr && left == 0);
        SX_CHECK(msg->msg == CURLMSG_DONE && msg->easy_handle == curl);
        SX_CHECK(curl_multi_remove_handle(multi, curl) == CURLM_OK);
        SX_CHECK(msg->data.result == CURLE_OK);
        SX_CHECK(curl_multi_info_read(multi, &left) == nullptr && left == 0);
        SX_CHECK(curl_multi_poll(multi, nullptr, 0, 0, &numfds) == CURLM_OK);

        // A handle removed before it ran produces no message.
        SX_CHECK(curl_multi_add_handle(multi, curl) == CURLM_OK);
        SX_CHECK(curl_multi_remove_handle(multi, curl) == CURLM_OK);
        SX_CHECK(curl_multi_perform(multi, &running) == CURLM_OK);
        SX_CHECK(curl_multi_info_read(multi, &left) == nullptr);
        SX_CHECK(curl_multi_cleanup(multi) == CURLM_OK);
        SX_CHECK(curl_multi_cleanup(multi) == CURLM_BAD_HANDLE);
        SX_CHECK(curl_multi_perform(multi, &running) == CURLM_BAD_HANDLE);

        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);
        curl_global_cleanup();
    }

#if defined(_WIN32)
    // 5. Default offline blocking + opt-in host HTTP/TLS loopback verification
    {
        _putenv_s("BLACKWALL_NET_HOST_SOCKETS", "");

        // 5a. Default mode blocks unmocked requests (returns deterministic 503 offline fallback)
        SX_CHECK(HCInitialize(nullptr) == SX_S_OK);
        HCHttpCallClearMocks();
        HCCallHandle offline_call = nullptr;
        SX_CHECK(HCHttpCallCreate(&offline_call) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetUrl(offline_call, "GET", "http://127.0.0.1:1/blocked") == SX_S_OK);
        SX_CHECK(HCHttpCallPerformAsync(offline_call, nullptr) == SX_S_OK);
        uint32_t offline_status = 0;
        SX_CHECK(HCHttpCallResponseGetStatusCode(offline_call, &offline_status) == SX_S_OK);
        SX_CHECK(offline_status == 503);
        SX_CHECK(HCHttpCallCloseHandle(offline_call) == SX_S_OK);
        HCCleanup();

        // 5b. Opt-in mode: local loopback HTTP/1.1 test server
        WSADATA wsa{};
        SX_CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
        SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        SX_CHECK(srv != INVALID_SOCKET);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        SX_CHECK(bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        int addr_len = sizeof(addr);
        SX_CHECK(getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0);
        const uint16_t port = ntohs(addr.sin_port);
        SX_CHECK(listen(srv, 8) == 0);

        std::thread srv_thread([srv]() {
            for (int i = 0; i < 3; ++i) {
                SOCKET cli = accept(srv, nullptr, nullptr);
                if (cli == INVALID_SOCKET) break;
                char req_buf[1024]{};
                recv(cli, req_buf, sizeof(req_buf) - 1, 0);
                const std::string body = "{\"loopback\":true}";
                const std::string resp =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "X-Test-Server: Blackwall\r\n"
                    "Content-Length: " + std::to_string(body.size()) + "\r\n"
                    "Connection: close\r\n\r\n" + body;
                send(cli, resp.data(), static_cast<int>(resp.size()), 0);
                closesocket(cli);
            }
        });

        _putenv_s("BLACKWALL_NET_HOST_SOCKETS", "1");
        const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/ping";

        // libHttpClient.GDK loopback request + header enumeration + cancellation
        SX_CHECK(HCInitialize(nullptr) == SX_S_OK);
        HCCallHandle hc = nullptr;
        SX_CHECK(HCHttpCallCreate(&hc) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetUrl(hc, "GET", url.c_str()) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetHeader(hc, "X-Client", "Blackwall", 1) == SX_S_OK);
        bool hc_done = false;
        XAsyncBlock hc_ab{};
        hc_ab.context = &hc_done;
        hc_ab.callback = [](XAsyncBlock* ab) { *static_cast<bool*>(ab->context) = true; };
        SX_CHECK(HCHttpCallPerformAsync(hc, &hc_ab) == SX_S_OK);
        SX_CHECK(hc_done);
        uint32_t hc_status = 0;
        SX_CHECK(HCHttpCallResponseGetStatusCode(hc, &hc_status) == SX_S_OK);
        SX_CHECK(hc_status == 200);
        const char* hc_body = nullptr;
        SX_CHECK(HCHttpCallResponseGetResponseString(hc, &hc_body) == SX_S_OK);
        SX_CHECK(hc_body && std::string(hc_body) == "{\"loopback\":true}");
        const char* srv_hdr = nullptr;
        SX_CHECK(HCHttpCallResponseGetHeader(hc, "X-Test-Server", &srv_hdr) == SX_S_OK);
        SX_CHECK(srv_hdr && std::string(srv_hdr) == "Blackwall");
        uint32_t num_hdrs = 0;
        SX_CHECK(HCHttpCallResponseGetNumHeaders(hc, &num_hdrs) == SX_S_OK);
        SX_CHECK(num_hdrs >= 2);
        const char* h0_name = nullptr;
        const char* h0_val = nullptr;
        SX_CHECK(HCHttpCallResponseGetHeaderAtIndex(hc, 0, &h0_name, &h0_val) == SX_S_OK);
        SX_CHECK(h0_name != nullptr && h0_val != nullptr);
        SX_CHECK(HCHttpCallCloseHandle(hc) == SX_S_OK);

        // Cancellation test
        HCCallHandle hc_cancel = nullptr;
        SX_CHECK(HCHttpCallCreate(&hc_cancel) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetUrl(hc_cancel, "GET", url.c_str()) == SX_S_OK);
        SX_CHECK(HCHttpCallCancelAsync(hc_cancel) == SX_S_OK);
        SX_CHECK(HCHttpCallPerformAsync(hc_cancel, nullptr) == SX_S_OK);
        SX_HRESULT net_err = SX_S_OK;
        uint32_t plat_err = 0;
        SX_CHECK(HCHttpCallResponseGetNetworkErrorCode(hc_cancel, &net_err, &plat_err) == SX_S_OK);
        SX_CHECK(net_err != SX_S_OK && plat_err != 0);
        const char* cancel_message = nullptr;
        SX_CHECK(HCHttpCallResponseGetPlatformNetworkErrorMessage(hc_cancel, &cancel_message) ==
                 SX_S_OK);
        SX_CHECK(cancel_message != nullptr &&
                 std::strstr(cancel_message, "platform network error") != nullptr);
        SX_CHECK(HCHttpCallCloseHandle(hc_cancel) == SX_S_OK);
        HCCleanup();

        // XCurl loopback request + curl_easy_duphandle + curl_multi_wait + curl_multi_setopt
        SX_CHECK(curl_global_init(0) == CURLE_OK);
        xcurl_clear_mocks();
        CURL* c1 = curl_easy_init();
        std::string c1_body;
        SX_CHECK(curl_easy_setopt(c1, CURLOPT_URL, url.c_str()) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(c1, CURLOPT_WRITEFUNCTION, &CurlWriteToString) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(c1, CURLOPT_WRITEDATA, &c1_body) == CURLE_OK);
        SX_CHECK(curl_easy_perform(c1) == CURLE_OK);
        long c1_code = 0;
        SX_CHECK(curl_easy_getinfo(c1, CURLINFO_RESPONSE_CODE, &c1_code) == CURLE_OK);
        SX_CHECK(c1_code == 200 && c1_body == "{\"loopback\":true}");

        CURL* c2 = curl_easy_duphandle(c1);
        SX_CHECK(c2 != nullptr);
        std::string c2_body;
        SX_CHECK(curl_easy_setopt(c2, CURLOPT_WRITEDATA, &c2_body) == CURLE_OK);
        SX_CHECK(curl_easy_perform(c2) == CURLE_OK);
        SX_CHECK(c2_body == "{\"loopback\":true}");

        CURLM* cm = curl_multi_init();
        SX_CHECK(curl_multi_setopt(cm, 0, 1) == CURLM_OK);
        int w_fds = -1;
        SX_CHECK(curl_multi_wait(cm, nullptr, 0, 0, &w_fds) == CURLM_OK);
        SX_CHECK(curl_multi_cleanup(cm) == CURLM_OK);

        curl_easy_cleanup(c2);
        curl_easy_cleanup(c1);
        curl_global_cleanup();

        // XCurl binary POST: CURLOPT_POSTFIELDSIZE keeps the embedded NUL bytes
        // and CURLOPT_HTTPHEADER is sent on the wire.
        SOCKET bsrv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        SX_CHECK(bsrv != INVALID_SOCKET);
        sockaddr_in baddr{};
        baddr.sin_family = AF_INET;
        baddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        baddr.sin_port = 0;
        SX_CHECK(bind(bsrv, reinterpret_cast<sockaddr*>(&baddr), sizeof(baddr)) == 0);
        int baddr_len = sizeof(baddr);
        SX_CHECK(getsockname(bsrv, reinterpret_cast<sockaddr*>(&baddr), &baddr_len) == 0);
        const uint16_t bport = ntohs(baddr.sin_port);
        SX_CHECK(listen(bsrv, 1) == 0);
        std::string captured_request;
        std::thread bsrv_thread([bsrv, &captured_request]() {
            SOCKET cli = accept(bsrv, nullptr, nullptr);
            if (cli == INVALID_SOCKET) return;
            std::string request;
            size_t header_end = std::string::npos;
            size_t content_length = 0;
            char buf[4096];
            for (;;) {
                const int got = recv(cli, buf, sizeof(buf), 0);
                if (got <= 0) break;
                request.append(buf, static_cast<size_t>(got));
                if (header_end == std::string::npos) {
                    header_end = request.find("\r\n\r\n");
                    if (header_end != std::string::npos) {
                        std::string headers = request.substr(0, header_end);
                        std::string lower = headers;
                        for (char& ch : lower) {
                            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
                        }
                        const size_t cl = lower.find("content-length:");
                        if (cl != std::string::npos) {
                            content_length = static_cast<size_t>(
                                std::strtoul(headers.c_str() + cl + 15, nullptr, 10));
                        }
                    }
                }
                if (header_end != std::string::npos &&
                    request.size() >= header_end + 4 + content_length) {
                    break;
                }
            }
            captured_request = request;
            const std::string body = "{\"binary\":true}";
            const std::string resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: " + std::to_string(body.size()) + "\r\n"
                "Connection: close\r\n\r\n" + body;
            send(cli, resp.data(), static_cast<int>(resp.size()), 0);
            closesocket(cli);
        });

        SX_CHECK(curl_global_init(0) == CURLE_OK);
        xcurl_clear_mocks();
        CURL* bc = curl_easy_init();
        SX_CHECK(bc != nullptr);
        const unsigned char binary_payload[] = {'A', 'B', 0, 'C', 'D', 0xFF};
        curl_slist* bhdrs = curl_slist_append(nullptr, "X-Client: BlackwallBinary");
        bhdrs = curl_slist_append(bhdrs, "Content-Type: application/octet-stream");
        std::string bbody;
        const std::string burl = "http://127.0.0.1:" + std::to_string(bport) + "/binary";
        SX_CHECK(curl_easy_setopt(bc, CURLOPT_URL, burl.c_str()) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(bc, CURLOPT_POST, 1L) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(bc, CURLOPT_POSTFIELDS,
                                  reinterpret_cast<const char*>(binary_payload)) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(bc, CURLOPT_POSTFIELDSIZE,
                                  static_cast<long>(sizeof(binary_payload))) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(bc, CURLOPT_HTTPHEADER, bhdrs) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(bc, CURLOPT_WRITEFUNCTION, &CurlWriteToString) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(bc, CURLOPT_WRITEDATA, &bbody) == CURLE_OK);
        SX_CHECK(curl_easy_perform(bc) == CURLE_OK);
        long bcode = 0;
        SX_CHECK(curl_easy_getinfo(bc, CURLINFO_RESPONSE_CODE, &bcode) == CURLE_OK);
        SX_CHECK(bcode == 200 && bbody == "{\"binary\":true}");
        curl_slist_free_all(bhdrs);
        curl_easy_cleanup(bc);
        curl_global_cleanup();
        bsrv_thread.join();
        closesocket(bsrv);
        SX_CHECK(captured_request.find("X-Client: BlackwallBinary") != std::string::npos);
        SX_CHECK(captured_request.find("Content-Type: application/octet-stream") !=
                 std::string::npos);
        const size_t captured_header_end = captured_request.find("\r\n\r\n");
        SX_CHECK(captured_header_end != std::string::npos);
        const std::string captured_body = captured_request.substr(captured_header_end + 4);
        SX_CHECK(captured_body.size() == sizeof(binary_payload));
        SX_CHECK(std::memcmp(captured_body.data(), binary_payload,
                             sizeof(binary_payload)) == 0);

        _putenv_s("BLACKWALL_NET_HOST_SOCKETS", "");
        srv_thread.join();
        closesocket(srv);
        WSACleanup();
    }
#endif

    std::cout << "[PASS] test_middleware_net (Bink2Scarlett, FidelityFX, libHttpClient.GDK, XCurl)\n";
    return 0;
}
