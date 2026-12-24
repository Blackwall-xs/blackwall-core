// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lilith_config.hpp"
#include "lilith_env.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace lilith {

inline constexpr std::size_t kMaxLogLineBytes = 4096;
inline constexpr std::size_t kMaxInMemoryLogEntries = 2000;

enum class LogSignal {
    kInfo,
    kWarn,
    kStage,
    kPass,
    kFail,
    kStdout,
    kStderr,
};

const char* LogSignalTag(LogSignal signal);

struct LogEntry {
    LogSignal signal = LogSignal::kInfo;
    std::string source;
    std::string text;
};

class BoundedLogBuffer {
public:
    explicit BoundedLogBuffer(std::size_t max_entries = kMaxInMemoryLogEntries);

    void Push(LogSignal signal, std::string source, std::string text);
    void PushRawLine(LogSignal signal, std::string source, std::string_view line);

    std::vector<LogEntry> Snapshot() const;
    std::size_t TruncatedCount() const;
    void Clear();

private:
    std::size_t max_entries_;
    mutable std::mutex mutex_;
    std::vector<LogEntry> entries_;
    std::size_t truncated_lines_ = 0;
};

// FAC-1..FAC-3: Parsed blackwall.doctor/1 report (display-only, never a gate).
struct DoctorReport {
    bool valid = false;
    bool non_windows_unavailable = false;
    std::string unavailable_reason;

    std::uint64_t vendor_id = 0;
    std::uint64_t dedicated_vram_bytes = 0;
    std::uint64_t shared_system_memory_bytes = 0;
    bool is_uma = false;
    bool gpu_upload_heap_supported = false;
    std::string adapter_description;
    std::string recommended_profile;

    std::string agility_feature_tier;
    std::uint64_t commit_headroom_bytes = 0;
    bool pagefile_warning = false;
    bool tdr_warning = false;

    bool overall_pass = false;
    bool has_warnings = false;
    bool has_errors = false;

    std::vector<std::string> warnings;
    std::vector<std::string> errors;
};

bool ParseDoctorReportJson(std::string_view json_text, DoctorReport& out, std::string& error_out);

// STG-2..STG-4: Strict parser for the runner's [warmup] summary line.
struct WarmupSummary {
    std::string dir;
    std::string shard;
    std::uint64_t entries = 0;
    std::uint64_t unique = 0;
    std::uint64_t warmed = 0;
    std::uint64_t failed = 0;
    std::uint64_t skipped_bad = 0;
    std::uint64_t deferred = 0;
    std::uint64_t deferred_bytes = 0;
    std::string preload_stop;
    std::uint64_t no_blob = 0;
    std::uint64_t shaders = 0;
    std::uint64_t bytes = 0;
    std::uint64_t slow = 0;
    std::uint64_t elapsed_ms = 0;
};

// Parses a `[warmup] ...` line strictly. Returns false with a named error
// (`warmup-malformed`, `warmup-failed`, `warmup-no-progress`) on failure.
bool ParseWarmupSummaryLine(
    std::string_view line,
    bool dry_run,
    WarmupSummary& out,
    std::string& named_failure_out);

// LOG-4: Redacts user name, machine name, and profile folder paths.
struct RedactionContext {
    std::string user_name;
    std::string machine_name;
    std::string profile_dir;
};

RedactionContext CaptureRedactionContext();
std::string RedactSensitiveText(std::string_view text, const RedactionContext& ctx);

// LOG-5: Local-only diagnostics bundle export (no network, no upload).
bool ExportDiagnosticsBundle(
    const std::filesystem::path& data_root,
    const LauncherConfig& cfg,
    const std::vector<LogEntry>& recent_logs,
    const std::string& doctor_json,
    std::filesystem::path& out_bundle_dir,
    std::string& error_out);

enum class RunOutcome {
    kRunning,
    kClean,
    kCrashed,
    kStoppedByUser,
    kFailedToStart,
};

const char* RunOutcomeName(RunOutcome outcome);

struct RunResult {
    bool finished = false;
    int exit_code = -1;
    RunOutcome outcome = RunOutcome::kRunning;
    std::filesystem::path log_path;
    std::string named_failure;
    WarmupSummary warmup_summary;
    bool has_warmup_summary = false;
};

// ENV-5, ENV-6, STG-1, STG-6, LOG-1..LOG-3:
// Asynchronous child process runner with piped stdout/stderr, null stdin,
// no console window, and Windows Job Object Stop support.
class ChildProcessRunner {
public:
    ChildProcessRunner() = default;
    ~ChildProcessRunner();

    ChildProcessRunner(const ChildProcessRunner&) = delete;
    ChildProcessRunner& operator=(const ChildProcessRunner&) = delete;

    bool Start(
        const StageCommand& cmd,
        const EnvBuildResult& env_res,
        const std::filesystem::path& logs_dir,
        BoundedLogBuffer& log_buffer,
        bool dry_run_warmup,
        std::string& error_out);

    bool IsRunning() const;
    void RequestStop(std::uint32_t grace_ms = 2000);
    bool WaitForExit(RunResult& out);
    bool PollResult(RunResult& out);

private:
    void JoinThreads();

    mutable std::mutex state_mutex_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    bool dry_run_warmup_ = false;
    LaunchStage stage_ = LaunchStage::kPlay;
    std::filesystem::path log_path_;
    RunResult result_;

    std::thread wait_thread_;
#if defined(_WIN32)
    void* job_handle_ = nullptr;
    void* process_handle_ = nullptr;
    std::uint32_t process_id_ = 0;
#else
    int child_pid_ = -1;
#endif
};

// Runs a synchronous command (e.g., `blackwall --doctor --json`) with the unified
// environment builder and captures its stdout/stderr.
bool RunCommandCapture(
    const StageCommand& cmd,
    const EnvBuildResult& env_res,
    std::string& stdout_out,
    std::string& stderr_out,
    int& exit_code_out,
    std::string& error_out);

std::string CurrentUtcTimestampCompact();
std::string CurrentUtcTimestampIso();

}  // namespace lilith
