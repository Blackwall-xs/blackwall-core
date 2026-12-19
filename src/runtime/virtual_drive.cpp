// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/virtual_drive.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace blackwall {
namespace vfs {

namespace {

constexpr uint32_t kAllLettersMask = (1u << 26) - 1u;

bool LetterInRange(char letter) { return letter >= 'A' && letter <= 'Z'; }

uint32_t LetterBit(char letter) { return LetterInRange(letter) ? (1u << (letter - 'A')) : 0u; }

std::string LetterName(char letter) {
    if (!LetterInRange(letter)) {
        return "<none>";
    }
    return std::string(1, letter);
}

}  // namespace

const char* PackageDriveStatusName(PackageDriveStatus status) noexcept {
    switch (status) {
        case PackageDriveStatus::Mapped: return "mapped";
        case PackageDriveStatus::AlreadyMapped: return "already-mapped";
        case PackageDriveStatus::InvalidLetter: return "invalid-letter";
        case PackageDriveStatus::InvalidTarget: return "target-invalid";
        case PackageDriveStatus::LetterBusyForeign: return "letter-busy-foreign-volume";
        case PackageDriveStatus::LetterBusyOwnMapping: return "letter-busy-own-mapping";
        case PackageDriveStatus::LetterBusyStaleMapping: return "letter-busy-stale-mapping";
        case PackageDriveStatus::MapFailed: return "map-failed";
    }
    return "unknown";
}

const char* PackageDriveStatusDetail(PackageDriveStatus status) noexcept {
    switch (status) {
        case PackageDriveStatus::Mapped: return "the letter maps to the package folder";
        case PackageDriveStatus::AlreadyMapped:
            return "this process already holds a package drive mapping";
        case PackageDriveStatus::InvalidLetter: return "the letter is not in A..Z";
        case PackageDriveStatus::InvalidTarget:
            return "the package folder path is empty or too long";
        case PackageDriveStatus::LetterBusyForeign: return "another volume already uses the letter";
        case PackageDriveStatus::LetterBusyOwnMapping:
            return "another live Blackwall process holds the letter";
        case PackageDriveStatus::LetterBusyStaleMapping:
            return "a leftover Blackwall mapping could not be removed";
        case PackageDriveStatus::MapFailed: return "the host refused the mapping";
    }
    return "unknown result";
}

PackageDriveStatus ClassifyPackageDriveAttempt(char letter,
                                               const PackageDriveHostSnapshot& snapshot) noexcept {
    if (!LetterInRange(letter)) {
        return PackageDriveStatus::InvalidLetter;
    }
    const uint32_t bit = LetterBit(letter);
    if ((snapshot.own_mapped_letters & bit) != 0 || snapshot.marker_owner_self) {
        return PackageDriveStatus::AlreadyMapped;
    }
    if ((snapshot.logical_drives & bit) == 0) {
        return PackageDriveStatus::Mapped;
    }
    if (snapshot.marker_present && snapshot.marker_owner_alive) {
        return PackageDriveStatus::LetterBusyOwnMapping;
    }
    if (snapshot.marker_present) {
        return PackageDriveStatus::LetterBusyStaleMapping;
    }
    return PackageDriveStatus::LetterBusyForeign;
}

char PickPackageDriveLetter(char preferred, uint32_t unavailable_mask) noexcept {
    if (!LetterInRange(preferred)) {
        preferred = kDefaultPackageDriveLetter;
    }
    const uint32_t taken = unavailable_mask & kAllLettersMask;
    const int start = preferred - 'A';
    for (int step = 0; step < 26; ++step) {
        const int index = (start + step) % 26;
        if ((taken & (1u << index)) == 0) {
            return static_cast<char>('A' + index);
        }
    }
    return 0;
}

char ParsePackageDriveLetter(std::string_view text) noexcept {
    if (text.empty() || text.size() > 2) {
        return 0;
    }
    char letter = text[0];
    if (letter >= 'a' && letter <= 'z') {
        letter = static_cast<char>(letter - 'a' + 'A');
    }
    if (!LetterInRange(letter)) {
        return 0;
    }
    if (text.size() == 2 && text[1] != ':') {
        return 0;
    }
    return letter;
}

std::string ResolvePackageContentRoot(std::string_view published_drive,
                                      std::string_view package_root) {
    const char letter = ParsePackageDriveLetter(published_drive);
    if (letter != 0) {
        return std::string(1, letter) + ":\\";
    }
    std::string root(package_root);
    while (root.size() > 1 && (root.back() == '\\' || root.back() == '/')) {
        // Keep a drive root such as "C:\\" and a lone separator intact.
        if (root.size() == 3 && root[1] == ':') {
            break;
        }
        root.pop_back();
    }
    return root;
}

std::string FormatPackageDriveOutcomeLine(const PackageDriveMapResult& result,
                                          const std::string& target) {
    std::ostringstream out;
    out << "[Blackwall][vfs] package drive " << LetterName(result.letter) << ": ";
    if (result.ok()) {
        out << "mapped to " << target << " status=" << PackageDriveStatusName(result.status);
        return out.str();
    }
    out << "not mapped status=" << PackageDriveStatusName(result.status) << " ("
        << PackageDriveStatusDetail(result.status) << ")";
    return out.str();
}

std::string FormatPackageDriveCollisionLine(char requested, PackageDriveStatus requested_status,
                                            char chosen) {
    std::ostringstream out;
    out << "[Blackwall][vfs] package drive " << LetterName(requested)
        << ": collision status=" << PackageDriveStatusName(requested_status) << " ("
        << PackageDriveStatusDetail(requested_status) << "); ";
    if (LetterInRange(chosen)) {
        out << "using " << LetterName(chosen) << ":";
    } else {
        out << "no free letter remains";
    }
    return out.str();
}

std::string FormatPackageDriveRefusalLine(char requested, PackageDriveStatus status) {
    std::ostringstream out;
    out << "[Blackwall][vfs] package drive " << LetterName(requested)
        << ": refused status=" << PackageDriveStatusName(status) << " ("
        << PackageDriveStatusDetail(status) << ")";
    return out.str();
}

#if defined(_WIN32)

namespace {

// Fixed buffers: the crash path must not allocate.
char g_device[3] = {0, ':', 0};
char g_target[MAX_PATH + 1] = {};
char g_marker[MAX_PATH + 32] = {};
std::atomic<bool> g_mapped{false};
std::atomic<bool> g_handlers_installed{false};
LPTOP_LEVEL_EXCEPTION_FILTER g_previous_filter = nullptr;

bool MarkerPath(char letter, char* out, size_t out_size) {
    char temp[MAX_PATH + 1] = {};
    const DWORD len = GetTempPathA(MAX_PATH, temp);
    if (len == 0 || len > MAX_PATH) {
        return false;
    }
    return std::snprintf(out, out_size, "%sblackwall_drive_%c.txt", temp, letter) > 0;
}

bool SamePath(const char* a, const char* b) {
    return _stricmp(a, b) == 0;
}

// QueryDosDevice reports "<4-character NT prefix>C:<path>".
bool DriveTargets(const char* device, const char* target) {
    char current[MAX_PATH + 16] = {};
    if (QueryDosDeviceA(device, current, sizeof(current) - 1) == 0) {
        return false;
    }
    const char* path = current;
    if (std::strlen(current) > 4 && current[1] == '?' && current[2] == '?') {
        path = current + 4;
    }
    return SamePath(path, target);
}

// What a Blackwall marker file says about the process that wrote it.
struct MarkerInfo {
    bool present = false;
    bool parsed = false;
    unsigned long pid = 0;
    std::string target;
    bool owner_alive = false;
    bool owner_self = false;
};

MarkerInfo ReadMarker(char letter) {
    MarkerInfo info;
    char marker[MAX_PATH + 32] = {};
    if (!MarkerPath(letter, marker, sizeof(marker))) {
        return info;
    }
    std::FILE* file = std::fopen(marker, "rb");
    if (!file) {
        return info;
    }
    info.present = true;
    char target[MAX_PATH + 1] = {};
    const bool parsed = std::fscanf(file, "%lu", &info.pid) == 1 && std::fgetc(file) == 10 &&
                        std::fgets(target, sizeof(target), file) != nullptr;
    std::fclose(file);
    if (!parsed) {
        return info;
    }
    info.parsed = true;
    info.target = target;
    while (!info.target.empty() &&
           (info.target.back() == '\n' || info.target.back() == '\r')) {
        info.target.pop_back();
    }
    if (info.pid == GetCurrentProcessId()) {
        info.owner_self = true;
        info.owner_alive = true;
    } else if (HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, info.pid)) {
        info.owner_alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
        CloseHandle(process);
    }
    return info;
}

uint32_t OwnMappedLetterMask() {
    if (!g_mapped.load()) {
        return 0;
    }
    return LetterBit(g_device[0]);
}

// Serialises recovery and mapping of one drive letter across processes, so a
// process cannot act on a marker another one is about to replace. Recursive
// for the owning thread.
class DriveLock {
public:
    explicit DriveLock(char letter) {
        char name[40] = {};
        std::snprintf(name, sizeof(name), "Blackwall_PackageDrive_%c", letter);
        handle_ = CreateMutexA(nullptr, FALSE, name);
        if (handle_) {
            const DWORD wait = WaitForSingleObject(handle_, 10000);
            owned_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
        }
    }
    ~DriveLock() {
        if (handle_) {
            if (owned_) {
                ReleaseMutex(handle_);
            }
            CloseHandle(handle_);
        }
    }
    DriveLock(const DriveLock&) = delete;
    DriveLock& operator=(const DriveLock&) = delete;

private:
    HANDLE handle_ = nullptr;
    bool owned_ = false;
};

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* info) {
    UnmapPackageDrive();
    return g_previous_filter ? g_previous_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}

BOOL WINAPI ConsoleHandler(DWORD) {
    UnmapPackageDrive();
    return FALSE;
}

}  // namespace

bool RecoverStaleDrive(char letter) {
    if (!LetterInRange(letter)) {
        return false;
    }
    DriveLock lock(letter);
    const MarkerInfo info = ReadMarker(letter);
    if (!info.present) {
        return false;
    }
    char marker[MAX_PATH + 32] = {};
    if (!MarkerPath(letter, marker, sizeof(marker))) {
        return false;
    }
    if (!info.parsed) {
        DeleteFileA(marker);
        return false;
    }
    if (info.owner_self || info.owner_alive) {
        return false;
    }
    const char device[3] = {letter, ':', 0};
    const uint32_t bit = LetterBit(letter);
    const bool present = (static_cast<uint32_t>(GetLogicalDrives()) & bit) != 0;
    bool removed = false;
    if (present && DriveTargets(device, info.target.c_str())) {
        removed = DefineDosDeviceA(DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE, device,
                                   info.target.c_str()) != 0;
    }
    const bool still_present = (static_cast<uint32_t>(GetLogicalDrives()) & bit) != 0;
    if (!still_present) {
        DeleteFileA(marker);
        return removed;
    }
    // The mapping is still on the letter: keep the marker so the next attempt
    // reports this as our stale mapping rather than a foreign volume.
    return false;
}

uint32_t PackageDriveLettersInUse() noexcept {
    uint32_t mask = static_cast<uint32_t>(GetLogicalDrives());
    mask |= OwnMappedLetterMask();
    return mask;
}

PackageDriveMapResult TryMapPackageDrive(char letter, const std::string& target) {
    PackageDriveMapResult result;
    result.letter = letter;
    if (!LetterInRange(letter)) {
        result.status = PackageDriveStatus::InvalidLetter;
        return result;
    }
    if (target.empty() || target.size() > MAX_PATH) {
        result.status = PackageDriveStatus::InvalidTarget;
        return result;
    }
    if (g_mapped.load()) {
        result.status = PackageDriveStatus::AlreadyMapped;
        return result;
    }
    DriveLock lock(letter);
    RecoverStaleDrive(letter);
    const MarkerInfo marker = ReadMarker(letter);
    PackageDriveHostSnapshot snapshot;
    snapshot.logical_drives = static_cast<uint32_t>(GetLogicalDrives());
    snapshot.own_mapped_letters = OwnMappedLetterMask();
    snapshot.marker_present = marker.present;
    snapshot.marker_owner_alive = marker.owner_alive;
    snapshot.marker_owner_self = marker.owner_self;
    const PackageDriveStatus classified = ClassifyPackageDriveAttempt(letter, snapshot);
    if (classified != PackageDriveStatus::Mapped) {
        result.status = classified;
        return result;
    }
    const char device[3] = {letter, ':', 0};
    if (!DefineDosDeviceA(0, device, target.c_str())) {
        result.status = PackageDriveStatus::MapFailed;
        return result;
    }
    g_device[0] = letter;
    std::memcpy(g_target, target.c_str(), target.size() + 1);
    g_marker[0] = 0;
    if (MarkerPath(letter, g_marker, sizeof(g_marker))) {
        if (std::FILE* file = std::fopen(g_marker, "wb")) {
            std::fprintf(file, "%lu%c%s", static_cast<unsigned long>(GetCurrentProcessId()), 10,
                         g_target);
            std::fclose(file);
        } else {
            g_marker[0] = 0;
        }
    }
    g_mapped.store(true);
    if (!g_handlers_installed.exchange(true)) {
        g_previous_filter = SetUnhandledExceptionFilter(&CrashFilter);
        SetConsoleCtrlHandler(&ConsoleHandler, TRUE);
        std::atexit(&UnmapPackageDrive);
    }
    result.status = PackageDriveStatus::Mapped;
    return result;
}

#else  // !_WIN32

bool RecoverStaleDrive(char) { return false; }

uint32_t PackageDriveLettersInUse() noexcept { return 0; }

PackageDriveMapResult TryMapPackageDrive(char letter, const std::string& target) {
    PackageDriveMapResult result;
    result.letter = letter;
    if (!LetterInRange(letter)) {
        result.status = PackageDriveStatus::InvalidLetter;
        return result;
    }
    if (target.empty()) {
        result.status = PackageDriveStatus::InvalidTarget;
        return result;
    }
    result.status = PackageDriveStatus::MapFailed;
    return result;
}

#endif

bool MapPackageDrive(char letter, const std::string& target) {
    return TryMapPackageDrive(letter, target).ok();
}

PackageDriveSelection MapPackageDriveWithFallback(char preferred, const std::string& target,
                                                  bool require_preferred) {
    PackageDriveSelection selection;
    selection.requested = preferred;
    const PackageDriveMapResult first = TryMapPackageDrive(preferred, target);
    selection.requested_status = first.status;
    selection.chosen_status = first.status;
    if (first.ok()) {
        selection.chosen = preferred;
        selection.chosen_status = PackageDriveStatus::Mapped;
        selection.mapped = true;
        return selection;
    }
    selection.collision = true;
    // A bad letter, a bad target or a second mapping in this process has no
    // free letter to fall back to; only an occupied or refused letter does.
    if (require_preferred || first.status == PackageDriveStatus::InvalidLetter ||
        first.status == PackageDriveStatus::InvalidTarget ||
        first.status == PackageDriveStatus::AlreadyMapped) {
        return selection;
    }
    // Walk the letters above the preference in the picker's wrap order. A
    // letter held by another volume is skipped, but one that carries a stale
    // Blackwall mapping is reclaimed before a fresh letter is consumed, so a
    // killed run reuses its old letter instead of leaking a new one each run.
    // Every failed attempt adds its letter, so a refused letter is never
    // retried.
    uint32_t unavailable = PackageDriveLettersInUse();
    unavailable |= LetterBit(preferred);
    const char start = LetterInRange(preferred) ? preferred : kDefaultPackageDriveLetter;
    for (int step = 1; step < 26; ++step) {
        const int index = ((start - 'A') + step) % 26;
        const char candidate = static_cast<char>('A' + index);
        const uint32_t bit = LetterBit(candidate);
        if ((unavailable & bit) != 0) {
            if (!RecoverStaleDrive(candidate)) {
                continue;
            }
            unavailable &= ~bit;
        }
        const PackageDriveMapResult mapped = TryMapPackageDrive(candidate, target);
        if (mapped.ok()) {
            selection.chosen = candidate;
            selection.chosen_status = PackageDriveStatus::Mapped;
            selection.mapped = true;
            return selection;
        }
        selection.chosen_status = mapped.status;
        unavailable |= bit;
    }
    return selection;
}

void UnmapPackageDrive() {
#if defined(_WIN32)
    if (!g_mapped.exchange(false)) {
        return;
    }
    DefineDosDeviceA(DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE, g_device, g_target);
    if (g_marker[0]) {
        DeleteFileA(g_marker);
    }
#endif
}

}  // namespace vfs
}  // namespace blackwall
