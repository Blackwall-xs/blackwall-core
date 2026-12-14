// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The guest API emulation (HLE): the host functions a console title expects
// but a PC does not have.
//
//  * the virtual drives over the title's folders (`X:\..` is the folder the
//    letter was mounted at), so a title that builds paths on a drive of its
//    own finds its files;
//  * an offline network: the title reaches loopback only, and the name
//    lookups it asks for beyond that are refused as a console without a
//    network answers them;
//  * the console's identity in the registry (`ConsoleMode` under the OEM
//    key), so code linked into the title reads the device type it expects;
//  * the GUID calls of `rpcrt4.dll`, with version-four identifiers that
//    carry no MAC address of this machine.

#include <cstdint>
#include <string>

namespace blackwall::hle {

// The replacement for an import of `dll_lower` named `symbol`, or of the
// ordinal `ordinal` when `by_ordinal`; null when the host's own function is
// the right one.
void* LookupOverride(
    const std::string& dll_lower,
    const std::string& symbol,
    bool by_ordinal,
    uint16_t ordinal);

// The console the emulation presents: the Series X (true) or the Series S
// (false).  The device type in the registry follows it.
void SetSeriesX(bool series_x);
bool IsSeriesX();

// The drive letters the title's folders are mounted at, and the folders
// behind them.  A letter the host uses itself is not taken.
bool MountDrive(char letter, const std::wstring& root);
void MountDriveAt(char letter, const std::wstring& root);
void UnmountAll();

// The host path of a title path on a mounted drive, and the title path
// unchanged when it is on none.
std::wstring TranslatePath(const wchar_t* path);

// The console affinity remap: whether a console mask is re-planned onto the
// host's performance cores, and which processors the remap may use (the
// BLACKWALL_CORES setting: empty = automatic, "off" = no placement, a number =
// that many processors, a list such as "0-7,16-23" = exactly those). The runner
// arms it before the title boots; a title running out of process gets it
// through BLACKWALL_THREAD_PLACEMENT and BLACKWALL_CORES, because the shim is a
// separate DLL with its own copy of the library.
void SetThreadPlacementEnabled(bool enabled, const std::string& core_selection);
bool ThreadPlacementEnabled();

// The sync-object trace hooks' pass-through, for the tests: each calls the
// same body the guest IAT slot binds to, with the trace's own gate left as the
// environment set it (off in a test run, so nothing logs). The handles stay
// void here: this header is read by translation units that never see a
// windows.h, and the shapes are what the tests hold against them.
void* TestCreateThread(void* attributes, size_t stack, void* start, void* parameter,
                       uint32_t flags, uint32_t* id_out);
void* TestCreateSemaphoreW(void* attributes, int32_t initial, int32_t maximum,
                           const wchar_t* name);
int32_t TestSetEvent(void* event);
int32_t TestResetEvent(void* event);
int32_t TestReleaseSemaphore(void* semaphore, int32_t count, int32_t* previous);

}  // namespace blackwall::hle
