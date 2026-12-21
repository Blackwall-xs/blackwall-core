// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #742 - the save evidence record and its producer for the playability
// `save_present` criterion.
//
// The Stage 4 playability record's `save` member is judged by the verifier's
// `save_present` criterion (include/blackwall/bench/playability.h,
// docs/TITLE_BRINGUP.md section 9). This module counts what the XGameSave shim
// served during a run and writes one `blackwall.save-evidence/1` JSON document
// at run end, when the switch BLACKWALL_SAVE_EVIDENCE_OUT names a path.
//
// A shim is a DLL with its own copy of this module (blackwall_core is a static
// library), so the counters live in one page every module of the process maps,
// keyed by the process id, the same shape input_evidence.cpp uses. With the
// switch unset no run is armed: the save paths take one cached armed check and
// nothing is counted, no page is written and no document is produced.
//
// The document carries:
//   schema          "blackwall.save-evidence/1"
//   key             a generated redacted key: "save-" followed by 16 lowercase
//                   hex digits of a 64-bit FNV-1a digest of the first save
//                   configuration id opened in the run. Never the
//                   configuration id itself, a title name or a user path
//   present         true when the shim served any provider open, committed
//                   blob write or blob read-back during the run
//   write_count     blobs committed by successful updates
//   readback_count  blobs returned successfully by a read-back
//   bytes_written   total bytes of the committed blobs
//   sequence        monotone event counter: each provider open, committed
//                   blob write and blob read-back increments it by one
//   readback_ok     true when a blob read back matched the bytes recorded for
//                   the same root, container and blob, written by this run or
//                   by an earlier provider session in the ledger
//   restart_ok      the restart round-trip verdict: true when a provider opened
//                   on the same root read back a blob written through an
//                   earlier provider session with the same bytes, either in
//                   this process or in an earlier process through the ledger
//   restart_scope   "process" (the baseline when the verdict is not proven
//                   across processes) or "cross_process" when a read-back
//                   matched a ledger entry written by an earlier provider
//                   session in a different process
//   ledger_ignored  ledger entries or ledger files ignored because the ledger
//                   was truncated or malformed
//
// The ledger is one small text file beside the save root marker (the save
// root path plus kSaveLedgerFileSuffix). It holds a redacted entry id, content
// hash, byte count and sequence per committed blob, never the configuration
// id, a container or blob name, a title name, a user path or the blob bytes.
// It is best-effort: a ledger that cannot be written never fails a save call.
//
// Nothing here reads game data, a title, a package or a user path into the
// document: it carries counters, a generated key and booleans only.

#include <cstddef>
#include <cstdint>
#include <string>

#include "blackwall/runtime/child_run_state.h"

namespace blackwall::save_evidence {

inline constexpr char kSaveEvidenceSchema[] = "blackwall.save-evidence/1";

// The environment switch: a non-empty value arms the counters and names the
// file the document is written to at run end.
inline constexpr char kSaveEvidenceSwitchName[] = "BLACKWALL_SAVE_EVIDENCE_OUT";

// The generated key prefix and the number of hex digits after it.
inline constexpr char kSaveEvidenceKeyPrefix[] = "save-";
inline constexpr size_t kSaveEvidenceKeyHexDigits = 16;

// The ledger lives beside the save root marker: the save root path with this
// suffix appended. The first line is kSaveLedgerHeader; each later line is four
// space-separated fields: entry-id hex, content-hash hex, byte count, sequence.
inline constexpr char kSaveLedgerFileSuffix[] = ".blackwall-save-ledger";
inline constexpr char kSaveLedgerHeader[] = "blackwall-save-ledger v1";

// The two restart_scope values of the document.
inline constexpr char kSaveRestartScopeProcess[] = "process";
inline constexpr char kSaveRestartScopeCrossProcess[] = "cross_process";

// True when BLACKWALL_SAVE_EVIDENCE_OUT is non-empty for this process, or the
// shared page says the runner or a test armed the record.
bool SaveEvidenceArmed();

// Starts a run: reads the page's armed flag and, while that flag is unset, the
// environment directly. When either is armed it arms the page, sets this
// module's armed cache on and clears every counter, the generated key and the
// bounded write table. A run that does not call this starts from the zeroed
// page a new process maps. Does nothing when the page is unarmed and the
// switch is unset.
void SaveEvidenceBeginRun();

// The generated key for `configuration_id`: "save-" and 16 lowercase hex
// digits of the id's 64-bit FNV-1a digest. An empty id still hashes.
std::string SaveEvidenceKeyForConfiguration(const std::string& configuration_id);

// Identifies one provider session in the shared page. `session` is non-zero
// only while the record is armed. `ledger_path` is the ledger file derived
// from the provider root, kept only in the token so a committed blob can
// update the ledger; it is never written to the ledger or the document.
struct SaveEvidenceProviderToken {
    uint64_t session = 0;
    uint64_t root = 0;
    std::string ledger_path;
};

// Records a provider open and, once per run, reads the ledger beside the save
// root. `root_path` is hashed for the entry ids and used only to form the
// ledger file path kept in the token; neither it nor the configuration id is
// written to the ledger or the record.
SaveEvidenceProviderToken SaveEvidenceNoteProviderOpened(
    const std::string& configuration_id, const std::string& root_path);

// Records a blob committed by a successful update.
void SaveEvidenceNoteBlobWritten(const SaveEvidenceProviderToken& provider,
                                 const std::string& container, const std::string& blob,
                                 const uint8_t* bytes, size_t size);

// Records a blob returned successfully by a read-back.
void SaveEvidenceNoteBlobRead(const SaveEvidenceProviderToken& provider,
                              const std::string& container, const std::string& blob,
                              const uint8_t* bytes, size_t size);

// A consistent copy of the record. Present is false until the shim serves any
// provider open, committed blob write or blob read-back.
struct SaveEvidenceSnapshot {
    std::string key;
    bool present = false;
    uint64_t write_count = 0;
    uint64_t readback_count = 0;
    uint64_t bytes_written = 0;
    uint64_t sequence = 0;
    bool readback_ok = false;
    bool restart_ok = false;
    std::string restart_scope = kSaveRestartScopeProcess;
    uint64_t ledger_ignored = 0;
};

SaveEvidenceSnapshot SnapshotSaveEvidence();

// Issue #926: the save snapshot the parent's evidence guard writes for a
// child-process boot, built from the fixed save-counter block the child
// run-state page carried. An absent page answers an all-zero snapshot.
SaveEvidenceSnapshot SnapshotSaveEvidenceForChild(
    const runtime::ChildRunStateSnapshot& child);

// One `blackwall.save-evidence/1` JSON document, without a trailing newline.
// Deterministic: the same snapshot always formats to the same bytes.
std::string FormatSaveEvidenceJson(const SaveEvidenceSnapshot& snapshot);

// One line for the run's stdout when the switch is on.
std::string FormatSaveEvidenceStatsLine(const SaveEvidenceSnapshot& snapshot,
                                        const std::string& document_path);

// Writes the document to `path`, replacing the file atomically. Answers false
// and names the reason in `error` when the file cannot be written.
bool WriteSaveEvidenceDocument(const std::string& path, const SaveEvidenceSnapshot& snapshot,
                               std::string* error);

}  // namespace blackwall::save_evidence
