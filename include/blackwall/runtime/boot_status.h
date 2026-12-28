// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

// Issue #1237: the pre-first-frame bring-up status. A title that creates its
// engine window before the first present leaves an empty white surface and no
// way to tell a slow bring-up from a stall, so a low-rate timer writes the
// current boot stage and the live pipeline and COM cache-record counters into
// the title and a window subclass paints a solid black surface with the
// animated Blackwall iceberg mark and the status line. Once a frame is
// presented the subclass and timers are removed and the base title is
// restored, so steady state rendering pays nothing.

namespace blackwall::runtime {

enum class BootStatusPhase : uint32_t {
    Boot = 0,
    Inspect,
    Prepare,
    Map,
    Guest,
    Spawn,
    Wait,
    FirstFrame,
};

// The lowercase stage name shown in the status title.
const char* BootStatusPhaseName(BootStatusPhase phase) noexcept;

// Maps a boot report stage name ("inspect", "prepare", "map", "guest", "spawn",
// "wait") to its phase. An unknown name maps to Boot.
BootStatusPhase BootStatusPhaseFromName(const char* name) noexcept;

// The process-wide phase the boot progress status shows. The runner sets it as
// its boot stages start, so the window timer reads one atomic.
void SetBootStatusPhase(BootStatusPhase phase) noexcept;
BootStatusPhase CurrentBootStatusPhase() noexcept;

// The window title every status title starts with.
inline constexpr const char* kBootStatusBaseTitle = "Blackwall - Xbox Series X|S";

struct BootStatusSnapshot {
    BootStatusPhase phase = BootStatusPhase::Boot;
    bool first_frame_presented = false;
    uint64_t pipelines_created = 0;
    uint64_t pipelines_refused = 0;
    uint64_t com_created = 0;
    uint64_t com_reused = 0;
    uint64_t com_swept = 0;
    uint64_t com_ceiling_refused = 0;
    uint64_t com_resident = 0;
    int32_t removal_reason = 0;
};

// The switch BLACKWALL_BOOT_STATUS, on by default: exact "0" turns the status
// off, any other value or unset leaves it on.
bool BootStatusEnabled();

// One status line without the base title, for example
// "guest | pipeline created/refused 12/1 | com reuse/sweep 3/0". A non-zero
// removal reason appends " | removed 0x887A0005". Empty after the first frame.
std::string FormatBootStatusLine(const BootStatusSnapshot& snapshot);

// The full title: kBootStatusBaseTitle when a frame has been presented, else
// the base title, " - " and the status line.
std::string FormatBootStatusTitle(const BootStatusSnapshot& snapshot);

// Attaches a low-rate timer to a window the guest created, so the title shows
// the status until the first frame presents. The timer removes itself and
// restores the base title then. A no-op off Windows, on a null handle and when
// the switch is off.
void AttachBootStatusToWindow(void* native_window);

// Issue #1245: the direct paint path for a host-owned window whose own window
// procedure paints the boot status instead of a subclass. True while the
// switch is on and no frame has been presented. Always false off Windows.
bool BootStatusSurfaceActive();

// Paints the black status surface, the centered animated Blackwall logo and
// the current status line into a client device context (an HDC on Windows) of
// the given size. Returns false and paints nothing off Windows, when the
// switch is off, when a frame has been presented or for an invalid size.
bool PaintBootStatusSurface(void* native_dc, int width, int height);

// The live title (base title plus status line) while the surface is active, or
// the base title once a frame has been presented or the switch is off.
std::string CurrentBootStatusTitle();

}  // namespace blackwall::runtime
