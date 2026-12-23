// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_LIBHTTPCLIENT 1
#include "blackwall/net/httpclient_abi.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#endif

namespace {

// Defaults the GDK documents for a fresh call, and the floor it puts on the retry
// delay ("the default and minimum delay is 2 seconds").
constexpr uint32_t kDefaultTimeoutSeconds = 30;
constexpr uint32_t kDefaultTimeoutWindowSeconds = 20;
constexpr uint32_t kDefaultRetryDelaySeconds = 2;
constexpr uint32_t kMinimumRetryDelaySeconds = 2;
constexpr bool kDefaultRetryAllowed = true;
constexpr uint32_t kDefaultRetryCacheId = 0;

// The area HCHttpCallPerformAsync reports a traced call through.
const HCTraceImplArea kHttpCallTraceArea{"libHttpClient", HCTraceLevel_Information};

}  // namespace

struct HC_CALL {
    std::string method = "GET";
    std::string url;
    std::unordered_map<std::string, std::string> req_headers;
    // Insertion order, so HCHttpCallRequestGetHeaderAtIndex answers the same
    // header twice in a row instead of walking a hash table.
    std::vector<std::pair<std::string, std::string>> req_headers_ordered;
    std::vector<uint8_t> req_body;
    uint32_t timeout_seconds = kDefaultTimeoutSeconds;
    uint32_t timeout_window_seconds = kDefaultTimeoutWindowSeconds;
    uint32_t retry_delay_seconds = kDefaultRetryDelaySeconds;
    uint32_t retry_cache_id = kDefaultRetryCacheId;
    bool retry_allowed = kDefaultRetryAllowed;
    bool trace_call = false;
    // References held by HCHttpCallCreate and each HCHttpCallDuplicateHandle.
    uint32_t refs = 1;

    uint32_t status_code = 0;
    SX_HRESULT network_error = SX_S_OK;
    uint32_t platform_error = 0;
    std::string platform_error_message;
    std::vector<uint8_t> resp_body;
    std::string resp_string;
    std::unordered_map<std::string, std::string> resp_headers;
    std::vector<std::pair<std::string, std::string>> resp_headers_ordered;
    std::atomic<bool> cancelled{false};
};

namespace {

struct HttpMockRule {
    std::string method;
    std::string url_prefix;
    uint32_t status_code = 200;
    std::vector<uint8_t> body;
    std::string content_type = "application/json";
};

std::mutex g_mutex;
bool g_initialized = false;
std::unordered_map<HC_CALL*, std::shared_ptr<HC_CALL>> g_calls;
std::vector<HttpMockRule> g_mocks;
std::atomic<bool> g_etw_enabled{false};

// Caller holds g_mutex. Returns the call object a handle names, or nullptr when
// the handle was never created or has already been closed.
HC_CALL* LookupCall(HCCallHandle call) {
    auto it = g_calls.find(call);
    return it == g_calls.end() ? nullptr : it->second.get();
}

void CleanupLibraryState() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_calls.clear();
    g_initialized = false;
}

// Blackwall keeps one trace switch (BLACKWALL_TRACE, the same one the other shims
// read) and reports it as a GDK trace level. Off means no message is built.
HCTraceLevel CurrentTraceLevel() {
    const char* val = std::getenv("BLACKWALL_TRACE");
    const bool enabled = val && val[0] != '\0' && val[0] != '0';
    return enabled ? HCTraceLevel_Verbose : HCTraceLevel_Off;
}

const char* TraceLevelName(HCTraceLevel level) {
    switch (level) {
        case HCTraceLevel_Error: return "error";
        case HCTraceLevel_Warning: return "warning";
        case HCTraceLevel_Important: return "important";
        case HCTraceLevel_Information: return "information";
        case HCTraceLevel_Verbose: return "verbose";
        case HCTraceLevel_Off:
        default: return "off";
    }
}

std::string PlatformErrorMessage(uint32_t code) {
    char text[48]{};
    std::snprintf(text, sizeof(text), "platform network error 0x%08X", code);
    return std::string(text);
}

XGameResult BLACKWALL_GDK_CALLBACK CleanupAsyncWork(XAsyncBlock* async_block) {
    (void)async_block;
    CleanupLibraryState();
    return SX_S_OK;
}

bool IsHostSocketsEnabled() {
#if defined(_WIN32)
    char* val = nullptr;
    size_t len = 0;
    if (_dupenv_s(&val, &len, "BLACKWALL_NET_HOST_SOCKETS") == 0 && val) {
        const bool enabled = (std::strcmp(val, "1") == 0);
        std::free(val);
        return enabled;
    }
    return false;
#else
    const char* val = std::getenv("BLACKWALL_NET_HOST_SOCKETS");
    return val && std::strcmp(val, "1") == 0;
#endif
}

#if defined(_WIN32)
std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

struct HttpRequestData {
    std::string method;
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<uint8_t> body;
    uint32_t timeout_seconds = kDefaultTimeoutSeconds;
};

struct HttpResponseData {
    uint32_t status_code = 0;
    SX_HRESULT network_error = SX_S_OK;
    uint32_t platform_error = 0;
    std::vector<uint8_t> resp_body;
    std::string resp_string;
    std::unordered_map<std::string, std::string> resp_headers;
    std::vector<std::pair<std::string, std::string>> resp_headers_ordered;
};

void PerformWinHttpRequest(
    const HttpRequestData& req,
    const std::atomic<bool>& cancelled,
    HttpResponseData* out) {
    out->resp_body.clear();
    out->resp_string.clear();
    out->resp_headers.clear();
    out->resp_headers_ordered.clear();
    out->status_code = 0;
    out->network_error = SX_S_OK;
    out->platform_error = 0;

    if (cancelled.load()) {
        out->network_error = static_cast<SX_HRESULT>(0x80004004u);  // E_ABORT
        out->platform_error = ERROR_CANCELLED;
        return;
    }

    const std::wstring wurl = Utf8ToWide(req.url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = static_cast<DWORD>(-1);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        out->network_error = SX_E_INVALIDARG;
        out->platform_error = GetLastError();
        return;
    }

    const bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path = (uc.dwUrlPathLength > 0)
        ? std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength)
        : L"/";
    if (uc.dwExtraInfoLength > 0) {
        path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }

    HINTERNET hSession = WinHttpOpen(
        L"Blackwall-libHttpClient/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (!hSession) {
        out->network_error = static_cast<SX_HRESULT>(0x80004005u);  // E_FAIL
        out->platform_error = GetLastError();
        return;
    }

    constexpr uint32_t kMaxTimeoutSeconds =
        static_cast<uint32_t>(std::numeric_limits<int>::max() / 1000);
    const int timeout_ms = req.timeout_seconds > kMaxTimeoutSeconds
        ? std::numeric_limits<int>::max()
        : static_cast<int>(req.timeout_seconds * 1000u);
    WinHttpSetTimeouts(hSession, timeout_ms, timeout_ms, timeout_ms, timeout_ms);

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), uc.nPort, 0);
    if (!hConnect) {
        out->network_error = static_cast<SX_HRESULT>(0x80004005u);
        out->platform_error = GetLastError();
        WinHttpCloseHandle(hSession);
        return;
    }

    const std::wstring wmethod = Utf8ToWide(req.method);
    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect,
        wmethod.c_str(),
        path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hRequest) {
        out->network_error = static_cast<SX_HRESULT>(0x80004005u);
        out->platform_error = GetLastError();
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return;
    }

    for (const auto& kv : req.headers) {
        const std::wstring hdr = Utf8ToWide(kv.first + ": " + kv.second);
        WinHttpAddRequestHeaders(
            hRequest,
            hdr.c_str(),
            static_cast<DWORD>(hdr.size()),
            WINHTTP_ADDREQ_FLAG_REPLACE | WINHTTP_ADDREQ_FLAG_ADD);
    }

    LPVOID body_ptr = req.body.empty()
        ? WINHTTP_NO_REQUEST_DATA
        : const_cast<uint8_t*>(req.body.data());
    const DWORD body_len = static_cast<DWORD>(req.body.size());
    if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, body_ptr, body_len, body_len, 0) ||
        !WinHttpReceiveResponse(hRequest, nullptr)) {
        out->network_error = static_cast<SX_HRESULT>(0x80004005u);
        out->platform_error = GetLastError();
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return;
    }

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    if (WinHttpQueryHeaders(
            hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status,
            &status_sz,
            WINHTTP_NO_HEADER_INDEX)) {
        out->status_code = status;
    }

    DWORD raw_sz = 0;
    WinHttpQueryHeaders(
        hRequest,
        WINHTTP_QUERY_RAW_HEADERS_CRLF,
        WINHTTP_HEADER_NAME_BY_INDEX,
        nullptr,
        &raw_sz,
        WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && raw_sz > 0) {
        std::wstring raw_buf(raw_sz / sizeof(wchar_t), L'\0');
        if (WinHttpQueryHeaders(
                hRequest,
                WINHTTP_QUERY_RAW_HEADERS_CRLF,
                WINHTTP_HEADER_NAME_BY_INDEX,
                raw_buf.data(),
                &raw_sz,
                WINHTTP_NO_HEADER_INDEX)) {
            const std::string raw_utf8 = WideToUtf8(raw_buf);
            size_t pos = 0;
            bool first_line = true;
            while (pos < raw_utf8.size()) {
                size_t eol = raw_utf8.find("\r\n", pos);
                if (eol == std::string::npos) eol = raw_utf8.size();
                const std::string line = raw_utf8.substr(pos, eol - pos);
                pos = (eol < raw_utf8.size()) ? (eol + 2) : raw_utf8.size();
                if (first_line) {
                    first_line = false;
                    continue;
                }
                if (line.empty()) continue;
                const size_t colon = line.find(':');
                if (colon != std::string::npos) {
                    std::string name = line.substr(0, colon);
                    std::string val = line.substr(colon + 1);
                    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
                    out->resp_headers[name] = val;
                    out->resp_headers_ordered.emplace_back(std::move(name), std::move(val));
                }
            }
        }
    }

    DWORD avail = 0;
    while (!cancelled.load() && WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
        const size_t old_sz = out->resp_body.size();
        out->resp_body.resize(old_sz + avail);
        DWORD read_bytes = 0;
        if (!WinHttpReadData(hRequest, out->resp_body.data() + old_sz, avail, &read_bytes)) {
            out->resp_body.resize(old_sz);
            break;
        }
        out->resp_body.resize(old_sz + read_bytes);
    }

    if (cancelled.load()) {
        out->network_error = static_cast<SX_HRESULT>(0x80004004u);
        out->platform_error = ERROR_CANCELLED;
    } else {
        out->resp_string.assign(
            reinterpret_cast<const char*>(out->resp_body.data()),
            out->resp_body.size());
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
}
#endif

void PerformCall(HC_CALL& call) {
    bool matched = false;
    bool host_request = false;
#if defined(_WIN32)
    HttpRequestData request;
    HttpResponseData response;
#endif
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& rule : g_mocks) {
            const bool method_ok = rule.method.empty() || rule.method == "*" || rule.method == call.method;
            const bool url_ok = call.url.rfind(rule.url_prefix, 0) == 0;
            if (method_ok && url_ok) {
                call.status_code = rule.status_code;
                call.network_error = SX_S_OK;
                call.platform_error = 0;
                call.resp_body = rule.body;
                call.resp_string.assign(
                    reinterpret_cast<const char*>(rule.body.data()), rule.body.size());
                call.resp_headers["Content-Type"] = rule.content_type;
                call.resp_headers["X-Blackwall-Offline"] = "1";
                call.resp_headers_ordered = {
                    {"Content-Type", rule.content_type},
                    {"X-Blackwall-Offline", "1"},
                };
                matched = true;
                break;
            }
        }
        if (!matched) {
#if defined(_WIN32)
            if (IsHostSocketsEnabled()) {
                host_request = true;
                request.method = call.method;
                request.url = call.url;
                for (const auto& kv : call.req_headers) {
                    request.headers.emplace_back(kv.first, kv.second);
                }
                request.body = call.req_body;
                request.timeout_seconds = call.timeout_seconds;
            } else
#endif
            {
                // Deterministic offline fallback so titles probing telemetry/auth don't hang
                const std::string fallback = "{\"status\":\"offline\",\"runner\":\"Blackwall\"}";
                call.status_code = 503;
                call.network_error = SX_S_OK;
                call.platform_error = 0;
                call.resp_string = fallback;
                call.resp_body.assign(fallback.begin(), fallback.end());
                call.resp_headers["Content-Type"] = "application/json";
                call.resp_headers["X-Blackwall-Offline"] = "1";
                call.resp_headers_ordered = {
                    {"Content-Type", "application/json"},
                    {"X-Blackwall-Offline", "1"},
                };
            }
        }
        if (!host_request && call.trace_call) {
            HCTraceImplMessage(&kHttpCallTraceArea, HCTraceLevel_Information, "%s %s -> %u",
                               call.method.c_str(), call.url.c_str(), call.status_code);
        }
    }
#if defined(_WIN32)
    if (host_request) {
        PerformWinHttpRequest(request, call.cancelled, &response);
        std::lock_guard<std::mutex> lock(g_mutex);
        call.status_code = response.status_code;
        call.network_error = response.network_error;
        call.platform_error = response.platform_error;
        call.resp_body = std::move(response.resp_body);
        call.resp_string = std::move(response.resp_string);
        call.resp_headers = std::move(response.resp_headers);
        call.resp_headers_ordered = std::move(response.resp_headers_ordered);
        if (call.trace_call) {
            HCTraceImplMessage(&kHttpCallTraceArea, HCTraceLevel_Information, "%s %s -> %u",
                               call.method.c_str(), call.url.c_str(), call.status_code);
        }
    }
#endif
}

struct PerformAsyncContext {
    std::shared_ptr<HC_CALL> call;
    void* original_context = nullptr;
    XAsyncCompletionRoutine* original_callback = nullptr;
};

XGameResult BLACKWALL_GDK_CALLBACK PerformAsyncWork(XAsyncBlock* async_block) {
    auto* ctx = static_cast<PerformAsyncContext*>(async_block->context);
    if (!ctx || !ctx->call) return SX_E_INVALIDARG;
    PerformCall(*ctx->call);
    return SX_S_OK;
}

void BLACKWALL_GDK_CALLBACK PerformAsyncCompletion(XAsyncBlock* async_block) {
    auto* ctx = static_cast<PerformAsyncContext*>(async_block->context);
    if (!ctx) return;
    XAsyncCompletionRoutine* callback = ctx->original_callback;
    void* user_context = ctx->original_context;
    async_block->callback = callback;
    async_block->context = user_context;
    delete ctx;
    if (callback) {
        callback(async_block);
    }
}

}  // namespace

extern "C" {

SX_HRESULT HCInitialize(void* args) {
    (void)args;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_initialized = true;
    return SX_S_OK;
}

void HCCleanup(void) {
    CleanupLibraryState();
}

SX_HRESULT HCCleanupAsync(XAsyncBlock* async) {
    if (!async) return SX_E_INVALIDARG;
    if (async->queue) {
        // A guest that named a task queue gets the completion on it, through the
        // runtime's own async machinery, so XAsyncGetStatus answers for the block.
        const XGameResult hr = XAsyncRun(async, &CleanupAsyncWork);
        if (hr >= 0) return hr;
    }
    // No queue (or the runtime refused one): reclaim here and complete the block
    // inline, the way HCHttpCallPerformAsync completes its own.
    CleanupLibraryState();
    if (async->callback) {
        async->callback(async);
    }
    return SX_S_OK;
}

uint32_t HCIsInitialized(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_initialized ? 1u : 0u;
}

SX_HRESULT HCGetLibVersion(const char** version) {
    if (!version) return SX_E_INVALIDARG;
    *version = "Blackwall-libHttpClient-GDK-1.0";
    return SX_S_OK;
}

SX_HRESULT HCHttpCallCreate(HCCallHandle* call) {
    if (!call) return SX_E_INVALIDARG;
    *call = nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto obj = std::make_shared<HC_CALL>();
    HC_CALL* raw = obj.get();
    g_calls[raw] = std::move(obj);
    *call = raw;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallCloseHandle(HCCallHandle call) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    HC_CALL* state = LookupCall(call);
    if (!state) return SX_E_INVALIDARG;
    if (state->refs > 1) {
        --state->refs;
        return SX_S_OK;
    }
    g_calls.erase(call);
    return SX_S_OK;
}

HCCallHandle HCHttpCallDuplicateHandle(HCCallHandle call) {
    if (!call) return nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    HC_CALL* state = LookupCall(call);
    if (!state) return nullptr;
    ++state->refs;
    return call;
}

SX_HRESULT HCHttpCallSetTracing(HCCallHandle call, bool trace_call) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    call->trace_call = trace_call;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetUrl(HCCallHandle call, const char* method, const char* url) {
    if (!call || !method || !url) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    call->method = method;
    call->url = url;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetHeader(
    HCCallHandle call,
    const char* header_name,
    const char* header_value,
    uint32_t allow_tracing) {
    (void)allow_tracing;
    if (!call || !header_name || !header_value) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    call->req_headers[header_name] = header_value;
    // Keep the enumeration order the order the title set them in, and keep the
    // last value a repeated name was set to.
    bool replaced = false;
    for (auto& header : call->req_headers_ordered) {
        if (header.first == header_name) {
            header.second = header_value;
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        call->req_headers_ordered.emplace_back(header_name, header_value);
    }
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestGetUrl(
    HCCallHandle call,
    const char** method,
    const char** url) {
    if (!call || !method || !url) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    *method = call->method.c_str();
    *url = call->url.c_str();
    return SX_S_OK;
}

SX_HRESULT HCHttpCallGetRequestUrl(HCCallHandle call, const char** url) {
    if (!call || !url) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    *url = call->url.c_str();
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestGetNumHeaders(HCCallHandle call, uint32_t* num_headers) {
    if (!call || !num_headers) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    *num_headers = static_cast<uint32_t>(call->req_headers_ordered.size());
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestGetHeaderAtIndex(
    HCCallHandle call,
    uint32_t header_index,
    const char** header_name,
    const char** header_value) {
    if (!call || !header_name || !header_value) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    if (header_index >= call->req_headers_ordered.size()) return SX_E_INVALIDARG;
    *header_name = call->req_headers_ordered[header_index].first.c_str();
    *header_value = call->req_headers_ordered[header_index].second.c_str();
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetRequestBodyBytes(
    HCCallHandle call,
    const uint8_t* request_body_bytes,
    uint32_t request_body_size) {
    if (!call || (!request_body_bytes && request_body_size > 0)) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    call->req_body.assign(request_body_bytes, request_body_bytes + request_body_size);
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetRequestBodyString(
    HCCallHandle call,
    const char* request_body_string) {
    if (!call || !request_body_string) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    const auto* bytes = reinterpret_cast<const uint8_t*>(request_body_string);
    call->req_body.assign(bytes, bytes + std::strlen(request_body_string));
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestGetRequestBodyBytes(
    HCCallHandle call,
    const uint8_t** request_body_bytes,
    uint32_t* request_body_size) {
    if (!call || !request_body_bytes || !request_body_size) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    *request_body_bytes = call->req_body.empty() ? nullptr : call->req_body.data();
    *request_body_size = static_cast<uint32_t>(call->req_body.size());
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetTimeout(HCCallHandle call, uint32_t timeout_in_seconds) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    call->timeout_seconds = timeout_in_seconds;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestGetTimeout(HCCallHandle call, uint32_t* timeout_in_seconds) {
    if (!timeout_in_seconds) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    HC_CALL* state = call ? LookupCall(call) : nullptr;
    if (call && !state) return SX_E_INVALIDARG;
    *timeout_in_seconds = state ? state->timeout_seconds : kDefaultTimeoutSeconds;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestGetRetryAllowed(HCCallHandle call, bool* retry_allowed) {
    if (!retry_allowed) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    HC_CALL* state = call ? LookupCall(call) : nullptr;
    if (call && !state) return SX_E_INVALIDARG;
    *retry_allowed = state ? state->retry_allowed : kDefaultRetryAllowed;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetRetryAllowed(HCCallHandle call, bool retry_allowed) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    call->retry_allowed = retry_allowed;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestGetRetryDelay(
    HCCallHandle call,
    uint32_t* retry_delay_in_seconds) {
    if (!retry_delay_in_seconds) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    HC_CALL* state = call ? LookupCall(call) : nullptr;
    if (call && !state) return SX_E_INVALIDARG;
    *retry_delay_in_seconds = state ? state->retry_delay_seconds : kDefaultRetryDelaySeconds;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetRetryDelay(
    HCCallHandle call,
    uint32_t retry_delay_in_seconds) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    call->retry_delay_seconds = std::max(retry_delay_in_seconds, kMinimumRetryDelaySeconds);
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestGetRetryCacheId(HCCallHandle call, uint32_t* retry_cache_id) {
    if (!retry_cache_id) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    HC_CALL* state = call ? LookupCall(call) : nullptr;
    if (call && !state) return SX_E_INVALIDARG;
    *retry_cache_id = state ? state->retry_cache_id : kDefaultRetryCacheId;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetRetryCacheId(HCCallHandle call, uint32_t retry_cache_id) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    call->retry_cache_id = retry_cache_id;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestGetTimeoutWindow(
    HCCallHandle call,
    uint32_t* timeout_window_in_seconds) {
    if (!timeout_window_in_seconds) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    HC_CALL* state = call ? LookupCall(call) : nullptr;
    if (call && !state) return SX_E_INVALIDARG;
    *timeout_window_in_seconds =
        state ? state->timeout_window_seconds : kDefaultTimeoutWindowSeconds;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetTimeoutWindow(
    HCCallHandle call,
    uint32_t timeout_window_in_seconds) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    call->timeout_window_seconds = timeout_window_in_seconds;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallPerformAsync(HCCallHandle call, XAsyncBlock* async_block) {
    if (!call) return SX_E_INVALIDARG;
    std::shared_ptr<HC_CALL> state;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_calls.find(call);
        if (it == g_calls.end()) return SX_E_INVALIDARG;
        state = it->second;
    }

    if (async_block && async_block->queue) {
        auto* ctx = new (std::nothrow) PerformAsyncContext();
        if (!ctx) return static_cast<SX_HRESULT>(0x8007000Eu);
        ctx->call = std::move(state);
        ctx->original_context = async_block->context;
        ctx->original_callback = async_block->callback;
        async_block->context = ctx;
        async_block->callback = &PerformAsyncCompletion;
        const XGameResult hr = XAsyncRun(async_block, &PerformAsyncWork);
        if (hr < 0) {
            async_block->context = ctx->original_context;
            async_block->callback = ctx->original_callback;
            delete ctx;
        }
        return hr;
    }

    PerformCall(*state);
    if (async_block && async_block->callback) {
        async_block->callback(async_block);
    }
    return SX_S_OK;
}

SX_HRESULT HCHttpCallCancelAsync(HCCallHandle call) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    call->cancelled.store(true);
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetStatusCode(HCCallHandle call, uint32_t* status_code) {
    if (!call || !status_code) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    *status_code = call->status_code;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetNetworkErrorCode(
    HCCallHandle call,
    SX_HRESULT* network_error_code,
    uint32_t* platform_network_error_code) {
    if (!call || !network_error_code) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    *network_error_code = call->network_error;
    if (platform_network_error_code) {
        *platform_network_error_code = call->platform_error;
    }
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetResponseString(HCCallHandle call, const char** response_string) {
    if (!call || !response_string) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    *response_string = call->resp_string.c_str();
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetResponseBodyBytesSize(HCCallHandle call, size_t* buffer_size) {
    if (!call || !buffer_size) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    *buffer_size = call->resp_body.size();
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetResponseBodyBytes(
    HCCallHandle call,
    size_t buffer_size,
    uint8_t* buffer,
    size_t* buffer_used) {
    if (!call || (!buffer && buffer_size > 0)) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    const size_t n = std::min(buffer_size, call->resp_body.size());
    if (n > 0) {
        std::memcpy(buffer, call->resp_body.data(), n);
    }
    if (buffer_used) {
        *buffer_used = n;
    }
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetHeader(
    HCCallHandle call,
    const char* header_name,
    const char** header_value) {
    if (!call || !header_name || !header_value) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    auto it = call->resp_headers.find(header_name);
    *header_value = (it != call->resp_headers.end()) ? it->second.c_str() : nullptr;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetNumHeaders(HCCallHandle call, uint32_t* num_headers) {
    if (!call || !num_headers) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    if (call->resp_headers_ordered.empty() && !call->resp_headers.empty()) {
        for (const auto& kv : call->resp_headers) {
            call->resp_headers_ordered.push_back(kv);
        }
    }
    *num_headers = static_cast<uint32_t>(call->resp_headers_ordered.size());
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetHeaderAtIndex(
    HCCallHandle call,
    uint32_t header_index,
    const char** header_name,
    const char** header_value) {
    if (!call || !header_name || !header_value) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    if (call->resp_headers_ordered.empty() && !call->resp_headers.empty()) {
        for (const auto& kv : call->resp_headers) {
            call->resp_headers_ordered.push_back(kv);
        }
    }
    if (header_index >= call->resp_headers_ordered.size()) return SX_E_INVALIDARG;
    *header_name = call->resp_headers_ordered[header_index].first.c_str();
    *header_value = call->resp_headers_ordered[header_index].second.c_str();
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetPlatformNetworkErrorMessage(
    HCCallHandle call,
    const char** platform_network_error_message) {
    if (!call || !platform_network_error_message) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!LookupCall(call)) return SX_E_INVALIDARG;
    // A call that failed at the HTTP layer has no platform error to describe.
    if (call->platform_error == 0) {
        *platform_network_error_message = nullptr;
        return SX_S_OK;
    }
    call->platform_error_message = PlatformErrorMessage(call->platform_error);
    *platform_network_error_message = call->platform_error_message.c_str();
    return SX_S_OK;
}

SX_HRESULT HCSettingsGetTraceLevel(HCTraceLevel* trace_level) {
    if (!trace_level) return SX_E_INVALIDARG;
    *trace_level = CurrentTraceLevel();
    return SX_S_OK;
}

void HCTraceImplMessage(const HCTraceImplArea* area, HCTraceLevel level, const char* format, ...) {
    if (!area || !format) return;
    // The GDK drops a message above the area's own verbosity, and above the
    // library's trace level before it does any formatting at all.
    if (static_cast<int>(level) > static_cast<int>(area->Verbosity)) return;
    if (static_cast<int>(level) > static_cast<int>(CurrentTraceLevel())) return;

    va_list args;
    va_start(args, format);
    char stack_text[512]{};
    const int written = std::vsnprintf(stack_text, sizeof(stack_text), format, args);
    va_end(args);
    if (written < 0) return;

    std::string message;
    if (static_cast<size_t>(written) < sizeof(stack_text)) {
        message.assign(stack_text, static_cast<size_t>(written));
    } else {
        // A message longer than the stack buffer, which the GDK's own tests cover
        // with an 8 KiB one: format again into exactly the size it needs.
        message.resize(static_cast<size_t>(written) + 1u);
        va_start(args, format);
        std::vsnprintf(message.data(), message.size(), format, args);
        va_end(args);
        message.resize(static_cast<size_t>(written));
    }

    std::string line = "[Blackwall][libHttpClient] ";
    line.append(area->Name ? area->Name : "(unnamed area)");
    line.push_back(' ');
    line.append(TraceLevelName(level));
    line.append(": ");
    line.append(message);
    line.push_back('\n');
    std::fputs(line.c_str(), stderr);
#if defined(_WIN32)
    // There is no libHttpClient ETW provider on this host, so a guest that asked
    // for ETW output gets the same line on the debugger's stream instead.
    if (g_etw_enabled.load()) {
        OutputDebugStringA(line.c_str());
    }
#endif
}

void HCTraceSetEtwEnabled(bool enabled) {
    g_etw_enabled.store(enabled);
}

SX_HRESULT HCHttpCallRegisterMock(
    const char* method,
    const char* url_prefix,
    uint32_t status_code,
    const uint8_t* body,
    uint32_t body_size,
    const char* content_type) {
    if (!url_prefix) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    HttpMockRule rule{};
    rule.method = method ? method : "*";
    rule.url_prefix = url_prefix;
    rule.status_code = status_code;
    if (body && body_size > 0) {
        rule.body.assign(body, body + body_size);
    }
    rule.content_type = content_type ? content_type : "application/octet-stream";
    g_mocks.push_back(std::move(rule));
    return SX_S_OK;
}

void HCHttpCallClearMocks(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_mocks.clear();
}

}  // extern "C"
