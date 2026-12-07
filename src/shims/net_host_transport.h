// SPDX-License-Identifier: GPL-3.0-or-later
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
//
// Optional host HTTP/TLS transport shared by the libHttpClient.GDK and XCurl
// shims. The default is the offline mock registry: nothing here opens a socket
// unless BLACKWALL_NET_HOST_SOCKETS opts in, and even then only a loopback
// target is allowed. A title's external traffic stays blocked in both modes.

#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace blackwall::net {

struct HostHeader {
    std::string name;
    std::string value;
};

struct HostRequest {
    std::string method = "GET";
    std::string url;
    std::vector<HostHeader> headers;
    std::vector<uint8_t> body;
    int64_t timeout_ms = 30000;
    // Cancel signals polled while the request is in flight: the epoch changing,
    // or the progress check reporting true. Both may be null/zero.
    const std::atomic<uint64_t>* cancel_epoch = nullptr;
    uint64_t cancel_generation = 0;
    bool (*progress)(void* context) = nullptr;
    void* progress_context = nullptr;
};

struct HostResponse {
    bool attempted = false;   // a host socket was actually opened
    bool ok = false;
    bool timed_out = false;
    bool cancelled = false;
    uint32_t status_code = 0;
    uint32_t platform_error = 0;   // WinHTTP / Win32 error, when one was raised
    std::string error_text;
    std::vector<HostHeader> headers;
    std::vector<uint8_t> body;
};

// Opt-in switch, read per request: BLACKWALL_NET_HOST_SOCKETS=1|true|yes|on.
bool HostSocketsEnabled();

// The host a request may reach: the opt-in must be on *and* the URL loopback.
bool HostSocketsAllowUrl(const std::string& url);

// True for localhost, 127.0.0.0/8 and ::1 -- the only hosts that ever qualify.
bool IsLoopbackUrl(const std::string& url);

// Runs one request over a host socket. Non-Windows hosts report attempted=false.
HostResponse HostPerform(const HostRequest& request);

// Case-insensitive header lookup; null when the header is absent.
const std::string* FindHeader(const std::vector<HostHeader>& headers, const std::string& name);

}  // namespace blackwall::net
