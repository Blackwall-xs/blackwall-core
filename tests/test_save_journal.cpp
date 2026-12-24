// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1151: the Win32 file IO journal. The append-only record log of a
// redirected title write is checked on its own: one line per open, write and
// close with the relative path hex-encoded and no absolute path, a torn
// trailing line ignored on read while every complete record before it is kept,
// a wrong header or an escaping name refused, and the process counters move
// only when they are told to.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#include "blackwall/runtime/save_journal.h"

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[test_save_journal] FAILED: " #cond " at line "       \
                      << __LINE__ << "\n";                                      \
            ++g_failures;                                                       \
            return false;                                                       \
        }                                                                       \
    } while (0)

void SetEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

std::string ReadText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool FormatAndAppend(const fs::path& sandbox) {
    const fs::path path = sandbox / "io-journal" / blackwall::kSaveIoJournalFileName;
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);

    blackwall::SaveIoJournalRecord open;
    open.kind = blackwall::SaveIoJournalKind::kOpen;
    open.name = "Saves/slot1.dat";
    open.access = 0x40000000u;
    open.disposition = 2u;
    blackwall::SaveIoJournalRecord write;
    write.kind = blackwall::SaveIoJournalKind::kWrite;
    write.name = "Saves/slot1.dat";
    write.bytes = 12;
    blackwall::SaveIoJournalRecord close;
    close.kind = blackwall::SaveIoJournalKind::kClose;
    close.name = "Saves/slot1.dat";

    CHECK(blackwall::FormatSaveIoJournalRecord(open) ==
          "open " + std::string("53617665732f736c6f74312e646174") + " 1073741824 2\n");
    CHECK(blackwall::FormatSaveIoJournalRecord(write) ==
          "write " + std::string("53617665732f736c6f74312e646174") + " 12\n");
    CHECK(blackwall::FormatSaveIoJournalRecord(close) ==
          "close " + std::string("53617665732f736c6f74312e646174") + "\n");

    CHECK(blackwall::AppendSaveIoJournalRecords(path, {open, write}));
    CHECK(blackwall::AppendSaveIoJournalRecords(path, {close}));
    const std::string text = ReadText(path);
    CHECK(text.rfind(std::string(blackwall::kSaveIoJournalHeader) + "\n", 0) == 0);
    // No absolute path and no user folder appears in the journal.
    CHECK(text.find(sandbox.string()) == std::string::npos);

    std::vector<blackwall::SaveIoJournalRecord> records;
    CHECK(blackwall::ReadSaveIoJournalFile(path, &records));
    CHECK(records.size() == 3u);
    if (records.size() == 3u) {
        CHECK(records[0].kind == blackwall::SaveIoJournalKind::kOpen);
        CHECK(records[0].name == "Saves/slot1.dat");
        CHECK(records[0].access == 0x40000000u);
        CHECK(records[0].disposition == 2u);
        CHECK(records[1].kind == blackwall::SaveIoJournalKind::kWrite);
        CHECK(records[1].bytes == 12u);
        CHECK(records[2].kind == blackwall::SaveIoJournalKind::kClose);
        CHECK(records[2].name == "Saves/slot1.dat");
    }
    return true;
}

bool TornTailAndMalformed(const fs::path& sandbox) {
    const fs::path dir = sandbox / "io-journal-torn";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path path = dir / blackwall::kSaveIoJournalFileName;

    // A torn trailing append without its newline is ignored; earlier records
    // stay readable.
    std::string text = std::string(blackwall::kSaveIoJournalHeader) + "\n";
    text += "close " + std::string("536c6f74312e646174") + "\n";
    text += "write 536c6f74312e646174 4";  // torn, no newline
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    std::vector<blackwall::SaveIoJournalRecord> records;
    CHECK(blackwall::ReadSaveIoJournalFile(path, &records));
    CHECK(records.size() == 1u);
    if (records.size() == 1u) {
        CHECK(records[0].kind == blackwall::SaveIoJournalKind::kClose);
        CHECK(records[0].name == "Slot1.dat");
    }

    // A wrong header is malformed.
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        const std::string bad = "blackwall-save-journal v1\nclose 536c6f74312e646174\n";
        out.write(bad.data(), static_cast<std::streamsize>(bad.size()));
    }
    CHECK(!blackwall::ReadSaveIoJournalFile(path, &records));

    // A name that escapes the save root or names a metadata file is refused.
    for (const std::string& bad_name : {std::string("2e2e2f736c6f7431"),       // ../slot1
                                        std::string("2e2e202f736c6f7431"),     // .. /slot1 (trailing space)
                                        std::string("736c6f74312e20"),         // slot1. (trailing space)
                                        std::string("736c6f74312e"),           // slot1. (trailing dot)
                                        std::string("2f6162736f6c757465"),      // /absolute
                                        std::string("2e6277736176652d696f2d6a6f75726e616c")}) {
        std::string bad = std::string(blackwall::kSaveIoJournalHeader) + "\n";
        bad += "close " + bad_name + "\n";
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(bad.data(), static_cast<std::streamsize>(bad.size()));
        CHECK(!blackwall::ReadSaveIoJournalFile(path, &records));
    }

    // A missing file is not readable.
    CHECK(!blackwall::ReadSaveIoJournalFile(dir / "absent", &records));
    return true;
}

bool CountersMove(const fs::path& sandbox) {
    (void)sandbox;
    blackwall::ResetSaveJournal();
    blackwall::SaveJournalStats stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.io_redirected == 0u);
    CHECK(stats.io_refused == 0u);
    CHECK(stats.io_writes == 0u);
    CHECK(stats.io_closes == 0u);
    blackwall::SaveJournalNoteIoRedirected();
    blackwall::SaveJournalNoteIoRefused();
    blackwall::SaveJournalNoteIoWrite();
    blackwall::SaveJournalNoteIoClose();
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.io_redirected == 1u);
    CHECK(stats.io_refused == 1u);
    CHECK(stats.io_writes == 1u);
    CHECK(stats.io_closes == 1u);
    blackwall::ResetSaveJournal();
    stats = blackwall::SnapshotSaveJournal();
    CHECK(stats.io_redirected == 0u && stats.io_refused == 0u &&
          stats.io_writes == 0u && stats.io_closes == 0u);
    return true;
}

}  // namespace

int main() {
    const fs::path sandbox = fs::temp_directory_path() / "blackwall_test_save_journal";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    fs::create_directories(sandbox, ec);
    SetEnvVar("BLACKWALL_SAVE_ROOT", nullptr);

    FormatAndAppend(sandbox);
    TornTailAndMalformed(sandbox);
    CountersMove(sandbox);

    fs::remove_all(sandbox, ec);
    if (g_failures != 0) {
        std::cerr << "[test_save_journal] " << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "[test_save_journal] all checks passed\n";
    return 0;
}
