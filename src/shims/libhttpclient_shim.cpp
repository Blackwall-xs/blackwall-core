// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_LIBHTTPCLIENT 1
#include "blackwall/net/httpclient_abi.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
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

struct HC_CALL {
    std::string method = "GET";
    std::string url;
    std::unordered_map<std::string, std::string> req_headers;
    std::vector<uint8_t> req_body;
    uint32_t timeout_seconds = 30;

    uint32_t status_code = 0;
    SX_HRESULT network_error = SX_S_OK;
    uint32_t platform_error = 0;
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
std::unordered_map<HC_CALL*, std::unique_ptr<HC_CALL>> g_calls;
std::vector<HttpMockRule> g_mocks;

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

void PerformWinHttpRequest(HC_CALL* call) {
    call->resp_body.clear();
    call->resp_string.clear();
    call->resp_headers.clear();
    call->resp_headers_ordered.clear();
    call->status_code = 0;
    call->network_error = SX_S_OK;
    call->platform_error = 0;

    if (call->cancelled.load()) {
        call->network_error = static_cast<SX_HRESULT>(0x80004004u);  // E_ABORT
        call->platform_error = ERROR_CANCELLED;
        return;
    }

    const std::wstring wurl = Utf8ToWide(call->url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = static_cast<DWORD>(-1);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        call->network_error = SX_E_INVALIDARG;
        call->platform_error = GetLastError();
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
        call->network_error = static_cast<SX_HRESULT>(0x80004005u);  // E_FAIL
        call->platform_error = GetLastError();
        return;
    }

    const int timeout_ms = static_cast<int>(call->timeout_seconds * 1000u);
    WinHttpSetTimeouts(hSession, timeout_ms, timeout_ms, timeout_ms, timeout_ms);

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), uc.nPort, 0);
    if (!hConnect) {
        call->network_error = static_cast<SX_HRESULT>(0x80004005u);
        call->platform_error = GetLastError();
        WinHttpCloseHandle(hSession);
        return;
    }

    const std::wstring wmethod = Utf8ToWide(call->method);
    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect,
        wmethod.c_str(),
        path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        is_https ? WINHTTP_FLAG_SECURE : 0);
    if (!hRequest) {
        call->network_error = static_cast<SX_HRESULT>(0x80004005u);
        call->platform_error = GetLastError();
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return;
    }

    for (const auto& kv : call->req_headers) {
        const std::wstring hdr = Utf8ToWide(kv.first + ": " + kv.second);
        WinHttpAddRequestHeaders(hRequest, hdr.c_str(), static_cast<DWORD>(hdr.size()), WINHTTP_ADDREQ_FLAG_ADD);
    }

    const LPVOID body_ptr = call->req_body.empty() ? WINHTTP_NO_REQUEST_DATA : call->req_body.data();
    const DWORD body_len = static_cast<DWORD>(call->req_body.size());
    if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, body_ptr, body_len, body_len, 0) ||
        !WinHttpReceiveResponse(hRequest, nullptr)) {
        call->network_error = static_cast<SX_HRESULT>(0x80004005u);
        call->platform_error = GetLastError();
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
        call->status_code = status;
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
                    call->resp_headers[name] = val;
                    call->resp_headers_ordered.emplace_back(std::move(name), std::move(val));
                }
            }
        }
    }

    DWORD avail = 0;
    while (!call->cancelled.load() && WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
        const size_t old_sz = call->resp_body.size();
        call->resp_body.resize(old_sz + avail);
        DWORD read_bytes = 0;
        if (!WinHttpReadData(hRequest, call->resp_body.data() + old_sz, avail, &read_bytes)) {
            call->resp_body.resize(old_sz);
            break;
        }
        call->resp_body.resize(old_sz + read_bytes);
    }

    if (call->cancelled.load()) {
        call->network_error = static_cast<SX_HRESULT>(0x80004004u);
        call->platform_error = ERROR_CANCELLED;
    } else {
        call->resp_string.assign(
            reinterpret_cast<const char*>(call->resp_body.data()),
            call->resp_body.size());
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
}
#endif

}  // namespace

extern "C" {

SX_HRESULT HCInitialize(void* args) {
    (void)args;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_initialized = true;
    return SX_S_OK;
}

void HCCleanup(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_calls.clear();
    g_initialized = false;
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
    auto obj = std::make_unique<HC_CALL>();
    HC_CALL* raw = obj.get();
    g_calls[raw] = std::move(obj);
    *call = raw;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallCloseHandle(HCCallHandle call) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_calls.erase(call) > 0 ? SX_S_OK : SX_E_INVALIDARG;
}

SX_HRESULT HCHttpCallRequestSetUrl(HCCallHandle call, const char* method, const char* url) {
    if (!call || !method || !url) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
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
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    call->req_headers[header_name] = header_value;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetRequestBodyBytes(
    HCCallHandle call,
    const uint8_t* request_body_bytes,
    uint32_t request_body_size) {
    if (!call || (!request_body_bytes && request_body_size > 0)) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    call->req_body.assign(request_body_bytes, request_body_bytes + request_body_size);
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetTimeout(HCCallHandle call, uint32_t timeout_in_seconds) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    call->timeout_seconds = timeout_in_seconds;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallPerformAsync(HCCallHandle call, XAsyncBlock* async_block) {
    if (!call) return SX_E_INVALIDARG;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;

        bool matched = false;
        for (const auto& rule : g_mocks) {
            const bool method_ok = rule.method.empty() || rule.method == "*" || rule.method == call->method;
            const bool url_ok = call->url.rfind(rule.url_prefix, 0) == 0;
            if (method_ok && url_ok) {
                call->status_code = rule.status_code;
                call->network_error = SX_S_OK;
                call->platform_error = 0;
                call->resp_body = rule.body;
                call->resp_string.assign(
                    reinterpret_cast<const char*>(rule.body.data()), rule.body.size());
                call->resp_headers["Content-Type"] = rule.content_type;
                call->resp_headers["X-Blackwall-Offline"] = "1";
                matched = true;
                break;
            }
        }
        if (!matched) {
#if defined(_WIN32)
            if (IsHostSocketsEnabled()) {
                PerformWinHttpRequest(call);
            } else
#endif
            {
                // Deterministic offline fallback so titles probing telemetry/auth don't hang
                const std::string fallback = "{\"status\":\"offline\",\"emulator\":\"Blackwall\"}";
                call->status_code = 503;
                call->network_error = SX_S_OK;
                call->platform_error = 0;
                call->resp_string = fallback;
                call->resp_body.assign(fallback.begin(), fallback.end());
                call->resp_headers["Content-Type"] = "application/json";
                call->resp_headers["X-Blackwall-Offline"] = "1";
                call->resp_headers_ordered = {
                    {"Content-Type", "application/json"},
                    {"X-Blackwall-Offline", "1"},
                };
            }
        }
    }

    if (async_block) {
        if (async_block->callback) {
            async_block->callback(async_block);
        }
    }
    return SX_S_OK;
}

SX_HRESULT HCHttpCallCancelAsync(HCCallHandle call) {
    if (!call) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    call->cancelled.store(true);
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetStatusCode(HCCallHandle call, uint32_t* status_code) {
    if (!call || !status_code) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    *status_code = call->status_code;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetNetworkErrorCode(
    HCCallHandle call,
    SX_HRESULT* network_error_code,
    uint32_t* platform_network_error_code) {
    if (!call || !network_error_code) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    *network_error_code = call->network_error;
    if (platform_network_error_code) {
        *platform_network_error_code = call->platform_error;
    }
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetResponseString(HCCallHandle call, const char** response_string) {
    if (!call || !response_string) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    *response_string = call->resp_string.c_str();
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetResponseBodyBytesSize(HCCallHandle call, size_t* buffer_size) {
    if (!call || !buffer_size) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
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
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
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
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    auto it = call->resp_headers.find(header_name);
    *header_value = (it != call->resp_headers.end()) ? it->second.c_str() : nullptr;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetNumHeaders(HCCallHandle call, uint32_t* num_headers) {
    if (!call || !num_headers) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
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
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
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
