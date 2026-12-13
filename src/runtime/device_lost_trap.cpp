// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/device_lost_trap.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstring>
#include <cstdio>
#include <cstdlib>

namespace blackwall::runtime {

namespace {

constexpr DWORD kDbgPrintExceptionAnsi = 0x40010006u;   // DBG_PRINTEXCEPTION_C
constexpr DWORD kDbgPrintExceptionWide = 0x4001000Au;   // DBG_PRINTEXCEPTION_WIDE_C

constexpr size_t kMaxTrapMessage = 1024;
constexpr ULONG kTrapFlag = /*CALL_IS_FIRST*/ 0x1UL;

// The vector handler runs for every debug-print exception in the process, so
// the fast path has to cost nothing: one code check, then one bounded read.
// Everything the callback needs lives in fixed buffers; the exception path
// must not allocate.

char g_message[kMaxTrapMessage];
volatile LONG g_installed = 0;
PVOID g_veh_handle = nullptr;
DeviceLostTrapCallback g_callback = nullptr;
void* g_user = nullptr;
volatile LONG g_in_callback = 0;

// A bounded read of the debug string. The pointer arrives from the exception
// record of a system debug print, so it is normally good, but the trap never
// trusts it: VirtualQuery has to name a committed, readable region that holds
// the whole length.
size_t BoundedStrlen(const char* text, size_t cap) {
    size_t len = 0;
    while (len < cap && text[len] != 0) ++len;
    return len;
}

bool ReadDebugString(const void* address, size_t bytes, bool wide,
                     char* out, size_t cap, size_t* out_len) {
    *out_len = 0;
    if (!address || bytes == 0) return false;
    if (bytes > kMaxTrapMessage * (wide ? 2u : 1u)) {
        bytes = kMaxTrapMessage * (wide ? 2u : 1u);
    }
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(address, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const uint32_t read_flags = PAGE_READONLY | PAGE_READWRITE |
                                PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & read_flags) == 0) return false;
    const uintptr_t region_end =
        reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (reinterpret_cast<uintptr_t>(address) + bytes > region_end) {
        bytes = region_end - reinterpret_cast<uintptr_t>(address);
    }
    if (bytes == 0) return false;
    if (!wide) {
        const size_t len = bytes < cap - 1 ? bytes : cap - 1;
        std::memcpy(out, address, len);
        out[len] = 0;
        // Cut at the first NUL: the buffer may extend past the string.
        out[BoundedStrlen(out, len)] = 0;
        *out_len = BoundedStrlen(out, cap);
        return *out_len != 0;
    }
    // Wide: convert with the CRT-less route, one code unit at a time, ASCII
    // and the BMP range D3D12 messages actually use.
    const wchar_t* text = static_cast<const wchar_t*>(address);
    const size_t units = bytes / 2;
    size_t written = 0;
    for (size_t i = 0; i < units && written + 4 < cap; ++i) {
        const unsigned code = static_cast<unsigned>(text[i]);
        if (code == 0) break;
        if (code < 0x80) {
            out[written++] = static_cast<char>(code);
        } else if (code < 0x800) {
            out[written++] = static_cast<char>(0xC0 | (code >> 6));
            out[written++] = static_cast<char>(0x80 | (code & 0x3F));
        } else {
            out[written++] = static_cast<char>(0xE0 | (code >> 12));
            out[written++] = static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out[written++] = static_cast<char>(0x80 | (code & 0x3F));
        }
    }
    out[written] = 0;
    *out_len = written;
    return written != 0;
}

bool MatchesNoCase(const char* text, size_t len, const char* needle) {
    const size_t needle_len = std::strlen(needle);
    if (len < needle_len) return false;
    for (size_t i = 0; i + needle_len <= len; ++i) {
        size_t j = 0;
        while (j < needle_len) {
            const char a = text[i + j];
            const char b = needle[j];
            char la = a >= 'A' && a <= 'Z' ? static_cast<char>(a - 'A' + 'a') : a;
            char lb = b >= 'A' && b <= 'Z' ? static_cast<char>(b - 'A' + 'a') : b;
            if (la != lb) break;
            ++j;
        }
        if (j == needle_len) return true;
    }
    return false;
}

LONG WINAPI DeviceLostTrapVectoredHandler(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    if (record.ExceptionCode != kDbgPrintExceptionAnsi &&
        record.ExceptionCode != kDbgPrintExceptionWide) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Never re-enter: a callback that prints would loop.
    if (g_in_callback) return EXCEPTION_CONTINUE_SEARCH;
    if (record.NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;

    char message[kMaxTrapMessage];
    size_t message_len = 0;
    if (!ReadDebugString(reinterpret_cast<const void*>(record.ExceptionInformation[1]),
                         static_cast<size_t>(record.ExceptionInformation[0]),
                         record.ExceptionCode == kDbgPrintExceptionWide,
                         message, sizeof(message), &message_len)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (!MessageNamesDeviceRemoval(message, message_len)) {
        // BLACKWALL_D3D_DEBUG_ECHO=1 echoes every debug-print message the trap
        // intercepts to stderr, not only the device-removal lines; the raw
        // debug-layer text is unsanitized, so the echo stays off by default.
        static const bool echo = []() {
            const char* v = std::getenv("BLACKWALL_D3D_DEBUG_ECHO");
            return v && v[0] == '1';
        }();
        if (echo) {
            char line[kMaxTrapMessage + 64];
            std::snprintf(line, sizeof(line), "[Blackwall][d3d-debug] %.*s\n",
                          static_cast<int>(message_len), message);
            std::fputs(line, stderr);
            std::fflush(stderr);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    StackFrameRecord frames[kMaxStackFrames];
    unsigned count = 0;
    bool truncated = false;
#if defined(_M_X64)
    alignas(16) CONTEXT context;
    RtlCaptureContext(&context);
    count = CaptureContextStack(&context, frames, kMaxStackFrames, &truncated);
#endif
    InterlockedExchange(&g_in_callback, 1);
    g_callback(message, GetCurrentThreadId(), frames, count, truncated, g_user);
    InterlockedExchange(&g_in_callback, 0);
    // The debug print must behave exactly as it would without the trap.
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

bool DeviceLostTrapWantedByEnvironment() {
    const char* text = std::getenv("BLACKWALL_D3D_LOST_TRAP");
    return text && text[0] == '1';
}

bool MessageNamesDeviceRemoval(const char* message, size_t len) {
    if (!message) return false;
    return MatchesNoCase(message, len, "removing device") ||
           MatchesNoCase(message, len, "device removed") ||
           MatchesNoCase(message, len, "device-lost") ||
           MatchesNoCase(message, len, "device lost");
}

bool InstallDeviceLostTrap(DeviceLostTrapCallback callback, void* user) {
    if (!callback) return false;
    if (InterlockedCompareExchange(&g_installed, 1, 0) != 0) return false;
    g_callback = callback;
    g_user = user;
    g_veh_handle = AddVectoredExceptionHandler(kTrapFlag,
                                               &DeviceLostTrapVectoredHandler);
    if (!g_veh_handle) {
        InterlockedExchange(&g_installed, 0);
        g_callback = nullptr;
        g_user = nullptr;
        return false;
    }
    return true;
}

void RemoveDeviceLostTrap() {
    if (InterlockedCompareExchange(&g_installed, 0, 1) != 1) return;
    if (g_veh_handle) {
        RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = nullptr;
    }
    g_callback = nullptr;
    g_user = nullptr;
}

bool DeviceLostTrapInstalled() {
    return g_installed != 0;
}

}  // namespace blackwall::runtime

#else  // !_WIN32

namespace blackwall::runtime {

bool DeviceLostTrapWantedByEnvironment() { return false; }
bool MessageNamesDeviceRemoval(const char*, size_t) { return false; }
bool InstallDeviceLostTrap(DeviceLostTrapCallback, void*) { return false; }
void RemoveDeviceLostTrap() {}
bool DeviceLostTrapInstalled() { return false; }

}  // namespace blackwall::runtime

#endif  // _WIN32
