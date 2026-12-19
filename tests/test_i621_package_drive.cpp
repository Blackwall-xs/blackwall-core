// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #621: the package drive letter collision. Covers the reason
// classification (mapped, a foreign volume on the letter, another live
// Blackwall mapping, a stale Blackwall mapping, an invalid letter or target),
// the letter picker, the named lines, the --require-drive refusal and its exit
// code, and a synthetic boot on a host whose preferred letter is occupied.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <share.h>
#include <sys/stat.h>
#include <windows.h>
#endif

#include "blackwall/core/config.h"
#include "blackwall/runtime/emulator.h"
#include "blackwall/runtime/title_profile.h"
#include "blackwall/runtime/virtual_drive.h"

namespace {

using blackwall::vfs::PackageDriveHostSnapshot;
using blackwall::vfs::PackageDriveMapResult;
using blackwall::vfs::PackageDriveSelection;
using blackwall::vfs::PackageDriveStatus;

uint32_t Bit(char letter) { return 1u << (letter - 'A'); }

void TestClassification() {
    // A free letter may be mapped.
    SX_REQUIRE(blackwall::vfs::ClassifyPackageDriveAttempt('G', PackageDriveHostSnapshot{}) ==
               PackageDriveStatus::Mapped);

    // A letter another volume uses, with no Blackwall marker.
    PackageDriveHostSnapshot foreign;
    foreign.logical_drives = Bit('G');
    SX_REQUIRE(blackwall::vfs::ClassifyPackageDriveAttempt('G', foreign) ==
               PackageDriveStatus::LetterBusyForeign);

    // A letter another live Blackwall process holds.
    PackageDriveHostSnapshot own;
    own.logical_drives = Bit('G');
    own.marker_present = true;
    own.marker_owner_alive = true;
    SX_REQUIRE(blackwall::vfs::ClassifyPackageDriveAttempt('G', own) ==
               PackageDriveStatus::LetterBusyOwnMapping);

    // A letter a dead Blackwall process left mapped and recovery could not clear.
    PackageDriveHostSnapshot stale;
    stale.logical_drives = Bit('G');
    stale.marker_present = true;
    SX_REQUIRE(blackwall::vfs::ClassifyPackageDriveAttempt('G', stale) ==
               PackageDriveStatus::LetterBusyStaleMapping);

    // This process already holds the letter or already mapped.
    PackageDriveHostSnapshot self_marker;
    self_marker.marker_present = true;
    self_marker.marker_owner_self = true;
    self_marker.marker_owner_alive = true;
    SX_REQUIRE(blackwall::vfs::ClassifyPackageDriveAttempt('G', self_marker) ==
               PackageDriveStatus::AlreadyMapped);
    PackageDriveHostSnapshot own_mask;
    own_mask.own_mapped_letters = Bit('G');
    SX_REQUIRE(blackwall::vfs::ClassifyPackageDriveAttempt('G', own_mask) ==
               PackageDriveStatus::AlreadyMapped);

    // A letter outside A..Z is its own reason.
    SX_REQUIRE(blackwall::vfs::ClassifyPackageDriveAttempt('@', PackageDriveHostSnapshot{}) ==
               PackageDriveStatus::InvalidLetter);
    SX_REQUIRE(blackwall::vfs::ClassifyPackageDriveAttempt('Z' + 1, PackageDriveHostSnapshot{}) ==
               PackageDriveStatus::InvalidLetter);

    // Every status has a distinct named spelling.
    SX_REQUIRE(std::string(blackwall::vfs::PackageDriveStatusName(PackageDriveStatus::Mapped)) ==
               "mapped");
    SX_REQUIRE(std::string(
                   blackwall::vfs::PackageDriveStatusName(PackageDriveStatus::LetterBusyForeign)) ==
               "letter-busy-foreign-volume");
    SX_REQUIRE(std::string(blackwall::vfs::PackageDriveStatusName(
                   PackageDriveStatus::LetterBusyOwnMapping)) == "letter-busy-own-mapping");
    SX_REQUIRE(std::string(blackwall::vfs::PackageDriveStatusName(
                   PackageDriveStatus::LetterBusyStaleMapping)) == "letter-busy-stale-mapping");
    SX_REQUIRE(std::string(blackwall::vfs::PackageDriveStatusName(
                   PackageDriveStatus::InvalidTarget)) == "target-invalid");
    SX_REQUIRE(std::string(blackwall::vfs::PackageDriveStatusName(
                   PackageDriveStatus::InvalidLetter)) == "invalid-letter");
    SX_REQUIRE(std::string(blackwall::vfs::PackageDriveStatusName(
                   PackageDriveStatus::AlreadyMapped)) == "already-mapped");
    SX_REQUIRE(std::string(blackwall::vfs::PackageDriveStatusName(PackageDriveStatus::MapFailed)) ==
               "map-failed");
}

void TestLetterParser() {
    SX_REQUIRE(blackwall::vfs::ParsePackageDriveLetter("G") == 'G');
    SX_REQUIRE(blackwall::vfs::ParsePackageDriveLetter("g") == 'G');
    SX_REQUIRE(blackwall::vfs::ParsePackageDriveLetter("G:") == 'G');
    SX_REQUIRE(blackwall::vfs::ParsePackageDriveLetter("h:") == 'H');
    SX_REQUIRE(blackwall::vfs::ParsePackageDriveLetter("") == 0);
    SX_REQUIRE(blackwall::vfs::ParsePackageDriveLetter("1") == 0);
    SX_REQUIRE(blackwall::vfs::ParsePackageDriveLetter("GG") == 0);
    SX_REQUIRE(blackwall::vfs::ParsePackageDriveLetter("G:/") == 0);
    SX_REQUIRE(blackwall::vfs::ParsePackageDriveLetter(" G") == 0);
}

void TestLetterPicker() {
    // A free preference is kept.
    SX_REQUIRE(blackwall::vfs::PickPackageDriveLetter('G', 0) == 'G');

    // An occupied preference takes the first free letter above it.
    SX_REQUIRE(blackwall::vfs::PickPackageDriveLetter('G', Bit('G')) == 'H');
    SX_REQUIRE(blackwall::vfs::PickPackageDriveLetter('G', Bit('G') | Bit('H')) == 'I');
    SX_REQUIRE(blackwall::vfs::PickPackageDriveLetter('G', Bit('G') | Bit('H') | Bit('I')) == 'J');

    // It wraps past Z to A when the letters above are all taken.
    SX_REQUIRE(blackwall::vfs::PickPackageDriveLetter('Y', Bit('Y') | Bit('Z')) == 'A');
    SX_REQUIRE(blackwall::vfs::PickPackageDriveLetter('Y', Bit('Y') | Bit('Z') | Bit('A')) == 'B');

    // It never returns an already mapped letter: its bit is in the mask.
    const uint32_t mapped_mask = Bit('G') | Bit('H') | Bit('I');
    const char picked = blackwall::vfs::PickPackageDriveLetter('G', mapped_mask);
    SX_REQUIRE(picked == 'J');
    SX_REQUIRE((mapped_mask & Bit(picked)) == 0);

    // No letter free at all.
    const uint32_t all = (1u << 26) - 1u;
    SX_REQUIRE(blackwall::vfs::PickPackageDriveLetter('G', all) == 0);

    // A preference outside A..Z falls back to the default letter.
    SX_REQUIRE(blackwall::vfs::PickPackageDriveLetter(0, 0) == 'G');
    SX_REQUIRE(blackwall::vfs::PickPackageDriveLetter('@', 0) == 'G');
}

void TestNamedLines() {
    const PackageDriveMapResult foreign{PackageDriveStatus::LetterBusyForeign, 'G'};
    const std::string foreign_line =
        blackwall::vfs::FormatPackageDriveOutcomeLine(foreign, "C:/package");
    SX_REQUIRE(foreign_line ==
               "[Blackwall][vfs] package drive G: not mapped "
               "status=letter-busy-foreign-volume (another volume already uses the letter)");

    const PackageDriveMapResult mapped{PackageDriveStatus::Mapped, 'H'};
    SX_REQUIRE(blackwall::vfs::FormatPackageDriveOutcomeLine(mapped, "C:/package") ==
               "[Blackwall][vfs] package drive H: mapped to C:/package status=mapped");

    SX_REQUIRE(blackwall::vfs::FormatPackageDriveCollisionLine(
                   'G', PackageDriveStatus::LetterBusyForeign, 'H') ==
               "[Blackwall][vfs] package drive G: collision "
               "status=letter-busy-foreign-volume (another volume already uses the letter); "
               "using H:");
    SX_REQUIRE(blackwall::vfs::FormatPackageDriveCollisionLine(
                   'G', PackageDriveStatus::LetterBusyStaleMapping, 0) ==
               "[Blackwall][vfs] package drive G: collision "
               "status=letter-busy-stale-mapping (a leftover Blackwall mapping could not be "
               "removed); no free letter remains");

    SX_REQUIRE(blackwall::vfs::FormatPackageDriveRefusalLine(
                   'G', PackageDriveStatus::LetterBusyOwnMapping) ==
               "[Blackwall][vfs] package drive G: refused "
               "status=letter-busy-own-mapping (another live Blackwall process holds the "
               "letter)");
}

void TestProfileKeys() {
    const std::string path =
        (std::filesystem::temp_directory_path() / "blackwall_i621_profile.json").string();
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        SX_REQUIRE(file.is_open());
        file << R"({"package_drive": "k:", "require_drive": true})";
    }
    blackwall::TitleProfile profile;
    SX_REQUIRE(blackwall::LoadTitleProfile(path, profile).ok());
    SX_REQUIRE(profile.package_drive.has_value() && *profile.package_drive == 'K');
    SX_REQUIRE(profile.require_drive.has_value() && *profile.require_drive);
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << R"({"package_drive": "1"})";
    }
    blackwall::TitleProfile bad;
    SX_REQUIRE(!blackwall::LoadTitleProfile(path, bad).ok());
    std::remove(path.c_str());
}

#if defined(_WIN32)

const char* kPackageDriveEnv = "BLACKWALL_PACKAGE_DRIVE";

void ClearDriveEnvironment() {
    SetEnvironmentVariableA(kPackageDriveEnv, nullptr);
    _putenv_s(kPackageDriveEnv, "");
}

void SetDriveEnvironment(const std::string& value) {
    SetEnvironmentVariableA(kPackageDriveEnv, value.c_str());
    _putenv_s(kPackageDriveEnv, value.c_str());
}

std::string GetEnvironment(const char* name) {
    char buffer[64] = {};
    const unsigned long size = GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return size == 0 || size >= sizeof(buffer) ? std::string() : std::string(buffer);
}

std::string TrimTrailingSeparator(std::string path) {
    while (path.size() > 3 && (path.back() == '/' || path.back() == '\\')) {
        path.pop_back();
    }
    return path;
}

std::string TempMarkerPath(char letter) {
    char temp[MAX_PATH + 1] = {};
    const DWORD len = GetTempPathA(MAX_PATH, temp);
    SX_REQUIRE(len > 0 && len <= MAX_PATH);
    return std::string(temp) + "blackwall_drive_" + std::string(1, letter) + ".txt";
}

// Occupies `letter` with a volume that is not a Blackwall mapping. Returns the
// device name so the caller can release it.
std::string OccupyForeignLetter(char letter, const std::string& target) {
    std::remove(TempMarkerPath(letter).c_str());
    const std::string device = std::string(1, letter) + ":";
    SX_REQUIRE(DefineDosDeviceA(0, device.c_str(), target.c_str()) != 0);
    SX_REQUIRE((static_cast<uint32_t>(GetLogicalDrives()) & Bit(letter)) != 0);
    return device;
}

void ReleaseLetter(const std::string& device, const std::string& target) {
    (void)DefineDosDeviceA(DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE, device.c_str(),
                           target.c_str());
}

// A free letter that is not `exclude` and whose successor is free too, so the
// picker has somewhere to go.
char PickFreeTestLetter(char exclude) {
    const uint32_t drives = static_cast<uint32_t>(GetLogicalDrives());
    for (char letter = 'Y'; letter >= 'H'; --letter) {
        if (letter == exclude) continue;
        if ((drives & Bit(letter)) != 0) continue;
        if (letter + 1 > 'Z') continue;
        if ((drives & Bit(static_cast<char>(letter + 1))) != 0) continue;
        return letter;
    }
    return 0;
}

class StdoutCapture {
public:
    explicit StdoutCapture(const std::filesystem::path& path) : path_(path) {
        std::fflush(stdout);
        saved_fd_ = _dup(_fileno(stdout));
        const std::string name = path_.string();
        SX_REQUIRE(_sopen_s(&file_fd_, name.c_str(),
                            _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _SH_DENYNO,
                            _S_IREAD | _S_IWRITE) == 0);
        SX_REQUIRE(saved_fd_ >= 0 && file_fd_ >= 0);
        SX_REQUIRE(_dup2(file_fd_, _fileno(stdout)) == 0);
    }
    std::string Stop() {
        std::fflush(stdout);
        SX_REQUIRE(_dup2(saved_fd_, _fileno(stdout)) == 0);
        _close(saved_fd_);
        saved_fd_ = -1;
        _close(file_fd_);
        file_fd_ = -1;
        std::ifstream in(path_, std::ios::binary);
        SX_REQUIRE(in.is_open());
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        std::error_code ec;
        std::filesystem::remove(path_, ec);
        return text;
    }

private:
    std::filesystem::path path_;
    int saved_fd_ = -1;
    int file_fd_ = -1;
};

int RunCommand(const std::string& command, std::string* output) {
    const std::string full = command + " 2>&1";
    std::FILE* pipe = _popen(full.c_str(), "rb");
    if (pipe == nullptr) {
        return -1;
    }
    char buffer[4096];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), pipe)) > 0) {
        output->append(buffer, read);
    }
    return _pclose(pipe);
}

int RunProcess(const std::string& exe, const std::string& args, std::string* output) {
    std::string command = "call \"" + exe + "\"";
    if (!args.empty()) {
        command += " " + args;
    }
    return RunCommand(command, output);
}

std::filesystem::path ProbePackage() {
    return std::filesystem::path(BLACKWALL_BINARY_DIR) / "packages" / "default_boot_probe";
}

void TestLiveSelection() {
    ClearDriveEnvironment();
    const std::string target =
        TrimTrailingSeparator(std::filesystem::temp_directory_path().string());
    const char letter = PickFreeTestLetter('G');
    SX_REQUIRE(letter != 0);

    // A free host letter maps directly.
    const PackageDriveSelection direct =
        blackwall::vfs::MapPackageDriveWithFallback(letter, target, false);
    SX_REQUIRE(direct.mapped);
    SX_REQUIRE(!direct.collision);
    SX_REQUIRE(direct.chosen == letter);
    SX_REQUIRE(direct.requested_status == PackageDriveStatus::Mapped);
    const uint32_t in_use = blackwall::vfs::PackageDriveLettersInUse();
    SX_REQUIRE((in_use & Bit(letter)) != 0);

    // A second mapping in the same process is refused, never remapped.
    const PackageDriveSelection second =
        blackwall::vfs::MapPackageDriveWithFallback('G', target, false);
    SX_REQUIRE(!second.mapped);
    SX_REQUIRE(second.collision);
    SX_REQUIRE(second.requested_status == PackageDriveStatus::AlreadyMapped);
    blackwall::vfs::UnmapPackageDrive();
    SX_REQUIRE((blackwall::vfs::PackageDriveLettersInUse() & Bit(letter)) == 0);

    // With the free letter occupied by a foreign volume, the picker takes the
    // first free letter above it and never the occupied one.
    const char occupied = letter;
    const std::string occupied_device = OccupyForeignLetter(occupied, target);
    PackageDriveSelection fallback =
        blackwall::vfs::MapPackageDriveWithFallback(occupied, target, false);
    SX_REQUIRE(fallback.mapped);
    SX_REQUIRE(fallback.collision);
    SX_REQUIRE(fallback.requested_status == PackageDriveStatus::LetterBusyForeign);
    SX_REQUIRE(fallback.chosen_status == PackageDriveStatus::Mapped);
    SX_REQUIRE(fallback.chosen != occupied);
    SX_REQUIRE(fallback.chosen > occupied);
    SX_REQUIRE((static_cast<uint32_t>(GetLogicalDrives()) & Bit(fallback.chosen)) != 0);
    blackwall::vfs::UnmapPackageDrive();

    // The same occupied letter with the requirement set refuses the mapping.
    PackageDriveSelection refused =
        blackwall::vfs::MapPackageDriveWithFallback(occupied, target, true);
    SX_REQUIRE(!refused.mapped);
    SX_REQUIRE(refused.collision);
    SX_REQUIRE(refused.chosen == 0);
    SX_REQUIRE(refused.requested_status == PackageDriveStatus::LetterBusyForeign);
    ReleaseLetter(occupied_device, target);

    // Invalid inputs have their own reasons.
    SX_REQUIRE(blackwall::vfs::TryMapPackageDrive(occupied, "").status ==
               PackageDriveStatus::InvalidTarget);
    SX_REQUIRE(blackwall::vfs::TryMapPackageDrive('@', target).status ==
               PackageDriveStatus::InvalidLetter);
}

void TestFallbackReclaimsStaleMapping() {
    ClearDriveEnvironment();
    const std::string target =
        TrimTrailingSeparator(std::filesystem::temp_directory_path().string());
    const char preferred = PickFreeTestLetter('G');
    SX_REQUIRE(preferred != 0);
    const char stale = static_cast<char>(preferred + 1);
    SX_REQUIRE((static_cast<uint32_t>(GetLogicalDrives()) & Bit(stale)) == 0);
    const std::string stale_marker = TempMarkerPath(stale);
    std::remove(stale_marker.c_str());

    // Occupy the preferred letter with a foreign volume and leave a stale
    // Blackwall mapping with a dead-owner marker on the next letter, as a
    // killed run does.
    const std::string device = OccupyForeignLetter(preferred, target);
    const std::string stale_device = std::string(1, stale) + ":";
    const bool stale_defined =
        DefineDosDeviceA(0, stale_device.c_str(), target.c_str()) != 0;
    bool marker_written = false;
    if (stale_defined) {
        std::ofstream file(stale_marker, std::ios::binary);
        if (file.good()) {
            file << 0x7FFFFFF0UL << "\n" << target;
            marker_written = file.good();
            file.close();
        }
    }
    PackageDriveSelection selection;
    if (stale_defined && marker_written) {
        selection = blackwall::vfs::MapPackageDriveWithFallback(preferred, target, false);
    }
    const bool stale_mapped = (static_cast<uint32_t>(GetLogicalDrives()) & Bit(stale)) != 0;
    blackwall::vfs::UnmapPackageDrive();
    // Clean up before asserting so a failure leaves no stale letter behind.
    if (stale_mapped) {
        (void)DefineDosDeviceA(DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE,
                               stale_device.c_str(), target.c_str());
    }
    std::remove(stale_marker.c_str());
    ReleaseLetter(device, target);

    SX_REQUIRE(stale_defined);
    SX_REQUIRE(marker_written);
    SX_REQUIRE(selection.mapped);
    SX_REQUIRE(selection.collision);
    SX_REQUIRE(selection.requested == preferred);
    SX_REQUIRE(selection.requested_status == PackageDriveStatus::LetterBusyForeign);
    SX_REQUIRE(selection.chosen == stale);
    SX_REQUIRE(selection.chosen_status == PackageDriveStatus::Mapped);
    SX_REQUIRE((static_cast<uint32_t>(GetLogicalDrives()) & Bit(stale)) == 0);
}

void TestSyntheticBootWithOccupiedPreference() {
    ClearDriveEnvironment();
    const std::filesystem::path package_dir = ProbePackage();
    SX_REQUIRE(std::filesystem::exists(package_dir / "MicrosoftGame.Config"));
    const std::string target =
        TrimTrailingSeparator(std::filesystem::temp_directory_path().string());

    const char preferred = 'G';
    bool occupied_by_test = false;
    std::string device;
    if ((static_cast<uint32_t>(GetLogicalDrives()) & Bit(preferred)) == 0) {
        device = OccupyForeignLetter(preferred, target);
        occupied_by_test = true;
    }

    const std::filesystem::path capture_path =
        std::filesystem::temp_directory_path() / "blackwall_i621_boot_stdout.txt";
    std::string output;
    bool booted = false;
    blackwall::PackageDriveBootRecord record;
    blackwall::Status status;
    {
        StdoutCapture capture(capture_path);
        blackwall::EmulatorConfig config;
        blackwall::Emulator emulator(config);
        status = emulator.BootPackage(package_dir.string());
        booted = status.ok();
        record = emulator.LastBootPackageDrive();
        output = capture.Stop();
    }
    SetCurrentDirectoryA(std::filesystem::path(BLACKWALL_BINARY_DIR).string().c_str());
    if (occupied_by_test) {
        ReleaseLetter(device, target);
    }
    if (!status.ok()) {
        std::fprintf(stderr, "[i621] synthetic boot failed: %s\n", status.message.c_str());
    }
    SX_REQUIRE(booted);

    // The preferred letter was reported with its named reason, the collision
    // named the letter the run chose, and the run booted on that letter.
    SX_REQUIRE(record.collision);
    SX_REQUIRE(record.mapped);
    SX_REQUIRE(record.requested == preferred);
    SX_REQUIRE(record.chosen != 0 && record.chosen != preferred);
    SX_REQUIRE(record.requested_status != PackageDriveStatus::Mapped);
    SX_REQUIRE(record.chosen_status == PackageDriveStatus::Mapped);
    SX_REQUIRE(output.find("[Blackwall][vfs] package drive G: not mapped status=") !=
               std::string::npos);
    SX_REQUIRE(output.find("collision status=") != std::string::npos);
    SX_REQUIRE(output.find("using " + std::string(1, record.chosen) + ":") != std::string::npos);
    SX_REQUIRE(output.find("package drive " + std::string(1, record.chosen) + ": mapped to ") !=
               std::string::npos);
    // The environment the boot published carries the chosen letter (H: when
    // only G: is occupied), not the occupied preference.
    SX_REQUIRE(record.published == record.chosen);
    // The published letter does not leak into the process environment after
    // the boot returns.
    SX_REQUIRE(GetEnvironment(kPackageDriveEnv).empty());
}

void TestRequireDriveRefusalAndExitCode() {
    ClearDriveEnvironment();
    const std::filesystem::path package_dir = ProbePackage();
    const std::string target =
        TrimTrailingSeparator(std::filesystem::temp_directory_path().string());
    const char preferred = 'G';
    bool occupied_by_test = false;
    std::string device;
    if ((static_cast<uint32_t>(GetLogicalDrives()) & Bit(preferred)) == 0) {
        device = OccupyForeignLetter(preferred, target);
        occupied_by_test = true;
    }

    // In-process: --require-drive refuses to boot and names the reason.
    {
        const std::filesystem::path capture_path =
            std::filesystem::temp_directory_path() / "blackwall_i621_refusal_stdout.txt";
        StdoutCapture capture(capture_path);
        blackwall::EmulatorConfig config;
        config.require_package_drive = true;
        blackwall::Emulator emulator(config);
        const blackwall::Status status = emulator.BootPackage(package_dir.string());
        const std::string output = capture.Stop();
        SX_REQUIRE(!status.ok());
        SX_REQUIRE(status.message.find("letter-busy-") != std::string::npos);
        SX_REQUIRE(status.message.find("--require-drive") != std::string::npos);
        SX_REQUIRE(output.find("[Blackwall][vfs] package drive G: refused status=") !=
                   std::string::npos);
        // The refusal happens before the guest image is mapped.
        SX_REQUIRE(output.find("[Blackwall][loader] Mapped") == std::string::npos);
        const blackwall::PackageDriveBootRecord& record = emulator.LastBootPackageDrive();
        SX_REQUIRE(record.collision);
        SX_REQUIRE(!record.mapped);
        SX_REQUIRE(record.chosen == 0);
        SX_REQUIRE(record.requested == preferred);
        SX_REQUIRE(record.requested_status == PackageDriveStatus::LetterBusyForeign ||
                   record.requested_status == PackageDriveStatus::LetterBusyStaleMapping ||
                   record.requested_status == PackageDriveStatus::LetterBusyOwnMapping);
    }

    if (occupied_by_test) {
        ReleaseLetter(device, target);
    }

    // Child process: the built runner exits with code 1 and prints the named
    // refusal. A local DOS device belongs to the process that defined it, so
    // the occupied letter is a substituted drive, which a child sees; it is
    // removed before any assertion runs.
    {
        const std::filesystem::path exe =
            std::filesystem::path(BLACKWALL_BINARY_DIR) / "blackwall.exe";
        SX_REQUIRE(std::filesystem::exists(exe));
        const char letter = PickFreeTestLetter('G');
        SX_REQUIRE(letter != 0);
        const std::string letter_text(1, letter);
        std::string subst_output;
        const int subst_exit =
            RunCommand("subst " + letter_text + ": \"" + target + "\"", &subst_output);
        SX_REQUIRE(subst_exit == 0);
        const std::string args = "boot \"" + package_dir.string() + "\" --package-drive " +
                                 letter_text + " --require-drive --headless";
        std::string output;
        const int exit_code = RunProcess(exe.string(), args, &output);
        std::string remove_output;
        const int remove_exit =
            RunCommand("subst " + letter_text + ": /D", &remove_output);
        if (exit_code != 1) {
            std::fprintf(stderr, "[i621] blackwall boot exit code %d\n%s\n", exit_code,
                         output.c_str());
        }
        SX_REQUIRE(remove_exit == 0);
        SX_REQUIRE(exit_code == 1);
        SX_REQUIRE(output.find("package drive " + letter_text + ": not mapped status=") !=
                   std::string::npos);
        SX_REQUIRE(output.find("package drive " + letter_text + ": refused status=") !=
                   std::string::npos);
        SX_REQUIRE(output.find("--require-drive") != std::string::npos);
    }

    // Child process: a malformed --package-drive letter is a named usage error.
    {
        const std::filesystem::path exe =
            std::filesystem::path(BLACKWALL_BINARY_DIR) / "blackwall.exe";
        std::string output;
        const int exit_code = RunProcess(
            exe.string(), "boot \"" + package_dir.string() + "\" --package-drive 1", &output);
        SX_REQUIRE(exit_code == 1);
        SX_REQUIRE(output.find("--package-drive needs one letter A-Z") != std::string::npos);
    }
}

void TestPreferenceResolution() {
    ClearDriveEnvironment();
    const std::filesystem::path package_dir = ProbePackage();
    const char free_letter = PickFreeTestLetter('G');
    SX_REQUIRE(free_letter != 0);
    const char other_letter = static_cast<char>(free_letter + 1);
    SX_REQUIRE(other_letter <= 'Z');
    SX_REQUIRE((static_cast<uint32_t>(GetLogicalDrives()) & Bit(other_letter)) == 0);

    // The environment switch selects the letter when the CLI does not.
    SetDriveEnvironment(std::string(1, free_letter));
    {
        blackwall::EmulatorConfig config;
        blackwall::Emulator emulator(config);
        const blackwall::Status status = emulator.BootPackage(package_dir.string());
        SX_REQUIRE(status.ok());
        const blackwall::PackageDriveBootRecord& record = emulator.LastBootPackageDrive();
        SX_REQUIRE(record.requested == free_letter);
        SX_REQUIRE(record.chosen == free_letter);
        SX_REQUIRE(record.mapped);
        SX_REQUIRE(!record.collision);
        SX_REQUIRE(record.requested_status == PackageDriveStatus::Mapped);
    }
    SetCurrentDirectoryA(std::filesystem::path(BLACKWALL_BINARY_DIR).string().c_str());
    SX_REQUIRE(GetEnvironment(kPackageDriveEnv) == std::string(1, free_letter));

    // An explicit config letter beats the environment.
    {
        blackwall::EmulatorConfig config;
        config.package_drive = other_letter;
        blackwall::Emulator emulator(config);
        const blackwall::Status status = emulator.BootPackage(package_dir.string());
        SX_REQUIRE(status.ok());
        const blackwall::PackageDriveBootRecord& record = emulator.LastBootPackageDrive();
        SX_REQUIRE(record.requested == other_letter);
        SX_REQUIRE(record.chosen == other_letter);
    }
    SetCurrentDirectoryA(std::filesystem::path(BLACKWALL_BINARY_DIR).string().c_str());

    // A profile value is published to the environment only when the environment
    // is unset, and the profile key takes effect when the environment is silent.
    ClearDriveEnvironment();
    blackwall::TitleProfile profile;
    profile.package_drive = other_letter;
    blackwall::PublishProfileEnvironment(profile);
    SX_REQUIRE(GetEnvironment(kPackageDriveEnv) == std::string(1, other_letter));
    ClearDriveEnvironment();
    SetDriveEnvironment(std::string(1, free_letter));
    blackwall::PublishProfileEnvironment(profile);
    SX_REQUIRE(GetEnvironment(kPackageDriveEnv) == std::string(1, free_letter));
    ClearDriveEnvironment();
}

#endif  // _WIN32

}  // namespace

int main() {
    TestClassification();
    TestLetterParser();
    TestLetterPicker();
    TestNamedLines();
    TestProfileKeys();
#if defined(_WIN32)
    TestLiveSelection();
    TestFallbackReclaimsStaleMapping();
    TestSyntheticBootWithOccupiedPreference();
    TestRequireDriveRefusalAndExitCode();
    TestPreferenceResolution();
#endif
    std::printf("[test_i621_package_drive] PASSED\n");
    return 0;
}
