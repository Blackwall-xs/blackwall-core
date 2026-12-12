// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/audio/audio_guardrails.h"

#include <atomic>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <objbase.h>
#endif

namespace blackwall::audio {

uint32_t SanitizeXAudio2VoiceFlags(uint32_t flags) noexcept {
    return flags & ~kXAudio2ConsoleOnlyVoiceFlags;
}

uint32_t SanitizeWasapiStreamFlags(uint32_t flags, bool shared_mode) noexcept {
    flags &= ~kWasapiExcludeFromGameDvrCapture;
    if (shared_mode) {
        flags |= kWasapiAutoConvertPcm | kWasapiSrcDefaultQuality;
    }
    return flags;
}

bool EnsureAudioComApartment() {
#if defined(_WIN32)
    // One attempt per process is enough: the MTA is a process-wide state, so
    // the first audio engine to come up decides it and later calls answer
    // the same way.
    static std::atomic<uint8_t> state{0};  // 0 = not tried, 1 = held, 2 = refused
    const uint8_t tried = state.load(std::memory_order_acquire);
    if (tried != 0) {
        return tried == 1;
    }

    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(init)) {
        // S_OK or S_FALSE both leave this apartment held. It is never
        // balanced: the runner keeps the MTA for its lifetime, like the
        // console keeps its audio service.
        uint8_t expected = 0;
        return state.compare_exchange_strong(expected, 1, std::memory_order_release) ||
               state.load(std::memory_order_acquire) == 1;
    }
    if (init == RPC_E_CHANGED_MODE) {
        // This thread already belongs to the STA (the title, a middleware
        // runtime or the host shell initialized COM first). The process MTA
        // still has to exist for the audio engine's own threads, so keep one
        // alive with the async path instead.
        using IncrementFn = int32_t(WINAPI*)(void**);
        const HMODULE ole32 = GetModuleHandleW(L"ole32.dll");
        const HMODULE combase = GetModuleHandleW(L"combase.dll");
        const auto increment =
            reinterpret_cast<IncrementFn>(reinterpret_cast<void*>(
                GetProcAddress(ole32 ? ole32 : combase, "CoIncrementMTAUsage")));
        void* cookie = nullptr;
        const bool held = increment && increment(&cookie) >= 0;
        uint8_t expected = 0;
        state.compare_exchange_strong(expected, held ? uint8_t{1} : uint8_t{2},
                                      std::memory_order_release);
        return held;
    }
    state.store(2, std::memory_order_release);
    return false;
#else
    return true;  // No COM to hold on this platform; the answer is vacuous.
#endif
}

}  // namespace blackwall::audio
