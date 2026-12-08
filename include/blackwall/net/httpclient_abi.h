// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

#include "blackwall/gdk/xgameruntime_abi.h"

#if defined(_WIN32)
#if defined(BLACKWALL_BUILDING_LIBHTTPCLIENT)
#define BLACKWALL_HC_API __declspec(dllexport)
#else
#define BLACKWALL_HC_API __declspec(dllimport)
#endif
#else
#define BLACKWALL_HC_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef XGameResult SX_HRESULT;
#ifndef SX_S_OK
#define SX_S_OK XGR_S_OK
#endif
#ifndef SX_E_INVALIDARG
#define SX_E_INVALIDARG XGR_E_INVALIDARG
#endif

// A call handle names a reference-counted call object: HCHttpCallDuplicateHandle
// adds a reference and HCHttpCallCloseHandle releases one, so a handle stays
// readable until the last reference is closed.
typedef struct HC_CALL* HCCallHandle;

// Trace.h (GDK). The enumerator values are the ones the title's own header
// compiles in, and HCTraceImplArea is the layout the guest passes by pointer.
enum HCTraceLevel : int32_t {
    HCTraceLevel_Off = 0,
    HCTraceLevel_Error = 1,
    HCTraceLevel_Warning = 2,
    HCTraceLevel_Important = 3,
    HCTraceLevel_Information = 4,
    HCTraceLevel_Verbose = 5,
};

struct HCTraceImplArea {
    const char* Name;
    HCTraceLevel Verbosity;
};

BLACKWALL_HC_API SX_HRESULT HCInitialize(void* args);
BLACKWALL_HC_API void HCCleanup(void);
BLACKWALL_HC_API SX_HRESULT HCCleanupAsync(XAsyncBlock* async);
BLACKWALL_HC_API uint32_t HCIsInitialized(void);
BLACKWALL_HC_API SX_HRESULT HCGetLibVersion(const char** version);

BLACKWALL_HC_API SX_HRESULT HCHttpCallCreate(HCCallHandle* call);
BLACKWALL_HC_API SX_HRESULT HCHttpCallCloseHandle(HCCallHandle call);
// Returns the same handle with one more reference; nullptr for a bad handle.
BLACKWALL_HC_API HCCallHandle HCHttpCallDuplicateHandle(HCCallHandle call);
BLACKWALL_HC_API SX_HRESULT HCHttpCallGetRequestUrl(HCCallHandle call, const char** url);
BLACKWALL_HC_API SX_HRESULT HCHttpCallSetTracing(HCCallHandle call, bool trace_call);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetUrl(
    HCCallHandle call,
    const char* method,
    const char* url);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetHeader(
    HCCallHandle call,
    const char* header_name,
    const char* header_value,
    uint32_t allow_tracing);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetRequestBodyBytes(
    HCCallHandle call,
    const uint8_t* request_body_bytes,
    uint32_t request_body_size);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetTimeout(
    HCCallHandle call,
    uint32_t timeout_in_seconds);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestGetTimeout(
    HCCallHandle call,
    uint32_t* timeout_in_seconds);

// Retry policy: a retried call waits at least two seconds, and the window bounds
// how long retries may run before the call fails outright.
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestGetRetryAllowed(
    HCCallHandle call,
    bool* retry_allowed);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetRetryAllowed(
    HCCallHandle call,
    bool retry_allowed);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestGetRetryDelay(
    HCCallHandle call,
    uint32_t* retry_delay_in_seconds);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetRetryDelay(
    HCCallHandle call,
    uint32_t retry_delay_in_seconds);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestGetRetryCacheId(
    HCCallHandle call,
    uint32_t* retry_cache_id);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetRetryCacheId(
    HCCallHandle call,
    uint32_t retry_cache_id);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestGetTimeoutWindow(
    HCCallHandle call,
    uint32_t* timeout_window_in_seconds);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetTimeoutWindow(
    HCCallHandle call,
    uint32_t timeout_window_in_seconds);

BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestGetUrl(
    HCCallHandle call,
    const char** method,
    const char** url);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestGetNumHeaders(
    HCCallHandle call,
    uint32_t* num_headers);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestGetHeaderAtIndex(
    HCCallHandle call,
    uint32_t header_index,
    const char** header_name,
    const char** header_value);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestGetRequestBodyBytes(
    HCCallHandle call,
    const uint8_t** request_body_bytes,
    uint32_t* request_body_size);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetRequestBodyString(
    HCCallHandle call,
    const char* request_body_string);

// Executes the HTTP call (against registered mocks or offline synthetic handler)
// and completes the provided XAsyncBlock (if non-null).
BLACKWALL_HC_API SX_HRESULT HCHttpCallPerformAsync(
    HCCallHandle call,
    XAsyncBlock* async_block);
BLACKWALL_HC_API SX_HRESULT HCHttpCallCancelAsync(HCCallHandle call);

BLACKWALL_HC_API SX_HRESULT HCHttpCallResponseGetStatusCode(
    HCCallHandle call,
    uint32_t* status_code);
BLACKWALL_HC_API SX_HRESULT HCHttpCallResponseGetNetworkErrorCode(
    HCCallHandle call,
    SX_HRESULT* network_error_code,
    uint32_t* platform_network_error_code);
BLACKWALL_HC_API SX_HRESULT HCHttpCallResponseGetResponseString(
    HCCallHandle call,
    const char** response_string);
BLACKWALL_HC_API SX_HRESULT HCHttpCallResponseGetResponseBodyBytesSize(
    HCCallHandle call,
    size_t* buffer_size);
BLACKWALL_HC_API SX_HRESULT HCHttpCallResponseGetResponseBodyBytes(
    HCCallHandle call,
    size_t buffer_size,
    uint8_t* buffer,
    size_t* buffer_used);
BLACKWALL_HC_API SX_HRESULT HCHttpCallResponseGetHeader(
    HCCallHandle call,
    const char* header_name,
    const char** header_value);
BLACKWALL_HC_API SX_HRESULT HCHttpCallResponseGetNumHeaders(
    HCCallHandle call,
    uint32_t* num_headers);
BLACKWALL_HC_API SX_HRESULT HCHttpCallResponseGetHeaderAtIndex(
    HCCallHandle call,
    uint32_t header_index,
    const char** header_name,
    const char** header_value);
// The platform's own description of a failed call, or nullptr when the call did
// not fail below HTTP.
BLACKWALL_HC_API SX_HRESULT HCHttpCallResponseGetPlatformNetworkErrorMessage(
    HCCallHandle call,
    const char** platform_network_error_message);

// Trace.h (GDK). Blackwall has one switch, BLACKWALL_TRACE, so the level it
// reports is HCTraceLevel_Verbose when that is set and HCTraceLevel_Off when it
// is not, and HCTraceImplMessage routes to the shim's stderr log.
BLACKWALL_HC_API SX_HRESULT HCSettingsGetTraceLevel(HCTraceLevel* trace_level);
BLACKWALL_HC_API void HCTraceImplMessage(
    const HCTraceImplArea* area,
    HCTraceLevel level,
    const char* format,
    ...);
BLACKWALL_HC_API void HCTraceSetEtwEnabled(bool enabled);

// Deterministic offline mock registration for Blackwall tests & offline play
BLACKWALL_HC_API SX_HRESULT HCHttpCallRegisterMock(
    const char* method,
    const char* url_prefix,
    uint32_t status_code,
    const uint8_t* body,
    uint32_t body_size,
    const char* content_type);
BLACKWALL_HC_API void HCHttpCallClearMocks(void);

#ifdef __cplusplus
}
#endif
