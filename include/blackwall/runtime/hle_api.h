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
// separate DLL with its own copy of the library. `reserved_cores` is the
// BLACKWALL_RESERVED_CORES setting: host physical cores kept for the runner's
// render and system threads and excluded from every guest-visible mask.
void SetThreadPlacementEnabled(bool enabled, const std::string& core_selection,
                               const std::string& reserved_cores = {});
bool ThreadPlacementEnabled();

// Test entry points for the guest-visible CPU topology hooks: the same bodies
// a guest kernel32 IAT slot binds to. `SetGuestCpuTopologyForTest` replaces the
// process-wide setting the hooks read (enabled false leaves them passing through
// to the host's own calls). Pointers stay void here: this header is read by
// translation units that never see windows.h, and the callers pass the real
// Win32 structs. The relationship argument is a LOGICAL_PROCESSOR_RELATIONSHIP
// value (int32_t so the header stays windows-free).
void SetGuestCpuTopologyForTest(uint32_t physical_cores, uint32_t threads_per_core, bool enabled);
void TestGetSystemInfo(void* system_info);
void TestGetNativeSystemInfo(void* system_info);
uint8_t TestGetLogicalProcessorInformation(void* buffer, uint32_t* returned_length);
uint8_t TestGetLogicalProcessorInformationEx(int32_t relationship, void* buffer,
                                             uint32_t* returned_length);
uint32_t TestGetActiveProcessorCount(uint32_t group);
uint32_t TestGetMaximumProcessorCount(uint32_t group);
uint32_t TestGetActiveProcessorGroupCount();
uint32_t TestGetMaximumProcessorGroupCount();
uint8_t TestGetProcessAffinityMask(uint64_t* process_mask, uint64_t* system_mask);
uint32_t TestGetCurrentProcessorNumber();
uint8_t TestGetCurrentProcessorNumberEx(void* processor_number);
// Issue #1014: the affinity hook body, so a test can call it for a target
// thread handle from another thread. Returns the previous console mask.
uint64_t TestSetThreadAffinityMask(void* thread_handle, uint64_t console_mask);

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
