// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

#include "net_host_transport.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#endif

namespace blackwall::net {
namespace {

std::string Lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return text;
}

bool EqualsNoCase(const std::string& left, const std::string& right) {
    if (left.size() != right.size()) return false;
    for (size_t i = 0; i < left.size(); ++i) {
        const auto a = static_cast<unsigned char>(left[i]);
        const auto b = static_cast<unsigned char>(right[i]);
        if (std::tolower(a) != std::tolower(b)) return false;
    }
    return true;
}

struct UrlParts {
    std::string scheme;
    std::string host;
    uint16_t port = 0;
    std::string target = "/";  // path and query as sent on the request line
};

bool ParsePort(const std::string& text, uint16_t* port) {
    if (text.empty() || text.size() > 5) return false;
    uint32_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<uint32_t>(c - '0');
    }
    if (value == 0 || value > 65535) return false;
    *port = static_cast<uint16_t>(value);
    return true;
}

// Only http and https reach a socket here; every other scheme is malformed for
// this transport rather than silently handled.
bool ParseUrl(const std::string& url, UrlParts* out) {
    const size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return false;
    out->scheme = Lower(url.substr(0, scheme_end));
    if (out->scheme != "http" && out->scheme != "https") return false;

    const size_t authority_start = scheme_end + 3;
    const size_t authority_end = url.find_first_of("/?#", authority_start);
    const std::string authority = url.substr(
        authority_start,
        authority_end == std::string::npos ? std::string::npos : authority_end - authority_start);
    if (authority.empty() || authority.find('@') != std::string::npos) return false;

    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos) return false;
        out->host = authority.substr(1, close - 1);
        const std::string rest = authority.substr(close + 1);
        if (!rest.empty()) {
            if (rest.front() != ':' || !ParsePort(rest.substr(1), &out->port)) return false;
        }
    } else {
        const size_t colon = authority.find(':');
        if (colon == std::string::npos) {
            out->host = authority;
        } else {
            out->host = authority.substr(0, colon);
            if (!ParsePort(authority.substr(colon + 1), &out->port)) return false;
        }
    }
    if (out->host.empty()) return false;
    out->host = Lower(out->host);
    if (out->port == 0) out->port = out->scheme == "https" ? 443 : 80;

    if (authority_end != std::string::npos) {
        if (url[authority_end] == '/') {
            out->target = url.substr(authority_end);
        } else if (url[authority_end] == '?') {
            out->target = "/" + url.substr(authority_end);
        }
    }
    return true;
}

bool IsLoopbackHost(const std::string& host) {
    if (host == "localhost" || host == "::1" || host == "0:0:0:0:0:0:0:1") return true;
    // 127.0.0.0/8 is loopback in full; only a numeric dotted form may match so
    // that a host such as "127.example.com" is never mistaken for it.
    if (host.rfind("127.", 0) != 0) return false;
    for (const char c : host) {
        if (c != '.' && (c < '0' || c > '9')) return false;
    }
    return true;
}

}  // namespace

bool HostSocketsEnabled() {
    const char* value = std::getenv("BLACKWALL_NET_HOST_SOCKETS");
    if (!value || !*value) return false;
    std::string text = Lower(value);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.pop_back();
    return text == "1" || text == "true" || text == "yes" || text == "on";
}

bool IsLoopbackUrl(const std::string& url) {
    UrlParts parts;
    return ParseUrl(url, &parts) && IsLoopbackHost(parts.host);
}

bool HostSocketsAllowUrl(const std::string& url) {
    return HostSocketsEnabled() && IsLoopbackUrl(url);
}

const std::string* FindHeader(const std::vector<HostHeader>& headers, const std::string& name) {
    for (const auto& header : headers) {
        if (EqualsNoCase(header.name, name)) return &header.value;
    }
    return nullptr;
}

#ifdef _WIN32

namespace {

std::wstring Widen(const std::string& text) {
    if (text.empty()) return std::wstring();
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) return std::wstring();
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::string Narrow(const std::wstring& text) {
    if (text.empty()) return std::string();
    const int length = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) return std::string();
    std::string narrow(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), narrow.data(), length,
                        nullptr, nullptr);
    return narrow;
}

struct WinHttpHandle {
    HINTERNET handle = nullptr;
    explicit WinHttpHandle(HINTERNET raw = nullptr) : handle(raw) {}
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    ~WinHttpHandle() {
        if (handle) WinHttpCloseHandle(handle);
    }
    HINTERNET Release() {
        HINTERNET released = handle;
        handle = nullptr;
        return released;
    }
};

enum class AbortReason : uint32_t { kNone = 0, kCancelled = 1, kTimedOut = 2 };

// A blocking WinHTTP call is only abandoned when its handle is closed from
// another thread, so an abort closes the request handle instead of waiting for
// the socket to answer. The slot owns the handle: it closes it exactly once.
class AbortSlot {
public:
    ~AbortSlot() { Close(); }

    void Adopt(HINTERNET request) {
        std::lock_guard<std::mutex> lock(mutex_);
        request_ = request;
    }

    void Abort(AbortReason reason) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (reason_ == AbortReason::kNone) reason_ = reason;
        if (request_) {
            WinHttpCloseHandle(request_);
            request_ = nullptr;
        }
    }

    AbortReason reason() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return reason_;
    }

    bool aborted() const { return reason() != AbortReason::kNone; }

    void Close() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (request_) {
            WinHttpCloseHandle(request_);
            request_ = nullptr;
        }
    }

private:
    mutable std::mutex mutex_;
    HINTERNET request_ = nullptr;
    AbortReason reason_ = AbortReason::kNone;
};

// Polls the request's own cancel signal and its deadline from a second thread
// so both stay responsive while the transfer thread is blocked in WinHTTP.
class AbortWatcher {
public:
    AbortWatcher(
        const HostRequest& request,
        AbortSlot* slot,
        std::chrono::steady_clock::time_point deadline)
        : request_(request), slot_(slot), deadline_(deadline) {
        thread_ = std::thread([this] { Run(); });
    }

    AbortWatcher(const AbortWatcher&) = delete;
    AbortWatcher& operator=(const AbortWatcher&) = delete;
    ~AbortWatcher() { Stop(); }

    void Stop() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
    }

private:
    void Run() {
        for (;;) {
            if (stop_.load()) return;
            if (request_.cancel_epoch && request_.cancel_epoch->load() != request_.cancel_generation) {
                slot_->Abort(AbortReason::kCancelled);
                return;
            }
            if (std::chrono::steady_clock::now() >= deadline_) {
                slot_->Abort(AbortReason::kTimedOut);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    const HostRequest& request_;
    AbortSlot* slot_ = nullptr;
    std::chrono::steady_clock::time_point deadline_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

std::vector<HostHeader> ReadResponseHeaders(HINTERNET http) {
    std::vector<HostHeader> headers;
    DWORD size = 0;
    WinHttpQueryHeaders(http, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr,
                        &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) return headers;
    std::wstring raw(static_cast<size_t>(size) / sizeof(wchar_t) + 1, L'\0');
    if (!WinHttpQueryHeaders(http, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                             raw.data(), &size, WINHTTP_NO_HEADER_INDEX)) {
        return headers;
    }
    raw.resize(static_cast<size_t>(size) / sizeof(wchar_t));
    const std::string text = Narrow(raw);

    // First line is the status line; the header block runs to the empty line.
    size_t cursor = text.find("\r\n");
    if (cursor == std::string::npos) return headers;
    cursor += 2;
    while (cursor < text.size()) {
        size_t line_end = text.find("\r\n", cursor);
        if (line_end == std::string::npos) line_end = text.size();
        const std::string line = text.substr(cursor, line_end - cursor);
        cursor = line_end + 2;
        if (line.empty()) break;
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        HostHeader header;
        header.name = line.substr(0, colon);
        header.value = line.substr(colon + 1);
        while (!header.value.empty() && (header.value.front() == ' ' || header.value.front() == '\t')) {
            header.value.erase(header.value.begin());
        }
        headers.push_back(std::move(header));
    }
    return headers;
}

HostResponse PerformWinHttp(const HostRequest& request) {
    HostResponse response;
    UrlParts parts;
    if (!ParseUrl(request.url, &parts)) {
        response.error_text = "unsupported or malformed URL";
        return response;
    }

    const bool secure = parts.scheme == "https";
    const auto timeout = std::chrono::milliseconds(request.timeout_ms > 0 ? request.timeout_ms : 30000);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const std::wstring method = Widen(request.method.empty() ? "GET" : request.method);
    const std::wstring host = Widen(parts.host);
    const std::wstring target = Widen(parts.target);

    WinHttpHandle session(WinHttpOpen(L"Blackwall/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.handle) {
        response.platform_error = GetLastError();
        return response;
    }
    response.attempted = true;
    WinHttpSetTimeouts(session.handle, 2000, 2000, 2000, 250);

    WinHttpHandle connect(WinHttpConnect(session.handle, host.c_str(), parts.port, 0));
    if (!connect.handle) {
        response.platform_error = GetLastError();
        return response;
    }

    WinHttpHandle http(WinHttpOpenRequest(connect.handle, method.c_str(), target.c_str(), nullptr,
                                          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                          secure ? WINHTTP_FLAG_SECURE : 0));
    if (!http.handle) {
        response.platform_error = GetLastError();
        return response;
    }

    // Redirects are left to the shim above, so CURLOPT_FOLLOWLOCATION decides
    // whether one is followed instead of WinHTTP deciding quietly.
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(http.handle, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    const HINTERNET raw = http.Release();
    AbortSlot slot;
    slot.Adopt(raw);
    AbortWatcher watcher(request, &slot, deadline);

    std::wstring header_block;
    for (const auto& header : request.headers) {
        if (header.name.empty()) continue;
        header_block += Widen(header.name + ": " + header.value + "\r\n");
    }

    const DWORD body_size = static_cast<DWORD>(request.body.size());
    void* body = request.body.empty() ? WINHTTP_NO_REQUEST_DATA
                                      : static_cast<void*>(const_cast<uint8_t*>(request.body.data()));

    auto apply_abort = [&]() {
        const AbortReason reason = slot.reason();
        if (reason == AbortReason::kNone) return false;
        response.ok = false;
        response.cancelled = reason == AbortReason::kCancelled;
        response.timed_out = reason == AbortReason::kTimedOut;
        response.status_code = 0;
        response.body.clear();
        response.headers.clear();
        response.platform_error =
            response.timed_out ? ERROR_WINHTTP_TIMEOUT : ERROR_WINHTTP_OPERATION_CANCELLED;
        return true;
    };

    // WinHTTP blocks until the socket answers or its own timeout fires, so one
    // step is retried on a WinHTTP timeout and the watcher owns the deadline.
    auto call = [&](auto step) {
        for (;;) {
            if (apply_abort()) return false;
            if (step()) return true;
            const DWORD error = GetLastError();
            if (error == ERROR_WINHTTP_TIMEOUT) continue;
            if (apply_abort()) return false;
            response.platform_error = error;
            return false;
        }
    };

    if (!call([&] {
            return WinHttpSendRequest(
                raw, header_block.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : header_block.c_str(),
                header_block.empty() ? 0 : static_cast<DWORD>(-1), body, body_size, body_size, 0);
        })) {
        return response;
    }

    if (!call([&] { return WinHttpReceiveResponse(raw, nullptr); })) {
        return response;
    }

    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (!WinHttpQueryHeaders(raw, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                             WINHTTP_NO_HEADER_INDEX)) {
        if (!apply_abort()) response.platform_error = GetLastError();
        return response;
    }
    response.status_code = status;
    response.headers = ReadResponseHeaders(raw);

    for (;;) {
        if (apply_abort()) return response;
        if (request.progress && request.progress(request.progress_context)) {
            response.ok = false;
            response.cancelled = true;
            response.status_code = 0;
            response.body.clear();
            response.headers.clear();
            response.platform_error = ERROR_WINHTTP_OPERATION_CANCELLED;
            return response;
        }
        uint8_t buffer[8192];
        DWORD read = 0;
        if (!WinHttpReadData(raw, buffer, sizeof(buffer), &read)) {
            const DWORD error = GetLastError();
            if (error == ERROR_WINHTTP_TIMEOUT) continue;
            if (!apply_abort()) response.platform_error = error;
            return response;
        }
        if (read == 0) break;
        response.body.insert(response.body.end(), buffer, buffer + read);
    }

    watcher.Stop();
    if (apply_abort()) return response;
    response.ok = true;
    return response;
}

}  // namespace

#else

HostResponse PerformWinHttp(const HostRequest& request) {
    (void)request;
    HostResponse response;
    response.error_text = "the host socket transport is Windows-only";
    return response;
}

#endif  // _WIN32

HostResponse HostPerform(const HostRequest& request) { return PerformWinHttp(request); }

}  // namespace blackwall::net
