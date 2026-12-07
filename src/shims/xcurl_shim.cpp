// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define BLACKWALL_BUILDING_XCURL 1
#include "blackwall/net/xcurl_abi.h"

#include "net_host_transport.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace net = blackwall::net;

namespace {

struct XCurlEasyHandle {
    std::string url;
    std::string method = "GET";
    std::string user_agent;
    std::vector<net::HostHeader> headers;
    std::vector<uint8_t> post_data;
    curl_write_callback write_cb = nullptr;
    void* write_data = nullptr;
    curl_xferinfo_callback xferinfo = nullptr;
    void* xferinfo_data = nullptr;
    bool no_progress = true;
    bool follow_location = false;
    bool paused = false;
    int64_t timeout_sec = 30;
    int64_t response_code = 0;
    int64_t downloaded_bytes = 0;
    std::string content_type;
    std::vector<net::HostHeader> response_headers;
};

struct XCurlMockRule {
    std::string url_prefix;
    int64_t response_code = 200;
    std::string content_type = "application/json";
    std::vector<uint8_t> body;
};

// There is no network behind this shim by default, so a transfer runs to
// completion inside curl_multi_perform, exactly as curl_easy_perform does it.
struct XCurlMultiHandle {
    std::vector<CURL*> attached;
    std::vector<CURL*> pending;
    std::deque<CURLMsg> done;
    CURLMsg current{};
};

std::mutex g_mutex;
std::condition_variable g_multi_wake;
bool g_global_inited = false;
std::unordered_map<void*, std::shared_ptr<XCurlEasyHandle>> g_handles;
std::unordered_map<void*, std::unique_ptr<XCurlMultiHandle>> g_multis;
std::vector<XCurlMockRule> g_mocks;

// Caller holds g_mutex. Messages already handed out stay readable.
void DetachLocked(XCurlMultiHandle& m, CURL* curl) {
    m.attached.erase(std::remove(m.attached.begin(), m.attached.end(), curl), m.attached.end());
    m.pending.erase(std::remove(m.pending.begin(), m.pending.end(), curl), m.pending.end());
    m.done.erase(std::remove_if(m.done.begin(), m.done.end(),
                                [curl](const CURLMsg& msg) { return msg.easy_handle == curl; }),
                 m.done.end());
}

// CURLOPT_XFERINFOFUNCTION reporting, polled by the host transport while a
// request is on the wire. A non-zero return cancels the transfer.
struct XferState {
    curl_xferinfo_callback callback = nullptr;
    void* data = nullptr;
    int64_t downloaded = 0;
    int64_t uploaded = 0;
};

bool XferProgressThunk(void* context) {
    auto* state = static_cast<XferState*>(context);
    if (!state->callback) return false;
    return state->callback(state->data, 0, state->downloaded, 0, state->uploaded) != 0;
}

std::string LowerCopy(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return text;
}

// "Location" may be absolute or an absolute path; anything else is not followed.
std::string ResolveLocation(const std::string& base, const std::string& location) {
    const std::string lower = LowerCopy(location);
    if (lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0) return location;
    if (location.empty() || location.front() != '/') return std::string();
    const size_t scheme_end = base.find("://");
    if (scheme_end == std::string::npos) return std::string();
    const size_t path_start = base.find_first_of("/?#", scheme_end + 3);
    const std::string authority =
        base.substr(0, path_start == std::string::npos ? base.size() : path_start);
    return authority + location;
}

bool IsRedirect(long status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

}  // namespace

namespace {

// One transfer over the optional host transport. Only reached when the opt-in
// switch is on and the URL is loopback, so the offline default never gets here.
CURLcode PerformOverHostSockets(
    XCurlEasyHandle& handle,
    std::vector<uint8_t>* body,
    int64_t* response_code,
    std::string* content_type,
    std::vector<net::HostHeader>* response_headers) {
    std::string url = handle.url;
    std::string method = handle.method;
    std::vector<uint8_t> payload = handle.post_data;

    XferState xfer;
    if (!handle.no_progress) {
        xfer.callback = handle.xferinfo;
        xfer.data = handle.xferinfo_data;
        xfer.uploaded = static_cast<int64_t>(payload.size());
    }

    net::HostResponse response;
    for (int hop = 0; hop < 5; ++hop) {
        net::HostRequest request;
        request.method = method;
        request.url = url;
        request.headers = handle.headers;
        if (!handle.user_agent.empty()) {
            request.headers.push_back(net::HostHeader{"User-Agent", handle.user_agent});
        }
        request.body = payload;
        request.timeout_ms = handle.timeout_sec > 0 ? handle.timeout_sec * 1000 : 30000;
        if (xfer.callback) {
            request.progress = &XferProgressThunk;
            request.progress_context = &xfer;
        }
        response = net::HostPerform(request);
        xfer.downloaded = static_cast<int64_t>(response.body.size());

        if (!response.ok) {
            if (response.timed_out) return CURLE_OPERATION_TIMEDOUT;
            if (response.cancelled) return CURLE_ABORTED_BY_CALLBACK;
            return CURLE_COULDNT_CONNECT;
        }
        if (!handle.follow_location || !IsRedirect(static_cast<long>(response.status_code))) break;
        const std::string* location = net::FindHeader(response.headers, "Location");
        if (!location) break;
        const std::string next = ResolveLocation(url, *location);
        if (next.empty()) break;
        if (response.status_code == 303 || ((response.status_code == 301 || response.status_code == 302) &&
                                            method == "POST")) {
            method = "GET";
            payload.clear();
            xfer.uploaded = 0;
        }
        url = next;
    }

    if (!response.ok) return CURLE_COULDNT_CONNECT;
    *body = std::move(response.body);
    *response_code = static_cast<int64_t>(response.status_code);
    *response_headers = std::move(response.headers);
    const std::string* type = net::FindHeader(*response_headers, "Content-Type");
    *content_type = type ? *type : std::string();
    return CURLE_OK;
}

}  // namespace

extern "C" {

CURLcode curl_global_init(int64_t flags) {
    (void)flags;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_global_inited = true;
    return CURLE_OK;
}

void curl_global_cleanup(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_handles.clear();
    g_multis.clear();
    g_global_inited = false;
    g_multi_wake.notify_all();
}

CURL* curl_easy_init(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto h = std::make_shared<XCurlEasyHandle>();
    void* raw = h.get();
    g_handles[raw] = std::move(h);
    return raw;
}

void curl_easy_cleanup(CURL* curl) {
    if (!curl) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& multi : g_multis) DetachLocked(*multi.second, curl);
    g_handles.erase(curl);
}

void curl_easy_reset(CURL* curl) {
    if (!curl) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_handles.find(curl);
    if (it != g_handles.end()) {
        *it->second = XCurlEasyHandle{};
    }
}

CURL* curl_easy_duphandle(CURL* curl) {
    if (!curl) return nullptr;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_handles.find(curl);
    if (it == g_handles.end()) return nullptr;
    auto copy = std::make_shared<XCurlEasyHandle>(*it->second);
    copy->response_headers.clear();
    copy->downloaded_bytes = 0;
    void* raw = copy.get();
    g_handles[raw] = std::move(copy);
    return raw;
}

CURLcode curl_easy_pause(CURL* curl, int bitmask) {
    if (!curl) return CURLE_BAD_FUNCTION_ARGUMENT;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_handles.find(curl);
    if (it == g_handles.end()) return CURLE_BAD_FUNCTION_ARGUMENT;
    it->second->paused = (bitmask & (CURLPAUSE_RECV | CURLPAUSE_SEND)) != 0;
    return CURLE_OK;
}

CURLcode curl_easy_setopt(CURL* curl, CURLoption option, ...) {
    if (!curl) return CURLE_BAD_FUNCTION_ARGUMENT;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_handles.find(curl);
    if (it == g_handles.end()) return CURLE_BAD_FUNCTION_ARGUMENT;
    auto& h = *it->second;

    va_list args;
    va_start(args, option);
    CURLcode rc = CURLE_OK;
    switch (option) {
        case CURLOPT_URL: {
            const char* s = va_arg(args, const char*);
            h.url = s ? s : "";
            break;
        }
        case CURLOPT_CUSTOMREQUEST: {
            const char* s = va_arg(args, const char*);
            if (s) h.method = s;
            break;
        }
        case CURLOPT_USERAGENT: {
            const char* s = va_arg(args, const char*);
            h.user_agent = s ? s : "";
            break;
        }
        case CURLOPT_POST: {
            const long v = va_arg(args, long);
            if (v) h.method = "POST";
            break;
        }
        case CURLOPT_POSTFIELDS: {
            const char* p = va_arg(args, const char*);
            if (p) {
                const size_t size = std::strlen(p);
                h.post_data.assign(reinterpret_cast<const uint8_t*>(p),
                                   reinterpret_cast<const uint8_t*>(p) + size);
            }
            break;
        }
        case CURLOPT_POSTFIELDSIZE: {
            const long size = va_arg(args, long);
            if (size >= 0 && static_cast<size_t>(size) <= h.post_data.size()) {
                h.post_data.resize(static_cast<size_t>(size));
            }
            break;
        }
        case CURLOPT_WRITEFUNCTION: {
            h.write_cb = va_arg(args, curl_write_callback);
            break;
        }
        case CURLOPT_WRITEDATA: {
            h.write_data = va_arg(args, void*);
            break;
        }
        case CURLOPT_XFERINFOFUNCTION: {
            h.xferinfo = va_arg(args, curl_xferinfo_callback);
            break;
        }
        case CURLOPT_XFERINFODATA: {
            h.xferinfo_data = va_arg(args, void*);
            break;
        }
        case CURLOPT_NOPROGRESS: {
            h.no_progress = va_arg(args, long) != 0;
            break;
        }
        case CURLOPT_HTTPHEADER: {
            const curl_slist* list = va_arg(args, curl_slist*);
            h.headers.clear();
            for (; list; list = list->next) {
                if (!list->data) continue;
                const std::string line = list->data;
                const size_t colon = line.find(':');
                if (colon == std::string::npos) continue;
                std::string value = line.substr(colon + 1);
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                    value.erase(value.begin());
                }
                h.headers.push_back(net::HostHeader{line.substr(0, colon), value});
            }
            break;
        }
        case CURLOPT_TIMEOUT: {
            h.timeout_sec = va_arg(args, long);
            break;
        }
        case CURLOPT_FOLLOWLOCATION: {
            h.follow_location = va_arg(args, long) != 0;
            break;
        }
        case CURLOPT_SSL_VERIFYPEER: {
            (void)va_arg(args, long);
            break;
        }
        default:
            break;
    }
    va_end(args);
    return rc;
}

CURLcode curl_easy_perform(CURL* curl) {
    if (!curl) return CURLE_BAD_FUNCTION_ARGUMENT;
    std::shared_ptr<XCurlEasyHandle> handle;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_handles.find(curl);
        if (it == g_handles.end()) return CURLE_BAD_FUNCTION_ARGUMENT;
        handle = it->second;
    }
    if (handle->url.empty()) return CURLE_URL_MALFORMAT;
    if (handle->paused) return CURLE_OK;

    std::vector<uint8_t> body;
    int64_t code = 0;
    std::string content_type;
    std::vector<net::HostHeader> response_headers;

    if (net::HostSocketsAllowUrl(handle->url)) {
        const CURLcode rc =
            PerformOverHostSockets(*handle, &body, &code, &content_type, &response_headers);
        if (rc != CURLE_OK) return rc;
    } else {
        std::lock_guard<std::mutex> lock(g_mutex);
        bool matched = false;
        for (const auto& rule : g_mocks) {
            if (handle->url.rfind(rule.url_prefix, 0) == 0) {
                code = rule.response_code;
                content_type = rule.content_type;
                body = rule.body;
                matched = true;
                break;
            }
        }
        if (!matched) {
            code = 503;
            content_type = "application/json";
            const std::string fallback = "{\"status\":\"offline\",\"emulator\":\"Blackwall-XCurl\"}";
            body.assign(fallback.begin(), fallback.end());
        }
        response_headers.clear();
        response_headers.push_back(net::HostHeader{"Content-Type", content_type});
        response_headers.push_back(net::HostHeader{"X-Blackwall-Offline", "1"});
    }

    curl_write_callback cb = nullptr;
    void* write_data = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        handle->response_code = code;
        handle->content_type = content_type;
        handle->downloaded_bytes = static_cast<int64_t>(body.size());
        handle->response_headers = response_headers;
        cb = handle->write_cb;
        write_data = handle->write_data;
    }

    if (cb && !body.empty()) {
        const size_t written = cb(reinterpret_cast<char*>(body.data()), 1, body.size(), write_data);
        if (written != body.size()) {
            return CURLE_WRITE_ERROR;
        }
    }
    return CURLE_OK;
}

CURLcode curl_easy_getinfo(CURL* curl, CURLINFO info, ...) {
    if (!curl) return CURLE_BAD_FUNCTION_ARGUMENT;
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_handles.find(curl);
    if (it == g_handles.end()) return CURLE_BAD_FUNCTION_ARGUMENT;
    const auto& h = *it->second;

    va_list args;
    va_start(args, info);
    CURLcode rc = CURLE_OK;
    switch (info) {
        case CURLINFO_RESPONSE_CODE: {
            long* out = va_arg(args, long*);
            if (out) *out = static_cast<long>(h.response_code);
            break;
        }
        case CURLINFO_SIZE_DOWNLOAD_T: {
            int64_t* out = va_arg(args, int64_t*);
            if (out) *out = h.downloaded_bytes;
            break;
        }
        case CURLINFO_CONTENT_TYPE: {
            const char** out = va_arg(args, const char**);
            if (out) *out = h.content_type.c_str();
            break;
        }
        default:
            rc = CURLE_BAD_FUNCTION_ARGUMENT;
            break;
    }
    va_end(args);
    return rc;
}

const char* curl_easy_strerror(CURLcode code) {
    switch (code) {
        case CURLE_OK: return "No error";
        case CURLE_UNSUPPORTED_PROTOCOL: return "Unsupported protocol";
        case CURLE_URL_MALFORMAT: return "URL using bad/illegal format";
        case CURLE_COULDNT_CONNECT: return "Couldn't connect to server";
        case CURLE_PARTIAL_FILE: return "A file given with FILE or FTP couldn't be stored";
        case CURLE_WRITE_ERROR: return "Failed writing received data";
        case CURLE_OPERATION_TIMEDOUT: return "Timeout was reached";
        case CURLE_SSL_CONNECT_ERROR: return "SSL connect error";
        case CURLE_ABORTED_BY_CALLBACK: return "Operation was aborted by an application callback";
        case CURLE_BAD_FUNCTION_ARGUMENT: return "Bad function argument";
        case CURLE_GOT_NOTHING: return "Server returned nothing (no headers, no data)";
        case CURLE_SSL_CACERT: return "SSL certificate problem";
        default: return "Unknown error";
    }
}

curl_slist* curl_slist_append(curl_slist* list, const char* string) {
    if (!string) return list;
    auto* node = static_cast<curl_slist*>(std::malloc(sizeof(curl_slist)));
    if (!node) return nullptr;
    const size_t len = std::strlen(string);
    node->data = static_cast<char*>(std::malloc(len + 1));
    if (!node->data) {
        std::free(node);
        return nullptr;
    }
    std::memcpy(node->data, string, len + 1);
    node->next = nullptr;
    if (!list) return node;
    curl_slist* tail = list;
    while (tail->next) tail = tail->next;
    tail->next = node;
    return list;
}

void curl_slist_free_all(curl_slist* list) {
    while (list) {
        curl_slist* next = list->next;
        std::free(list->data);
        std::free(list);
        list = next;
    }
}

const char* curl_version(void) {
    return "Blackwall-XCurl/8.0.0-HLE";
}

CURLM* curl_multi_init(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto m = std::make_unique<XCurlMultiHandle>();
    void* raw = m.get();
    g_multis[raw] = std::move(m);
    return raw;
}

CURLMcode curl_multi_cleanup(CURLM* multi) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_multis.erase(multi) == 0) return CURLM_BAD_HANDLE;
    g_multi_wake.notify_all();
    return CURLM_OK;
}

const char* curl_multi_strerror(CURLMcode code) {
    switch (code) {
        case CURLM_OK: return "No error";
        case CURLM_BAD_HANDLE: return "Invalid multi handle";
        case CURLM_BAD_EASY_HANDLE: return "Invalid easy handle";
        case CURLM_ADDED_ALREADY: return "The easy handle is already added to a multi handle";
        default: return "Unknown error";
    }
}

CURLMcode curl_multi_add_handle(CURLM* multi, CURL* curl) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_multis.find(multi);
    if (it == g_multis.end()) return CURLM_BAD_HANDLE;
    if (g_handles.find(curl) == g_handles.end()) return CURLM_BAD_EASY_HANDLE;
    for (const auto& other : g_multis) {
        const auto& attached = other.second->attached;
        if (std::find(attached.begin(), attached.end(), curl) != attached.end()) return CURLM_ADDED_ALREADY;
    }
    it->second->attached.push_back(curl);
    it->second->pending.push_back(curl);
    g_multi_wake.notify_all();
    return CURLM_OK;
}

CURLMcode curl_multi_remove_handle(CURLM* multi, CURL* curl) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_multis.find(multi);
    if (it == g_multis.end()) return CURLM_BAD_HANDLE;
    if (g_handles.find(curl) == g_handles.end()) return CURLM_BAD_EASY_HANDLE;
    DetachLocked(*it->second, curl);
    return CURLM_OK;
}

CURLMcode curl_multi_perform(CURLM* multi, int* running_handles) {
    std::vector<CURL*> batch;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_multis.find(multi);
        if (it == g_multis.end()) return CURLM_BAD_HANDLE;
        batch.swap(it->second->pending);
    }
    for (CURL* curl : batch) {
        // Runs the title's callbacks, which may remove handles or clean up.
        const CURLcode result = curl_easy_perform(curl);
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_multis.find(multi);
        if (it == g_multis.end()) return CURLM_BAD_HANDLE;
        const auto& attached = it->second->attached;
        if (std::find(attached.begin(), attached.end(), curl) == attached.end()) continue;
        CURLMsg msg{};
        msg.msg = CURLMSG_DONE;
        msg.easy_handle = curl;
        msg.data.result = result;
        it->second->done.push_back(msg);
    }
    if (running_handles) *running_handles = 0;
    return CURLM_OK;
}

CURLMsg* curl_multi_info_read(CURLM* multi, int* msgs_in_queue) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_multis.find(multi);
    if (it == g_multis.end() || it->second->done.empty()) {
        if (msgs_in_queue) *msgs_in_queue = 0;
        return nullptr;
    }
    XCurlMultiHandle& m = *it->second;
    m.current = m.done.front();
    m.done.pop_front();
    if (msgs_in_queue) *msgs_in_queue = static_cast<int>(m.done.size());
    return &m.current;
}

// With no sockets of its own to wait on, this returns once a transfer is
// waiting for curl_multi_perform, or when the timeout has passed.
CURLMcode curl_multi_poll(
    CURLM* multi,
    struct curl_waitfd* /*extra_fds*/,
    unsigned int /*extra_nfds*/,
    int timeout_ms,
    int* numfds) {
    if (numfds) *numfds = 0;
    std::unique_lock<std::mutex> lock(g_mutex);
    if (g_multis.find(multi) == g_multis.end()) return CURLM_BAD_HANDLE;
    if (timeout_ms > 0) {
        g_multi_wake.wait_for(lock, std::chrono::milliseconds(timeout_ms), [multi] {
            auto it = g_multis.find(multi);
            return it == g_multis.end() || !it->second->pending.empty();
        });
    }
    return CURLM_OK;
}

CURLcode xcurl_register_mock_response(
    const char* url_prefix,
    int64_t response_code,
    const char* content_type,
    const void* body,
    size_t body_size) {
    if (!url_prefix) return CURLE_BAD_FUNCTION_ARGUMENT;
    std::lock_guard<std::mutex> lock(g_mutex);
    XCurlMockRule rule{};
    rule.url_prefix = url_prefix;
    rule.response_code = response_code;
    rule.content_type = content_type ? content_type : "application/octet-stream";
    if (body && body_size > 0) {
        const auto* b = static_cast<const uint8_t*>(body);
        rule.body.assign(b, b + body_size);
    }
    g_mocks.push_back(std::move(rule));
    return CURLE_OK;
}

void xcurl_clear_mocks(void) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_mocks.clear();
}

}  // extern "C"
