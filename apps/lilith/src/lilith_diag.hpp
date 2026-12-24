// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lilith_config.hpp"
#include "lilith_runner.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace lilith {

// ---------------------------------------------------------------------------
// SAFE-1..SAFE-4 & CRASH-1: Unclean-end marker and safe-mode retry state machine
// ---------------------------------------------------------------------------

struct UncleanEndMarkerInfo {
    bool present = false;
    std::string boot_id;
    bool safe_mode = false;
};

std::filesystem::path UncleanEndMarkerPath(const std::filesystem::path& logs_dir);
bool WriteUncleanEndMarker(
    const std::filesystem::path& logs_dir,
    std::string_view boot_id,
    bool safe_mode,
    std::string& error_out);
UncleanEndMarkerInfo ReadUncleanEndMarker(const std::filesystem::path& logs_dir);
void ClearUncleanEndMarker(const std::filesystem::path& logs_dir);

class SafeModeRetryState {
public:
    void BeginPlaySession(bool configured_safe_mode, bool auto_retry_enabled, bool unclean_prev_end);

    // Records the outcome of the just-finished Play run.
    // Sets `should_retry_safe_mode_out = true` at most once per session when:
    // - outcome is non-clean and not stopped by user
    // - auto_retry_enabled is true
    // - the run was not already in safe mode
    // - no retry has been attempted yet in this session
    void OnPlayExited(const RunResult& res, bool& should_retry_safe_mode_out);

    bool InSafeModeRetry() const { return retrying_safe_mode_; }
    bool RetryAttempted() const { return retry_attempted_; }
    bool UncleanPreviousEnd() const { return unclean_prev_end_; }
    const std::filesystem::path& PrimaryLogPath() const { return primary_log_path_; }
    const std::filesystem::path& SafeModeLogPath() const { return safe_mode_log_path_; }

    // SAFE-2: Returns a human-readable summary naming both primary and safe-mode logs.
    std::string FormatFailureSummary() const;

private:
    bool configured_safe_mode_ = false;
    bool auto_retry_enabled_ = true;
    bool unclean_prev_end_ = false;
    bool retrying_safe_mode_ = false;
    bool retry_attempted_ = false;
    std::filesystem::path primary_log_path_;
    std::filesystem::path safe_mode_log_path_;
    int primary_exit_code_ = -1;
    int safe_mode_exit_code_ = -1;
};

// ---------------------------------------------------------------------------
// CRASH-2..CRASH-6: Crash evidence, boot report, classification, DRED policy
// ---------------------------------------------------------------------------

struct CrashEvidenceRecord {
    bool present = false;
    std::string phase;
    std::string timestamp_utc;
    std::uint64_t process_id = 0;
    std::string exc_code;
    std::string exc_name;
    std::string address_class;
    std::string faulting_module;
    bool dump_written = false;
};

struct BootReportSummary {
    bool present = false;
    std::string exit_class;
    std::string fault_class;
    std::uint64_t fault_code = 0;
    bool device_lost = false;
    std::string device_lost_reason;
    std::string memory_class;
    std::uint64_t frames_presented = 0;
};

bool ParseCrashEvidenceJson(std::string_view json_text, CrashEvidenceRecord& out, std::string& error_out);
bool ParseBootReportJson(std::string_view json_text, BootReportSummary& out, std::string& error_out);

// Scans `logs_dir` and `logs_dir / "dumps"` for the newest blackwall.crash-evidence/1
// and boot-report.json files.
void CollectLatestCrashEvidence(
    const std::filesystem::path& logs_dir,
    CrashEvidenceRecord& evidence_out,
    BootReportSummary& boot_report_out);

struct CrashClassificationInput {
    bool record_present = false;
    std::string record_phase;
    std::string record_address_class;
    std::string record_exception_code;
    std::string boot_exit_class;
    std::string fault_class;
    std::uint64_t fault_code = 0;
    std::uint64_t exit_code = 0;
    std::string memory_class;
    bool device_lost = false;
    std::string device_lost_reason;
    bool unclean_previous_end = false;
};

struct CrashClassificationResult {
    bool matched = false;
    std::string crash_class = "none";
    std::string confidence = "low";
    std::string evidence_line;
    std::string actionable_warning;
};

// CRASH-5: First-match ordered classification table.
CrashClassificationResult ClassifyCrashEvidence(const CrashClassificationInput& input);

// CRASH-3: Updates cfg.dred_enabled / cfg.dred_countdown based on outcome and classification.
// Returns true if cfg changed.
bool ApplyDredPolicy(LauncherConfig& cfg, const CrashClassificationResult& cls, RunOutcome outcome);

struct WindowsEventRecord {
    std::string time_utc;
    std::uint32_t event_id = 0;
    std::uint32_t event_code = 0;
};

// CRASH-2: Bounded-time query for recent display-driver reset / live-kernel events on Windows.
// Returns empty on non-Windows or if the query times out / finds nothing.
std::vector<WindowsEventRecord> QueryRecentDisplayEventsBounded(std::uint32_t timeout_ms = 1500);

// ---------------------------------------------------------------------------
// LOG-4 & LOG-5: Redaction, support bundle manifest, and local-only ZIP export
// ---------------------------------------------------------------------------

struct RedactionCounts {
    std::size_t user_folder = 0;
    std::size_t bearer_token = 0;
    std::size_t secret_shaped = 0;
    std::size_t email = 0;
    std::size_t account_id = 0;
};

// Applies docs/CRASH_EVIDENCE.md redaction rules + RedactionContext replacements.
std::string RedactSupportText(
    std::string_view text,
    const RedactionContext& ctx,
    RedactionCounts& counts_out);

struct ZipEntry {
    std::string name;
    std::string data;
};

// Pure C++20 local uncompressed (STORE) ZIP writer with CRC-32.
bool WriteUncompressedZip(
    const std::filesystem::path& zip_path,
    const std::vector<ZipEntry>& entries,
    std::string& error_out);

// LOG-5: Builds a local-only support bundle directory + manifest.json
// (blackwall.support-bundle-manifest/1) + lilith-support-<timestamp>.zip.
bool ExportSupportBundleZip(
    const std::filesystem::path& data_root,
    const LauncherConfig& cfg,
    const std::vector<LogEntry>& recent_logs,
    const std::string& doctor_json,
    const std::vector<WindowsEventRecord>& win_events,
    std::filesystem::path& out_zip_path,
    std::filesystem::path& out_bundle_dir,
    std::string& error_out);

// ---------------------------------------------------------------------------
// PKG-6 & PKG-7: Single-instance guard and elevation check
// ---------------------------------------------------------------------------

class SingleInstanceGuard {
public:
    SingleInstanceGuard() = default;
    ~SingleInstanceGuard();

    SingleInstanceGuard(const SingleInstanceGuard&) = delete;
    SingleInstanceGuard& operator=(const SingleInstanceGuard&) = delete;

    // Attempts to acquire the single-instance lock. Returns false if another
    // Lilith instance is already running.
    bool Acquire(const std::filesystem::path& lock_dir, std::string& error_out);
    void Release();

private:
#if defined(_WIN32)
    void* mutex_handle_ = nullptr;
#else
    int lock_fd_ = -1;
    std::filesystem::path lock_path_;
#endif
};

// PKG-7: Returns true if the current process is running elevated (Admin / root).
bool IsProcessElevated();

}  // namespace lilith
