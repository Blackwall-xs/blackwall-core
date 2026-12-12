// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Host audio guardrails (F72, issue #218).
//
// What has to hold:
//   * console-only XAudio2 voice creation flags (0x0400, 0x0800, 0x4000)
//     are stripped and everything the desktop defines passes through;
//   * the WASAPI Game DVR exclusion bit (0x01000000) is stripped, and a
//     shared-mode stream gains the automatic source converter and its
//     default quality, while exclusive mode keeps the caller's bits;
//   * the audio COM apartment is held: the process is in the MTA (or an MTA
//     reference is kept alive) after the guardrail runs, and the answer is
//     stable across calls.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>

#include <cstdio>
#include <cstdint>

#include "blackwall/audio/audio_guardrails.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "[f72-audio] FAILED: %s at %s:%d\n",        \
                         #cond, __FILE__, __LINE__);                         \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

}  // namespace

int main() {
    using namespace blackwall::audio;

    // 1. XAudio2 voice flags: the console-only bits go, the desktop bits stay.
    constexpr uint32_t kDesktopBits = 0x00000001u | 0x00000020u | 0x00000200u;
    const uint32_t dirty = kDesktopBits | kXAudio2ConsoleOnlyVoiceFlags;
    const uint32_t clean = SanitizeXAudio2VoiceFlags(dirty);
    CHECK((clean & kXAudio2ConsoleOnlyVoiceFlags) == 0);
    CHECK((clean & kDesktopBits) == kDesktopBits);
    CHECK(SanitizeXAudio2VoiceFlags(0) == 0);
    CHECK(SanitizeXAudio2VoiceFlags(0xFFFFFFFFu) ==
          (0xFFFFFFFFu & ~kXAudio2ConsoleOnlyVoiceFlags));
    // A call with nothing console-only in it is the identity.
    CHECK(SanitizeXAudio2VoiceFlags(kDesktopBits) == kDesktopBits);

    // 2. WASAPI stream flags, shared mode: the Game DVR exclusion bit is
    // stripped and the source converter is required in.
    constexpr uint32_t kDesktopStreamBits = 0x00000001u | 0x00000020u | 0x00200000u;
    const uint32_t dirty_stream = kDesktopStreamBits | kWasapiExcludeFromGameDvrCapture;
    const uint32_t shared = SanitizeWasapiStreamFlags(dirty_stream, true);
    CHECK((shared & kWasapiExcludeFromGameDvrCapture) == 0);
    CHECK((shared & kDesktopStreamBits) == kDesktopStreamBits);
    CHECK((shared & kWasapiAutoConvertPcm) == kWasapiAutoConvertPcm);
    CHECK((shared & kWasapiSrcDefaultQuality) == kWasapiSrcDefaultQuality);

    // Exclusive mode: the exclusion bit still goes, but no converter flags a
    // device handed the format directly does not use.
    const uint32_t exclusive = SanitizeWasapiStreamFlags(dirty_stream, false);
    CHECK((exclusive & kWasapiExcludeFromGameDvrCapture) == 0);
    CHECK((exclusive & kDesktopStreamBits) == kDesktopStreamBits);
    CHECK((exclusive & kWasapiAutoConvertPcm) == 0);
    CHECK((exclusive & kWasapiSrcDefaultQuality) == 0);

    // A shared-mode call that already carries the converter bits is a
    // fixed point.
    const uint32_t already =
        kWasapiAutoConvertPcm | kWasapiSrcDefaultQuality;
    CHECK(SanitizeWasapiStreamFlags(already, true) == already);

    // 3. The COM apartment: the process is in the MTA afterwards, and the
    // answer is stable.
    CHECK(EnsureAudioComApartment());
    CHECK(EnsureAudioComApartment());

    HRESULT apex = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // COINIT_APARTMENTTHREADED on a thread already in the MTA answers
    // RPC_E_CHANGED_MODE and leaves the apartment as it was: either way the
    // process MTA is held, which is what the audio engine needs.
    if (SUCCEEDED(apex)) {
        // First call on this thread: it joined the MTA-less process as STA.
        // The guardrail's process MTA must still be held (it used
        // CoIncrementMTAUsage for exactly this case).
        CoUninitialize();
    }
    CHECK(EnsureAudioComApartment());

    if (g_failures != 0) {
        std::fprintf(stderr, "[f72-audio] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[f72-audio] all checks passed\n");
    return 0;
}
