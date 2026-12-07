// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_LIBHTTPCLIENT 1
#include "blackwall/net/httpclient_abi.h"

#include "net_host_transport.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace net = blackwall::net;

struct HC_CALL {
    std::string method = "GET";
    std::string url;
    std::vector<net::HostHeader> req_headers;
    std::vector<uint8_t> req_body;
    uint32_t timeout_seconds = 30;

    uint32_t status_code = 0;
    SX_HRESULT network_error = SX_S_OK;
    uint32_t platform_error = 0;
    std::vector<uint8_t> resp_body;
    std::string resp_string;
    std::vector<net::HostHeader> resp_headers;
};

namespace {

// Platform network codes libHttpClient reports next to the network error.
constexpr uint32_t kPlatformTimedOut = 12002;    // ERROR_WINHTTP_TIMEOUT
constexpr uint32_t kPlatformCancelled = 12017;   // ERROR_WINHTTP_OPERATION_CANCELLED
constexpr uint32_t kPlatformNoNetwork = 0;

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

// Bumped by HCCleanup so a call already on the wire stops waiting for a socket.
std::atomic<uint64_t> g_cancel_epoch{0};

void SetRequestHeader(HC_CALL& call, const std::string& name, const std::string& value) {
    for (auto& header : call.req_headers) {
        if (header.name.size() == name.size() &&
            std::equal(header.name.begin(), header.name.end(), name.begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) ==
                       std::tolower(static_cast<unsigned char>(b));
            })) {
            header.value = value;
            return;
        }
    }
    call.req_headers.push_back(net::HostHeader{name, value});
}

// Caller holds g_mutex. Deterministic offline answer: a registered mock, or the
// offline fallback that keeps a title probing telemetry or auth from hanging.
void CompleteOfflineLocked(HC_CALL& call) {
    for (const auto& rule : g_mocks) {
        const bool method_ok = rule.method.empty() || rule.method == "*" || rule.method == call.method;
        const bool url_ok = call.url.rfind(rule.url_prefix, 0) == 0;
        if (method_ok && url_ok) {
            call.status_code = rule.status_code;
            call.network_error = SX_S_OK;
            call.platform_error = kPlatformNoNetwork;
            call.resp_body = rule.body;
            call.resp_string.assign(
                reinterpret_cast<const char*>(rule.body.data()), rule.body.size());
            call.resp_headers.assign(
                {net::HostHeader{"Content-Type", rule.content_type},
                 net::HostHeader{"X-Blackwall-Offline", "1"}});
            return;
        }
    }
    const std::string fallback = "{\"status\":\"offline\",\"emulator\":\"Blackwall\"}";
    call.status_code = 503;
    call.network_error = SX_S_OK;
    call.platform_error = kPlatformNoNetwork;
    call.resp_string = fallback;
    call.resp_body.assign(fallback.begin(), fallback.end());
    call.resp_headers.assign(
        {net::HostHeader{"Content-Type", "application/json"},
         net::HostHeader{"X-Blackwall-Offline", "1"}});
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
    // Abort anything on the wire before dropping the handles it holds.
    g_cancel_epoch.fetch_add(1);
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
    auto obj = std::make_shared<HC_CALL>();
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
    SetRequestHeader(*call, header_name, header_value);
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetRequestBodyBytes(
    HCCallHandle call,
    const uint8_t* request_body_bytes,
    uint32_t request_body_size) {
    if (!call || (!request_body_bytes && request_body_size > 0)) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    if (request_body_size == 0) {
        call->req_body.clear();
    } else {
        call->req_body.assign(request_body_bytes, request_body_bytes + request_body_size);
    }
    return SX_S_OK;
}

SX_HRESULT HCHttpCallRequestSetRequestBodyString(HCCallHandle call, const char* request_body_string) {
    if (!call || !request_body_string) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    const auto* bytes = reinterpret_cast<const uint8_t*>(request_body_string);
    call->req_body.assign(bytes, bytes + std::strlen(request_body_string));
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

    // Snapshot the request under the lock, then run the transfer with the lock
    // released: a title's callback and another thread's HCCleanup both need it.
    std::shared_ptr<HC_CALL> target;
    std::string method;
    std::string url;
    std::vector<net::HostHeader> headers;
    std::vector<uint8_t> body;
    uint32_t timeout_seconds = 30;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_calls.find(call);
        if (it == g_calls.end()) return SX_E_INVALIDARG;
        target = it->second;
        method = target->method;
        url = target->url;
        headers = target->req_headers;
        body = target->req_body;
        timeout_seconds = target->timeout_seconds;
    }

    if (net::HostSocketsAllowUrl(url)) {
        net::HostRequest request;
        request.method = method;
        request.url = url;
        request.headers = std::move(headers);
        request.body = std::move(body);
        request.timeout_ms = static_cast<int64_t>(timeout_seconds) * 1000;
        request.cancel_epoch = &g_cancel_epoch;
        request.cancel_generation = g_cancel_epoch.load();
        const net::HostResponse response = net::HostPerform(request);

        std::lock_guard<std::mutex> lock(g_mutex);
        if (response.ok) {
            target->status_code = response.status_code;
            target->network_error = SX_S_OK;
            target->platform_error = kPlatformNoNetwork;
            target->resp_body = response.body;
            target->resp_string.assign(
                reinterpret_cast<const char*>(response.body.data()), response.body.size());
            target->resp_headers = response.headers;
            target->resp_headers.push_back(net::HostHeader{"X-Blackwall-Host-Sockets", "1"});
        } else {
            target->status_code = 0;
            target->resp_body.clear();
            target->resp_string.clear();
            target->resp_headers = response.headers;
            if (response.timed_out) {
                target->network_error = SX_E_ABORT;
                target->platform_error = kPlatformTimedOut;
            } else if (response.cancelled) {
                target->network_error = SX_E_ABORT;
                target->platform_error = kPlatformCancelled;
            } else {
                target->network_error = SX_E_FAIL;
                target->platform_error = response.platform_error;
            }
        }
    } else {
        std::lock_guard<std::mutex> lock(g_mutex);
        CompleteOfflineLocked(*target);
    }

    if (async_block && async_block->callback) {
        async_block->callback(async_block);
    }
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
    const std::string* value = net::FindHeader(call->resp_headers, header_name);
    *header_value = value ? value->c_str() : nullptr;
    return SX_S_OK;
}

SX_HRESULT HCHttpCallResponseGetNumHeaders(HCCallHandle call, uint32_t* num_headers) {
    if (!call || !num_headers) return SX_E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_calls.find(call) == g_calls.end()) return SX_E_INVALIDARG;
    *num_headers = static_cast<uint32_t>(call->resp_headers.size());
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
    if (header_index >= call->resp_headers.size()) return SX_E_INVALIDARG;
    const net::HostHeader& header = call->resp_headers[header_index];
    *header_name = header.name.c_str();
    *header_value = header.value.c_str();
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
