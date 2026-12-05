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
//
// Ported from `mandy-main`'s `leonida-hle/src/modules/{files,net,rpcrt4,
// xsystem}.rs`.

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

}  // namespace blackwall::hle
