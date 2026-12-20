// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace blackwall {
namespace vfs {

// Issue #621: the letter real Xbox Series X|S titles reference as their
// package root (`G:/`). The runner keeps it as the default preference.
inline constexpr char kDefaultPackageDriveLetter = 'G';

// Why a package drive mapping attempt ended the way it did.
enum class PackageDriveStatus : uint8_t {
    Mapped,                  // the letter maps to the package folder
    AlreadyMapped,           // this process already holds a package drive mapping
    InvalidLetter,           // the letter is outside A..Z
    InvalidTarget,           // the target is empty or longer than MAX_PATH
    LetterBusyForeign,       // another volume already uses the letter
    LetterBusyOwnMapping,    // another live Blackwall process holds the letter
    LetterBusyStaleMapping,  // a leftover Blackwall mapping could not be removed
    MapFailed,               // the host refused the mapping
};

// Named spelling of one status, used in the printed lines and by tests.
const char* PackageDriveStatusName(PackageDriveStatus status) noexcept;

// Short explanation printed beside the status name.
const char* PackageDriveStatusDetail(PackageDriveStatus status) noexcept;

// One result of an attempt to map a package drive letter.
struct PackageDriveMapResult {
    PackageDriveStatus status = PackageDriveStatus::InvalidTarget;
    char letter = 0;

    bool ok() const noexcept { return status == PackageDriveStatus::Mapped; }
};

// The host facts a mapping decision is made from. Kept as plain values so the
// classification is a pure function a test can exercise without a host drive.
struct PackageDriveHostSnapshot {
    uint32_t logical_drives = 0;      // GetLogicalDrives() bitmask
    uint32_t own_mapped_letters = 0;  // letters this process already maps
    bool marker_present = false;      // a Blackwall marker file names the letter
    bool marker_owner_alive = false;  // the marker's process is still running
    bool marker_owner_self = false;   // the marker names this process
};

// Pure classification of a mapping attempt from the host facts. Returns Mapped
// when the letter is free and the attempt may proceed.
PackageDriveStatus ClassifyPackageDriveAttempt(char letter,
                                               const PackageDriveHostSnapshot& snapshot) noexcept;

// The letter picker: returns `preferred` when its bit is clear in
// `unavailable_mask`, else the first free letter above it, wrapping past Z to
// A. Bit (c - 'A') is set for every letter already present on the host or
// already held by this process. Returns 0 when no letter is free. A preferred
// letter outside A..Z is read as kDefaultPackageDriveLetter.
char PickPackageDriveLetter(char preferred, uint32_t unavailable_mask) noexcept;

// Accepts "G", "g" or "G:" and returns 'G'. Returns 0 for anything else.
char ParsePackageDriveLetter(std::string_view text) noexcept;

// The package content root a mount answers for the running package, made from
// the two values a boot publishes: BLACKWALL_PACKAGE_DRIVE (the mapped drive
// letter) and BLACKWALL_PACKAGE_ROOT (the absolute package folder). A mapped
// drive wins and answers its drive root, for example "G:\"; without a mapped
// drive the published package root is the answer with any trailing separator
// trimmed (a drive root such as "C:\" is kept); with neither published the
// result is empty.
std::string ResolvePackageContentRoot(std::string_view published_drive,
                                      std::string_view package_root);

// One named line for a mapping result, for example
// "[Blackwall][vfs] package drive G: mapped to <target> status=mapped" or
// "[Blackwall][vfs] package drive G: not mapped status=letter-busy-foreign-volume (another volume already uses the letter)".
std::string FormatPackageDriveOutcomeLine(const PackageDriveMapResult& result,
                                          const std::string& target);

// One named line for a collision that is resolved by picking another letter.
// `chosen` 0 means no free letter remained.
std::string FormatPackageDriveCollisionLine(char requested, PackageDriveStatus requested_status,
                                            char chosen);

// One named line for a run that refuses to boot on a letter it cannot map.
std::string FormatPackageDriveRefusalLine(char requested, PackageDriveStatus status);

// Maps `letter`: to `target` and says why when it cannot.
PackageDriveMapResult TryMapPackageDrive(char letter, const std::string& target);

// Compatibility wrapper: true only when TryMapPackageDrive reported Mapped.
bool MapPackageDrive(char letter, const std::string& target);

// What the selection did with the preferred letter and the letter it mapped.
struct PackageDriveSelection {
    char requested = 0;
    char chosen = 0;
    PackageDriveStatus requested_status = PackageDriveStatus::InvalidLetter;
    PackageDriveStatus chosen_status = PackageDriveStatus::InvalidLetter;
    bool collision = false;  // the preferred letter could not be mapped
    bool mapped = false;     // `chosen` is mapped to the package folder
};

// Maps `preferred` to `target`; when the preferred letter cannot be mapped and
// `require_preferred` is false, picks the first usable letter above it (never a
// letter already present on the host or already mapped, except that a stale
// Blackwall mapping is reclaimed and reused) and maps that. When
// `require_preferred` is true, a preferred letter that cannot be mapped is
// reported unmapped so the caller can refuse to boot.
PackageDriveSelection MapPackageDriveWithFallback(char preferred, const std::string& target,
                                                  bool require_preferred);

// Bitmask of the letters that are already taken on this host: every drive
// GetLogicalDrives() reports plus the letter this process maps, if any.
uint32_t PackageDriveLettersInUse() noexcept;

// Removes the mapping made by MapPackageDrive. Safe to call more than once.
void UnmapPackageDrive();

// Removes a mapping recorded by a Blackwall process that no longer exists.
// Returns true if a stale mapping was removed.
bool RecoverStaleDrive(char letter);

}  // namespace vfs
}  // namespace blackwall
