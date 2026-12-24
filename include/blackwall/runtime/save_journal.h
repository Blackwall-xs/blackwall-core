// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #849 - the multi-blob XGameSave update journal.
//
// A save update writes several blobs one atomic replace at a time. Before the
// first replace the shim writes one small journal into the container directory
// naming the update id, the ordered blob list and the old and the new content
// hash of every blob; after the last replace and the deletes it removes the
// journal. A process that ends between two replaces leaves the journal and the
// staged files behind, and the next provider or container open replays it: a
// complete journal is rolled forward (the remaining staged blobs replace their
// destinations, then the deletes run), an incomplete journal is rolled back
// (the journal and the staged files are dropped, every committed blob stays as
// it was) and a malformed journal is refused. Each resolution is counted once
// and logged once.
//
// Format (text, one record per line, LF):
//   blackwall-save-journal v1
//   update-id <16 lowercase hex digits>
//   count <n>
//   blob <destination name as hex> <old hash> <new hash>
//   ... (n blob lines, in replace order, then any delete entries)
//   end
//
// A hash is 16 lowercase hex digits of the 64-bit FNV-1a digest of the blob
// bytes; the token `absent` stands for a blob that does not exist (the old
// hash of a new blob, the new hash of a deleted blob). The destination name is
// the sanitized container file name the shim replaces, hex-encoded, so the
// journal carries no path, no escaping rule, no configuration id and no title.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace blackwall {

// The journal file name inside one container directory. The name carries the
// journal marker, so the save metadata rule hides it from enumeration, the
// quota and migration.
inline constexpr char kSaveJournalFileName[] = ".bwsave-journal";
inline constexpr char kSaveJournalMarker[] = ".bwsave-journal";
inline constexpr char kSaveJournalHeader[] = "blackwall-save-journal v1";
inline constexpr size_t kSaveJournalMaxBytes = 16u * 1024u;
inline constexpr uint64_t kSaveJournalHashBasis = 14695981039346656037ull;

// Issue #1151 - the Win32 file IO journal. A title write opened through
// CreateFileW or CreateFile2 under the writable package root is redirected
// into the per-user save root, and every redirected open, the bytes each write
// moved and the close are appended as one line each to a separate append-only
// journal in that save root. The file is `.bwsave-io-journal`, a metadata name
// the save shim hides from enumeration, the quota, the migration and the
// debris sweep.
//
// Format (text, one record per line, LF, appended in event order):
//   blackwall-save-io-journal v1
//   open <relative path as hex> <access decimal> <disposition decimal>
//   write <relative path as hex> <bytes decimal>
//   close <relative path as hex>
//
// The relative path is the path below the save root with `/` separators,
// hex-encoded, so the journal carries no absolute path and no user folder.
// A trailing partial line is a torn append and is ignored on read; a wrong
// header is malformed.
inline constexpr char kSaveIoJournalFileName[] = ".bwsave-io-journal";
inline constexpr char kSaveIoJournalMarker[] = ".bwsave-io-journal";
inline constexpr char kSaveIoJournalHeader[] = "blackwall-save-io-journal v1";
inline constexpr size_t kSaveIoJournalMaxBytes = 256u * 1024u;

enum class SaveIoJournalKind {
    kOpen,
    kWrite,
    kClose,
};

struct SaveIoJournalRecord {
    SaveIoJournalKind kind = SaveIoJournalKind::kOpen;
    std::string name;       // relative path below the save root, `/` separators
    uint32_t access = 0;    // kOpen: the requested access mask
    uint32_t disposition = 0;  // kOpen: the creation disposition
    uint64_t bytes = 0;     // kWrite: bytes written
};

// One journal line, terminated by LF, without the header.
std::string FormatSaveIoJournalRecord(const SaveIoJournalRecord& record);

// Appends every record in order, writing the header first when the file is
// missing or empty. Each record is flushed as one line so a crash leaves at
// most one torn trailing line. True when every record reached the file.
bool AppendSaveIoJournalRecords(const std::filesystem::path& path,
                                const std::vector<SaveIoJournalRecord>& records);

// Reads the journal. Returns false when the file is missing, unreadable,
// oversized or carries a wrong header; a trailing line without its newline is
// ignored (a torn append), so every complete record before it is kept.
bool ReadSaveIoJournalFile(const std::filesystem::path& path,
                           std::vector<SaveIoJournalRecord>* out);

struct SaveJournalBlob {
    std::string name;            // sanitized destination file name
    bool old_present = false;
    uint64_t old_hash = 0;
    bool new_present = false;    // false for a delete
    uint64_t new_hash = 0;
};

struct SaveJournal {
    uint64_t update_id = 0;
    std::vector<SaveJournalBlob> blobs;
};

// 64-bit FNV-1a over the blob bytes, streaming with SaveJournalHashUpdate.
uint64_t SaveJournalHashUpdate(uint64_t hash, const void* data, size_t size);
uint64_t SaveJournalHash(const void* data, size_t size);

enum class SaveJournalParseResult {
    kComplete,     // a whole valid journal
    kIncomplete,   // a clean prefix of a valid journal: a torn write
    kMalformed,    // not a journal of this format
};

// One journal document. Deterministic: the same journal always formats to the
// same bytes.
std::string FormatSaveJournal(const SaveJournal& journal);

// Parses one journal document. `out` receives whatever was parsed before the
// outcome when it is not null.
SaveJournalParseResult ParseSaveJournalText(const std::string& text, SaveJournal* out);

// Writes the journal file in place, flushed and committed to disk, so a crash
// during the write leaves an incomplete journal (rolled back on the next
// open) rather than a missing one.
bool WriteSaveJournalFile(const std::filesystem::path& path, const SaveJournal& journal);

// Reads the journal file, bounded to kSaveJournalMaxBytes. A missing,
// unreadable or oversized file is malformed.
SaveJournalParseResult ReadSaveJournalFile(const std::filesystem::path& path, SaveJournal* out);

// Process-wide counters of journal resolutions, shared across the runner and
// the shim modules the way the save evidence counters are.
struct SaveJournalStats {
    uint64_t replayed = 0;     // complete journals rolled forward
    uint64_t rolled_back = 0;  // incomplete journals rolled back
    uint64_t refused = 0;      // malformed or unusable journals refused
    // Issue #1151: Win32 write redirection counters.
    uint64_t io_redirected = 0;  // write opens redirected into the save root
    uint64_t io_refused = 0;     // write opens refused the redirect
    uint64_t io_writes = 0;      // writes recorded for redirected handles
    uint64_t io_closes = 0;      // closes recorded for redirected handles
};

void SaveJournalNoteReplayed();
void SaveJournalNoteRolledBack();
void SaveJournalNoteRefused();
void SaveJournalNoteIoRedirected();
void SaveJournalNoteIoRefused();
void SaveJournalNoteIoWrite();
void SaveJournalNoteIoClose();
SaveJournalStats SnapshotSaveJournal();
void ResetSaveJournal();

}  // namespace blackwall
