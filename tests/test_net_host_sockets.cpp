// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
//
// The libHttpClient.GDK and XCurl shims against a real loopback HTTP server:
// what the optional host socket transport does, and what it refuses to do when
// the opt-in switch is off.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <windows.h>

#include "blackwall/net/httpclient_abi.h"
#include "blackwall/net/xcurl_abi.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#define SX_CHECK(cond)                                                          \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_net_host_sockets] FAILED: " #cond               \
                      << " at line " << __LINE__ << "\n";                       \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

std::string ToLower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

// A variadic curl_easy_setopt does not convert a captureless lambda to a
// function pointer, so the progress callback is a real function. It cancels
// once the transfer has been running for 200 ms, which the loopback server's
// 1.5 s pause guarantees has happened by the first report.
int CancelAfterDelay(void* data, int64_t, int64_t, int64_t, int64_t) {
    const auto* started = static_cast<const std::chrono::steady_clock::time_point*>(data);
    const auto waited = std::chrono::steady_clock::now() - *started;
    return waited > std::chrono::milliseconds(200) ? 1 : 0;
}

size_t CurlWriteToString(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* dst = static_cast<std::string*>(userdata);
    const size_t total = size * nmemb;
    dst->append(ptr, total);
    return total;
}

// One HTTP/1.1 connection at a time, which is all these tests need. Every
// response closes the connection, so the client never reuses one.
class LoopbackServer {
public:
    bool Start() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_ == INVALID_SOCKET) return false;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (bind(listen_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
            return false;
        }
        if (listen(listen_, 8) == SOCKET_ERROR) return false;
        int length = sizeof(address);
        if (getsockname(listen_, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR) {
            return false;
        }
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this] { Serve(); });
        return true;
    }

    ~LoopbackServer() { Stop(); }

    void Stop() {
        stop_.store(true);
        if (worker_.joinable()) worker_.join();
        if (listen_ != INVALID_SOCKET) closesocket(listen_);
        listen_ = INVALID_SOCKET;
        WSACleanup();
    }

    std::string Url(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(port_) + path;
    }

    int Served() const { return served_.load(); }

private:
    void Serve() {
        for (;;) {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(listen_, &readable);
            timeval slice{0, 100000};
            const int ready = select(0, &readable, nullptr, nullptr, &slice);
            if (stop_.load()) return;
            if (ready <= 0) continue;
            const SOCKET client = accept(listen_, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            Handle(client);
            closesocket(client);
        }
    }

    static void SendAll(SOCKET client, const std::string& text) {
        size_t sent = 0;
        while (sent < text.size()) {
            const int written =
                send(client, text.data() + sent, static_cast<int>(text.size() - sent), 0);
            if (written <= 0) return;  // the client aborted; nothing to report
            sent += static_cast<size_t>(written);
        }
    }

    static std::string Response(
        const std::string& status,
        const std::string& body,
        const std::string& extra_headers) {
        std::string text = "HTTP/1.1 " + status + "\r\n";
        text += "Content-Type: application/json\r\n";
        text += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        text += "Connection: close\r\n";
        text += extra_headers;
        text += "\r\n";
        text += body;
        return text;
    }

    void Handle(SOCKET client) {
        std::string request;
        char buffer[4096];
        size_t header_end = std::string::npos;
        while (header_end == std::string::npos) {
            const int got = recv(client, buffer, sizeof(buffer), 0);
            if (got <= 0) return;
            request.append(buffer, static_cast<size_t>(got));
            header_end = request.find("\r\n\r\n");
            if (header_end == std::string::npos && request.size() > 64 * 1024) return;
        }

        const std::string head = request.substr(0, header_end);
        const size_t line_end = head.find("\r\n");
        const std::string request_line =
            head.substr(0, line_end == std::string::npos ? head.size() : line_end);
        const size_t first_space = request_line.find(' ');
        const size_t second_space =
            first_space == std::string::npos ? std::string::npos : request_line.find(' ', first_space + 1);
        if (first_space == std::string::npos || second_space == std::string::npos) return;
        const std::string method = request_line.substr(0, first_space);
        const std::string path = request_line.substr(first_space + 1, second_space - first_space - 1);

        size_t content_length = 0;
        std::string client_header;
        size_t cursor = (line_end == std::string::npos) ? head.size() : line_end + 2;
        while (cursor < head.size()) {
            size_t end = head.find("\r\n", cursor);
            if (end == std::string::npos) end = head.size();
            const std::string line = head.substr(cursor, end - cursor);
            cursor = end + 2;
            const size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            const std::string name = ToLower(line.substr(0, colon));
            std::string value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                value.erase(value.begin());
            }
            if (name == "content-length") {
                content_length = static_cast<size_t>(std::strtoull(value.c_str(), nullptr, 10));
            } else if (name == "x-client") {
                client_header = value;
            }
        }

        std::string body = request.substr(header_end + 4);
        while (body.size() < content_length) {
            const int got = recv(client, buffer, sizeof(buffer), 0);
            if (got <= 0) break;
            body.append(buffer, static_cast<size_t>(got));
        }
        if (body.size() > content_length) body.resize(content_length);
        served_.fetch_add(1);

        if (path == "/hello") {
            SendAll(client, Response("200 OK", "{\"hello\":\"blackwall\"}",
                                     "X-Blackwall-Test: loopback\r\n"));
        } else if (path == "/echo") {
            SendAll(client, Response("200 OK", body,
                                     "X-Echo-Method: " + method + "\r\nX-Echo-Client: " +
                                         (client_header.empty() ? std::string("-") : client_header) +
                                         "\r\n"));
        } else if (path == "/slow") {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            SendAll(client, Response("200 OK", "slow", ""));
        } else if (path == "/redirect") {
            SendAll(client, Response("302 Found", "", "Location: /hello\r\n"));
        } else {
            SendAll(client, Response("404 Not Found", "{\"error\":\"missing\"}", ""));
        }
    }

    SOCKET listen_ = INVALID_SOCKET;
    int port_ = 0;
    std::thread worker_;
    std::atomic<bool> stop_{false};
    std::atomic<int> served_{0};
};

void SetHostSockets(const char* value) {
    _putenv_s("BLACKWALL_NET_HOST_SOCKETS", value ? value : "");
}

// The server answers one connection at a time, so a /slow test leaves it busy
// for the rest of its 1.5 s sleep before the next request can be served.
void LetServerSettle() {
    std::this_thread::sleep_for(std::chrono::milliseconds(1700));
}

}  // namespace

namespace {

struct HcResult {
    SX_HRESULT perform = SX_E_FAIL;
    SX_HRESULT network_error = SX_S_OK;
    uint32_t platform_error = 0;
    uint32_t status = 0;
    int callbacks = 0;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
};

std::string HeaderValue(const HcResult& result, const std::string& name) {
    const std::string wanted = ToLower(name);
    for (const auto& header : result.headers) {
        if (ToLower(header.first) == wanted) return header.second;
    }
    return std::string();
}

HcResult RunHc(
    const std::string& method,
    const std::string& url,
    const std::string& body = std::string(),
    uint32_t timeout_seconds = 30) {
    HcResult result;
    HCCallHandle call = nullptr;
    if (HCHttpCallCreate(&call) != SX_S_OK) return result;
    HCHttpCallRequestSetUrl(call, method.c_str(), url.c_str());
    if (!body.empty()) HCHttpCallRequestSetRequestBodyString(call, body.c_str());
    HCHttpCallRequestSetTimeout(call, timeout_seconds);

    XAsyncBlock async{};
    async.context = &result;
    async.callback = [](XAsyncBlock* block) {
        static_cast<HcResult*>(block->context)->callbacks += 1;
    };
    result.perform = HCHttpCallPerformAsync(call, &async);
    HCHttpCallResponseGetStatusCode(call, &result.status);
    HCHttpCallResponseGetNetworkErrorCode(call, &result.network_error, &result.platform_error);

    const char* text = nullptr;
    if (HCHttpCallResponseGetResponseString(call, &text) == SX_S_OK && text) result.body = text;

    uint32_t count = 0;
    if (HCHttpCallResponseGetNumHeaders(call, &count) == SX_S_OK) {
        for (uint32_t index = 0; index < count; ++index) {
            const char* name = nullptr;
            const char* value = nullptr;
            if (HCHttpCallResponseGetHeaderAtIndex(call, index, &name, &value) == SX_S_OK && name) {
                result.headers.emplace_back(name, value ? value : "");
            }
        }
    }
    HCHttpCallCloseHandle(call);
    return result;
}

}  // namespace

int main() {
    LoopbackServer server;
    if (!server.Start()) {
        std::cerr << "[test_net_host_sockets] FAILED: loopback server did not start\n";
        return 1;
    }
    SX_CHECK(HCInitialize(nullptr) == SX_S_OK);
    SX_CHECK(curl_global_init(0) == CURLE_OK);
    HCHttpCallClearMocks();
    xcurl_clear_mocks();

    // 1. Default mode: the loopback server is never reached, the offline answer
    //    is what a title gets, and the async callback still fires.
    {
        SetHostSockets(nullptr);
        const HcResult hc = RunHc("GET", server.Url("/hello"));
        SX_CHECK(hc.perform == SX_S_OK);
        SX_CHECK(hc.callbacks == 1);
        SX_CHECK(hc.status == 503);
        SX_CHECK(hc.body.find("\"offline\"") != std::string::npos);
        SX_CHECK(HeaderValue(hc, "X-Blackwall-Offline") == "1");
        SX_CHECK(HeaderValue(hc, "X-Blackwall-Host-Sockets").empty());

        CURL* curl = curl_easy_init();
        SX_CHECK(curl != nullptr);
        std::string body_out;
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_URL, server.Url("/hello").c_str()) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &CurlWriteToString) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_out) == CURLE_OK);
        SX_CHECK(curl_easy_perform(curl) == CURLE_OK);
        long code = 0;
        SX_CHECK(curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK && code == 503);
        SX_CHECK(body_out.find("\"offline\"") != std::string::npos);
        curl_easy_cleanup(curl);

        SX_CHECK(server.Served() == 0);
    }

    // 2. The opt-in does not open the internet: only a loopback target is
    //    allowed, so a title's external traffic still gets the offline answer.
    {
        SetHostSockets("1");
        const HcResult hc = RunHc("GET", "https://title.mgt.xboxlive.com/config");
        SX_CHECK(hc.status == 503);
        SX_CHECK(HeaderValue(hc, "X-Blackwall-Offline") == "1");
        SX_CHECK(HeaderValue(hc, "X-Blackwall-Host-Sockets").empty());

        CURL* curl = curl_easy_init();
        SX_CHECK(curl != nullptr);
        std::string body_out;
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_URL, "http://example.com/") == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &CurlWriteToString) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_out) == CURLE_OK);
        SX_CHECK(curl_easy_perform(curl) == CURLE_OK);
        long code = 0;
        SX_CHECK(curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK && code == 503);
        curl_easy_cleanup(curl);

        SX_CHECK(server.Served() == 0);
    }

    // 3. Opt-in loopback GET: real status, real body, headers enumerable, and
    //    the async callback fires once.
    {
        SetHostSockets("1");
        const int before = server.Served();
        const HcResult hc = RunHc("GET", server.Url("/hello"));
        SX_CHECK(hc.perform == SX_S_OK);
        SX_CHECK(hc.callbacks == 1);
        SX_CHECK(hc.status == 200);
        SX_CHECK(hc.network_error == SX_S_OK);
        SX_CHECK(hc.body == "{\"hello\":\"blackwall\"}");
        SX_CHECK(HeaderValue(hc, "Content-Type") == "application/json");
        SX_CHECK(HeaderValue(hc, "X-Blackwall-Test") == "loopback");
        SX_CHECK(HeaderValue(hc, "X-Blackwall-Host-Sockets") == "1");
        SX_CHECK(HeaderValue(hc, "X-Blackwall-Offline").empty());
        SX_CHECK(hc.headers.size() >= 3);
        SX_CHECK(server.Served() == before + 1);

        const HcResult missing = RunHc("GET", server.Url("/missing"));
        SX_CHECK(missing.status == 404);
        SX_CHECK(missing.network_error == SX_S_OK);
        SX_CHECK(missing.body == "{\"error\":\"missing\"}");
    }

    // 4. A POST with a request header and a body reaches the server and comes
    //    back through both response accessors.
    {
        const int before = server.Served();
        HCCallHandle call = nullptr;
        SX_CHECK(HCHttpCallCreate(&call) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetUrl(call, "POST", server.Url("/echo").c_str()) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetHeader(call, "X-Client", "blackwall-test", 0) == SX_S_OK);
        const std::string payload = "{\"ping\":1}";
        SX_CHECK(HCHttpCallRequestSetRequestBodyString(call, payload.c_str()) == SX_S_OK);
        SX_CHECK(HCHttpCallPerformAsync(call, nullptr) == SX_S_OK);

        uint32_t status = 0;
        SX_CHECK(HCHttpCallResponseGetStatusCode(call, &status) == SX_S_OK && status == 200);
        const char* text = nullptr;
        SX_CHECK(HCHttpCallResponseGetResponseString(call, &text) == SX_S_OK);
        SX_CHECK(text != nullptr && payload == text);
        const char* method_header = nullptr;
        SX_CHECK(HCHttpCallResponseGetHeader(call, "X-Echo-Method", &method_header) == SX_S_OK);
        SX_CHECK(method_header != nullptr && std::string(method_header) == "POST");
        const char* client_header = nullptr;
        SX_CHECK(HCHttpCallResponseGetHeader(call, "x-echo-client", &client_header) == SX_S_OK);
        SX_CHECK(client_header != nullptr && std::string(client_header) == "blackwall-test");

        size_t size = 0;
        SX_CHECK(HCHttpCallResponseGetResponseBodyBytesSize(call, &size) == SX_S_OK);
        SX_CHECK(size == payload.size());
        std::vector<uint8_t> bytes(size + 8, 0);
        size_t used = 0;
        SX_CHECK(HCHttpCallResponseGetResponseBodyBytes(call, bytes.size(), bytes.data(), &used) == SX_S_OK);
        SX_CHECK(used == payload.size());
        SX_CHECK(HCHttpCallCloseHandle(call) == SX_S_OK);
        SX_CHECK(server.Served() == before + 1);
    }

    // 5. A one-second timeout against a server that answers after 1.5 s is
    //    reported as an aborted call with no status, not as a hang.
    {
        const HcResult hc = RunHc("GET", server.Url("/slow"), std::string(), 1);
        SX_CHECK(hc.perform == SX_S_OK);
        SX_CHECK(hc.status == 0);
        SX_CHECK(hc.network_error == SX_E_ABORT);
        SX_CHECK(hc.platform_error == 12002);
        SX_CHECK(hc.body.empty());
        LetServerSettle();
    }

    // 6. HCCleanup cancels a call that is already on the wire, and the callback
    //    still runs so the title is not left waiting.
    {
        HCCallHandle call = nullptr;
        SX_CHECK(HCHttpCallCreate(&call) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetUrl(call, "GET", server.Url("/slow").c_str()) == SX_S_OK);
        SX_CHECK(HCHttpCallRequestSetTimeout(call, 30) == SX_S_OK);

        std::atomic<int> callbacks{0};
        std::atomic<SX_HRESULT> performed{SX_E_FAIL};
        XAsyncBlock async{};
        async.context = &callbacks;
        async.callback = [](XAsyncBlock* block) {
            static_cast<std::atomic<int>*>(block->context)->fetch_add(1);
        };

        const int before = server.Served();
        std::thread worker([&] { performed.store(HCHttpCallPerformAsync(call, &async)); });
        for (int i = 0; i < 200 && server.Served() == before; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        SX_CHECK(server.Served() == before + 1);
        const auto cancelled_at = std::chrono::steady_clock::now();
        HCCleanup();
        worker.join();
        const auto latency = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - cancelled_at)
                                 .count();
        SX_CHECK(performed.load() == SX_S_OK);
        SX_CHECK(callbacks.load() == 1);
        SX_CHECK(latency < 1000);  // the server answers at 1.5 s; this aborted first
        SX_CHECK(HCInitialize(nullptr) == SX_S_OK);
        LetServerSettle();
    }

    // 7. XCurl over the same transport: POST body, status, size and content type.
    {
        const int before = server.Served();
        CURL* curl = curl_easy_init();
        SX_CHECK(curl != nullptr);
        curl_slist* headers = curl_slist_append(nullptr, "X-Client: xcurl-live");
        std::string body_out;
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_URL, server.Url("/echo").c_str()) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_POST, 1L) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "{\"curl\":1}") == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &CurlWriteToString) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_out) == CURLE_OK);
        SX_CHECK(curl_easy_perform(curl) == CURLE_OK);

        long code = 0;
        int64_t downloaded = 0;
        const char* content_type = nullptr;
        SX_CHECK(curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK && code == 200);
        SX_CHECK(curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &downloaded) == CURLE_OK);
        SX_CHECK(curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type) == CURLE_OK);
        SX_CHECK(body_out == "{\"curl\":1}");
        SX_CHECK(downloaded == static_cast<int64_t>(body_out.size()));
        SX_CHECK(content_type != nullptr && std::string(content_type) == "application/json");
        SX_CHECK(server.Served() == before + 1);

        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
    }

    // 8. The multi interface drives the same real transfer.
    {
        CURL* curl = curl_easy_init();
        CURLM* multi = curl_multi_init();
        SX_CHECK(curl != nullptr && multi != nullptr);
        std::string body_out;
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_URL, server.Url("/hello").c_str()) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &CurlWriteToString) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_out) == CURLE_OK);
        SX_CHECK(curl_multi_add_handle(multi, curl) == CURLM_OK);
        int running = -1;
        SX_CHECK(curl_multi_perform(multi, &running) == CURLM_OK && running == 0);
        SX_CHECK(body_out == "{\"hello\":\"blackwall\"}");
        int queued = -1;
        CURLMsg* message = curl_multi_info_read(multi, &queued);
        SX_CHECK(message != nullptr && message->msg == CURLMSG_DONE);
        SX_CHECK(message->easy_handle == curl && message->data.result == CURLE_OK);
        SX_CHECK(curl_multi_remove_handle(multi, curl) == CURLM_OK);
        SX_CHECK(curl_multi_cleanup(multi) == CURLM_OK);
        curl_easy_cleanup(curl);
    }

    // 9. A redirect is returned as-is unless CURLOPT_FOLLOWLOCATION asks for it.
    {
        CURL* curl = curl_easy_init();
        SX_CHECK(curl != nullptr);
        std::string body_out;
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_URL, server.Url("/redirect").c_str()) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &CurlWriteToString) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_out) == CURLE_OK);
        SX_CHECK(curl_easy_perform(curl) == CURLE_OK);
        long code = 0;
        SX_CHECK(curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK && code == 302);

        SX_CHECK(curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L) == CURLE_OK);
        body_out.clear();
        SX_CHECK(curl_easy_perform(curl) == CURLE_OK);
        SX_CHECK(curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK && code == 200);
        SX_CHECK(body_out == "{\"hello\":\"blackwall\"}");
        curl_easy_cleanup(curl);
    }

    // 10. A progress callback that returns non-zero cancels the transfer, which
    //     is how a title abandons a request it no longer needs.
    {
        CURL* curl = curl_easy_init();
        SX_CHECK(curl != nullptr);
        const auto started = std::chrono::steady_clock::now();
        std::string body_out;
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_URL, server.Url("/slow").c_str()) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &CancelAfterDelay) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &started) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &CurlWriteToString) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_out) == CURLE_OK);
        SX_CHECK(curl_easy_perform(curl) == CURLE_ABORTED_BY_CALLBACK);
        SX_CHECK(body_out.empty());
        curl_easy_cleanup(curl);
        LetServerSettle();
    }

    // 11. CURLOPT_TIMEOUT maps to libcurl's own timeout result.
    {
        CURL* curl = curl_easy_init();
        SX_CHECK(curl != nullptr);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_URL, server.Url("/slow").c_str()) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_TIMEOUT, 1L) == CURLE_OK);
        SX_CHECK(curl_easy_perform(curl) == CURLE_OPERATION_TIMEDOUT);
        curl_easy_cleanup(curl);
        LetServerSettle();
    }

    // 12. duphandle copies the options, and a paused handle opens no connection.
    {
        CURL* curl = curl_easy_init();
        SX_CHECK(curl != nullptr);
        std::string body_out;
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_URL, server.Url("/hello").c_str()) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &CurlWriteToString) == CURLE_OK);
        SX_CHECK(curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_out) == CURLE_OK);

        CURL* duplicate = curl_easy_duphandle(curl);
        SX_CHECK(duplicate != nullptr);
        std::string duplicate_body;
        SX_CHECK(curl_easy_setopt(duplicate, CURLOPT_WRITEDATA, &duplicate_body) == CURLE_OK);
        SX_CHECK(curl_easy_perform(duplicate) == CURLE_OK);
        SX_CHECK(duplicate_body == "{\"hello\":\"blackwall\"}");
        curl_easy_cleanup(duplicate);

        const int before = server.Served();
        SX_CHECK(curl_easy_pause(curl, CURLPAUSE_ALL) == CURLE_OK);
        SX_CHECK(curl_easy_perform(curl) == CURLE_OK);
        SX_CHECK(server.Served() == before);
        SX_CHECK(curl_easy_pause(curl, CURLPAUSE_CONT) == CURLE_OK);
        SX_CHECK(curl_easy_perform(curl) == CURLE_OK);
        SX_CHECK(body_out == "{\"hello\":\"blackwall\"}");
        SX_CHECK(server.Served() == before + 1);
        curl_easy_cleanup(curl);
    }

    // 13. The new error strings report the codes the transport now returns.
    {
        SX_CHECK(std::string(curl_multi_strerror(CURLM_BAD_HANDLE)) == "Invalid multi handle");
        SX_CHECK(std::string(curl_multi_strerror(CURLM_OK)) == "No error");
        SX_CHECK(std::string(curl_easy_strerror(CURLE_ABORTED_BY_CALLBACK)).find("aborted") !=
                 std::string::npos);
    }

    // 14. A switch value that is not a truthy word leaves the offline default in
    //     place, so a title cannot turn the transport on by accident.
    {
        SetHostSockets("0");
        const int before = server.Served();
        const HcResult hc = RunHc("GET", server.Url("/hello"));
        SX_CHECK(hc.status == 503);
        SX_CHECK(HeaderValue(hc, "X-Blackwall-Offline") == "1");
        SX_CHECK(server.Served() == before);
        SetHostSockets(nullptr);
    }

    server.Stop();
    curl_global_cleanup();
    HCCleanup();
    std::cout << "[PASS] test_net_host_sockets (loopback HTTP transport, offline default)\n";
    return 0;
}
