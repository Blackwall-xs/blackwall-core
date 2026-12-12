// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

// Host audio guardrails for a title's sound path (`xaudio2_9` and WASAPI).
//
// A console title builds its audio engine against the console's XAudio2 and
// the console's WASAPI surface, and both carry flags the desktop host
// refuses outright or treats as an error: voice creation flags only the
// console defines, and stream flags only the console's audio session knows.
// Guarding them in one place keeps the host calls honest: the guest's flags
// are sanitized before they reach the host API, so a title's audio comes up
// instead of failing on a bit the desktop never defined.
//
// Two of the WASAPI bits are added rather than removed: a shared-mode
// stream whose format the device does not mix natively is refused on the
// desktop unless the caller lets the source converter resample it. The
// console converts for the title; the closest desktop equivalent is the
// automatic converter at its default quality.

namespace blackwall::audio {

// Console-only XAudio2 voice creation flags the desktop XAudio2 2.9 refuses
// with E_INVALIDARG: 0x0400, 0x0800 and 0x4000. Everything the desktop
// defines passes through unchanged.
constexpr uint32_t kXAudio2ConsoleOnlyVoiceFlags = 0x00000400u | 0x00000800u | 0x00004000u;

// `AUDCLNT_STREAMFLAGS_EXCLUDE_FROM_GAME_DVR_CAPTURE`: a console session
// flag with no desktop meaning, refused by `IAudioClient::Initialize`.
constexpr uint32_t kWasapiExcludeFromGameDvrCapture = 0x01000000u;

// `AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM` and
// `AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY`: the desktop source converter
// and its default quality, required in shared mode when the stream format
// is not one the device mixes natively.
constexpr uint32_t kWasapiAutoConvertPcm = 0x80000000u;
constexpr uint32_t kWasapiSrcDefaultQuality = 0x08000000u;

// The XAudio2 voice flags the host accepts: the console-only bits removed.
uint32_t SanitizeXAudio2VoiceFlags(uint32_t flags) noexcept;

// The WASAPI stream flags the host accepts for one `IAudioClient::Initialize`
// call: the Game DVR exclusion bit removed, and in shared mode the automatic
// converter and its default quality added so a console stream format mixes.
// Exclusive mode keeps the caller's bits: there the host hands the format to
// the device directly, and adding converter flags it does not use is noise.
uint32_t SanitizeWasapiStreamFlags(uint32_t flags, bool shared_mode) noexcept;

// Puts the calling process in the multithreaded COM apartment before the
// host audio engine opens its device, which it does through COM. A console
// title never initializes COM itself. Returns true when the process is in
// the MTA afterwards: `CoInitializeEx(COINIT_MULTITHREADED)` succeeded (or
// was already true), or the thread was in the STA and the process MTA was
// kept alive with `CoIncrementMTAUsage` instead. The MTA reference is held
// for the life of the process.
bool EnsureAudioComApartment();

}  // namespace blackwall::audio
