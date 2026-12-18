// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #526: a virtual-only address cushion reserved below 4 GiB before the
// host D3D12 device is created. The host driver's shader compiler library can
// take much of the low range before the title's own 32-bit pool allocations
// run; the cushion holds 512 MiB below 4 GiB (MEM_RESERVE and PAGE_NOACCESS,
// no commit charge) and gives it back when a guest 32-bit allocation finds no
// free run there. One line is logged on reserve and one on the first no-room
// path of the process. The process cushion state lives in one page every
// module of the process maps (a named mapping keyed by the process id),
// because the shim DLL reserves it and the runner module releases it.
//
// Behind BLACKWALL_LOW4G_CUSHION, on by default. Only the exact spellings
// "0", "off", "false", "OFF" and "FALSE" turn it off; absent, empty or other
// values keep it on.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace blackwall::runtime {

inline constexpr std::string_view kLow4gCushionEnvVar = "BLACKWALL_LOW4G_CUSHION";
inline constexpr uint64_t kLow4gCushionDefaultBytes = 512ull * 1024ull * 1024ull;
inline constexpr uint64_t kLow4gCushionLimitBytes = 0x100000000ull;

bool Low4gCushionSwitchIsOn(const char* value);
bool Low4gCushionEnabled();

// One cushion over an injected reservation backend, so the reserve, the release
// under pressure and the no-room log line are proven without host layout.
// Ownership of the raw base is exclusive: the instance is not copyable or
// movable.
class Low4gCushion {
 public:
    using ReserveFn = std::function<void*(uint64_t bytes)>;
    using ReleaseFn = std::function<bool(void* base)>;
    using LogFn = std::function<void(const std::string& line)>;

    Low4gCushion(uint64_t bytes, ReserveFn reserve, ReleaseFn release, LogFn log);
    Low4gCushion(const Low4gCushion&) = delete;
    Low4gCushion& operator=(const Low4gCushion&) = delete;
    Low4gCushion(Low4gCushion&&) = delete;
    Low4gCushion& operator=(Low4gCushion&&) = delete;

    // Reserves once (a held or already-attempted cushion is left alone) and
    // logs one line. An answer not wholly below 4 GiB is released and refused.
    bool Reserve();

    // Logs one no-room line on the first call, releases the cushion when held
    // and the backend reports the free succeeded. True when a cushion was
    // released, so the caller retries the placement.
    bool ReleaseForNoRoom(uint64_t request_bytes);

    bool held() const noexcept { return base_ != nullptr; }
    bool attempted() const noexcept { return attempted_; }
    void* base() const noexcept { return base_; }
    uint64_t bytes() const noexcept { return bytes_; }
    uint64_t reserve_log_lines() const noexcept { return reserve_log_lines_; }
    uint64_t no_room_log_lines() const noexcept { return no_room_log_lines_; }

 private:
    uint64_t bytes_;
    ReserveFn reserve_;
    ReleaseFn release_;
    LogFn log_;
    void* base_ = nullptr;
    bool attempted_ = false;
    bool no_room_logged_ = false;
    uint64_t reserve_log_lines_ = 0;
    uint64_t no_room_log_lines_ = 0;
};

// Process cushion: reserve before the host D3D12 device is created, release
// from the guest VirtualAlloc hook when a 32-bit request finds no free run.
// Every module in the process sees the same state.
bool EnsureLow4gCushionBeforeDevice();
bool ReleaseLow4gCushionOnNoRoom(uint64_t request_bytes);
void* ProcessLow4gCushionBase();

// Issue #646: release the process cushion from the console reservation table's
// release path. The shared state is cleared under the same lock, so the
// cushion is not reserved again, and no no-room line is written. Idempotent:
// true only when a held cushion was released.
bool ReleaseProcessLow4gCushion();

}  // namespace blackwall::runtime
