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
#ifndef SX_E_FAIL
#define SX_E_FAIL XGR_E_FAIL
#endif
#ifndef SX_E_ABORT
#define SX_E_ABORT XGR_E_ABORT
#endif

typedef struct HC_CALL* HCCallHandle;

BLACKWALL_HC_API SX_HRESULT HCInitialize(void* args);
BLACKWALL_HC_API void HCCleanup(void);
BLACKWALL_HC_API uint32_t HCIsInitialized(void);
BLACKWALL_HC_API SX_HRESULT HCGetLibVersion(const char** version);

BLACKWALL_HC_API SX_HRESULT HCHttpCallCreate(HCCallHandle* call);
BLACKWALL_HC_API SX_HRESULT HCHttpCallCloseHandle(HCCallHandle call);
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
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetRequestBodyString(
    HCCallHandle call,
    const char* request_body_string);
BLACKWALL_HC_API SX_HRESULT HCHttpCallRequestSetTimeout(
    HCCallHandle call,
    uint32_t timeout_in_seconds);

// Executes the HTTP call (against registered mocks or offline synthetic handler)
// and completes the provided XAsyncBlock (if non-null).
BLACKWALL_HC_API SX_HRESULT HCHttpCallPerformAsync(
    HCCallHandle call,
    XAsyncBlock* async_block);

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
