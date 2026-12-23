// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lilith_runner.hpp"
#include "lilith_json.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <unordered_map>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace lilith {

namespace {

std::string GetEnvVarSafe(const char* name) {
#if defined(_WIN32)
    DWORD len = GetEnvironmentVariableA(name, nullptr, 0);
    if (len == 0) {
        return {};
    }
    std::string buf(static_cast<std::size_t>(len), '\0');
    DWORD written = GetEnvironmentVariableA(name, buf.data(), len);
    if (written == 0 || written >= len) {
        return {};
    }
    buf.resize(written);
    return buf;
#else
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string{};
#endif
}

bool ParseUint64Strict(std::string_view sv, std::uint64_t& out) {
    if (sv.empty()) {
        return false;
    }
    std::uint64_t val = 0;
    for (char c : sv) {
        if (c < '0' || c > '9') {
            return false;
        }
        const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if (val > (UINT64_MAX - digit) / 10ULL) {
            return false;
        }
        val = val * 10ULL + digit;
    }
    out = val;
    return true;
}

std::string ReplaceAllCaseInsensitive(std::string_view text, std::string_view needle, std::string_view replacement) {
    if (needle.empty()) {
        return std::string(text);
    }
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        bool match = false;
        if (i + needle.size() <= text.size()) {
            match = true;
            for (std::size_t j = 0; j < needle.size(); ++j) {
                if (std::tolower(static_cast<unsigned char>(text[i + j])) !=
                    std::tolower(static_cast<unsigned char>(needle[j]))) {
                    match = false;
                    break;
                }
            }
        }
        if (match) {
            out.append(replacement);
            i += needle.size();
        } else {
            out.push_back(text[i]);
            ++i;
        }
    }
    return out;
}

#if defined(_WIN32)
std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) {
        return {};
    }
    std::wstring ws(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), ws.data(), len);
    return ws;
}

std::wstring BuildWindowsEnvBlock(const std::vector<std::pair<std::string, std::string>>& env) {
    std::wstring block;
    for (const auto& kv : env) {
        block += Utf8ToWide(kv.first);
        block.push_back(L'=');
        block += Utf8ToWide(kv.second);
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

struct EnumCloseData {
    DWORD pid = 0;
};

BOOL CALLBACK PostCloseToPidWindows(HWND hwnd, LPARAM lparam) {
    const auto* data = reinterpret_cast<const EnumCloseData*>(lparam);
    DWORD win_pid = 0;
    GetWindowThreadProcessId(hwnd, &win_pid);
    if (win_pid == data->pid) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    return TRUE;
}
#endif

}  // namespace

const char* LogSignalTag(LogSignal signal) {
    switch (signal) {
        case LogSignal::kInfo: return "INFO";
        case LogSignal::kWarn: return "WARN";
        case LogSignal::kStage: return "STAGE";
        case LogSignal::kPass: return "PASS";
        case LogSignal::kFail: return "FAIL";
        case LogSignal::kStdout: return "STDOUT";
        case LogSignal::kStderr: return "STDERR";
    }
    return "INFO";
}

BoundedLogBuffer::BoundedLogBuffer(std::size_t max_entries) : max_entries_(max_entries) {}

void BoundedLogBuffer::Push(LogSignal signal, std::string source, std::string text) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (text.size() > kMaxLogLineBytes) {
        text.resize(kMaxLogLineBytes);
        text += " ... [truncated]";
        ++truncated_lines_;
    }
    if (entries_.size() >= max_entries_ && max_entries_ > 0) {
        entries_.erase(entries_.begin());
    }
    entries_.push_back(LogEntry{signal, std::move(source), std::move(text)});
}

void BoundedLogBuffer::PushRawLine(LogSignal signal, std::string source, std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.remove_suffix(1);
    }
    Push(signal, std::move(source), std::string(line));
}

std::vector<LogEntry> BoundedLogBuffer::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_;
}

std::size_t BoundedLogBuffer::TruncatedCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return truncated_lines_;
}

void BoundedLogBuffer::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    truncated_lines_ = 0;
}

bool ParseDoctorReportJson(std::string_view json_text, DoctorReport& out, std::string& error_out) {
    out = DoctorReport{};
    error_out.clear();

    json::Value root;
    std::string parse_err;
    if (!json::Parse(json_text, root, parse_err)) {
        error_out = "doctor-malformed: " + parse_err;
        return false;
    }
    if (!root.IsObject()) {
        error_out = "doctor-malformed: root must be a JSON object";
        return false;
    }
    const json::Value* schema = root.Find("schema");
    if (schema == nullptr || !schema->IsString()) {
        error_out = "doctor-malformed: missing 'schema' member";
        return false;
    }
    if (schema->string_val != "blackwall.doctor/1") {
        error_out = "doctor-unknown-schema: " + schema->string_val;
        return false;
    }

    if (const json::Value* err_val = root.Find("error")) {
        if (err_val->IsString()) {
            out.valid = true;
            out.non_windows_unavailable = true;
            out.unavailable_reason = err_val->string_val;
            return true;
        }
    }

    const json::Value* gpu = root.Find("gpu");
    const json::Value* agility = root.Find("agility_sdk");
    const json::Value* os_mem = root.Find("os_memory");
    const json::Value* tdr = root.Find("tdr");
    const json::Value* summary = root.Find("summary");
    if (gpu == nullptr || !gpu->IsObject() ||
        agility == nullptr || !agility->IsObject() ||
        os_mem == nullptr || !os_mem->IsObject() ||
        tdr == nullptr || !tdr->IsObject() ||
        summary == nullptr || !summary->IsObject()) {
        error_out = "doctor-malformed: missing required report section";
        return false;
    }

    auto read_str = [](const json::Value* obj, const char* key, std::string& dst) {
        if (const json::Value* v = obj->Find(key)) {
            if (v->IsString()) {
                dst = v->string_val;
            }
        }
    };
    auto read_u64 = [](const json::Value* obj, const char* key, std::uint64_t& dst) {
        if (const json::Value* v = obj->Find(key)) {
            dst = v->AsUintOr(0);
        }
    };
    auto read_bool = [](const json::Value* obj, const char* key, bool& dst) {
        if (const json::Value* v = obj->Find(key)) {
            dst = v->AsBoolOr(false);
        }
    };
    auto append_str_array = [](const json::Value* obj, const char* key, std::vector<std::string>& dst) {
        if (const json::Value* arr = obj->Find(key)) {
            if (arr->IsArray()) {
                for (const auto& elem : arr->array_val) {
                    if (elem.IsString()) {
                        dst.push_back(elem.string_val);
                    }
                }
            }
        }
    };

    read_u64(gpu, "vendor_id", out.vendor_id);
    read_u64(gpu, "dedicated_vram_bytes", out.dedicated_vram_bytes);
    read_u64(gpu, "shared_system_memory_bytes", out.shared_system_memory_bytes);
    read_bool(gpu, "is_uma", out.is_uma);
    read_bool(gpu, "gpu_upload_heap_supported", out.gpu_upload_heap_supported);
    read_str(gpu, "adapter_description", out.adapter_description);
    read_str(gpu, "recommended_profile", out.recommended_profile);
    append_str_array(gpu, "warnings", out.warnings);
    append_str_array(gpu, "errors", out.errors);

    read_str(agility, "feature_tier", out.agility_feature_tier);
    append_str_array(agility, "warnings", out.warnings);
    append_str_array(agility, "errors", out.errors);

    read_u64(os_mem, "commit_headroom_bytes", out.commit_headroom_bytes);
    read_bool(os_mem, "pagefile_warning", out.pagefile_warning);
    append_str_array(os_mem, "warnings", out.warnings);
    append_str_array(os_mem, "errors", out.errors);

    read_bool(tdr, "tdr_warning", out.tdr_warning);
    append_str_array(tdr, "warnings", out.warnings);
    append_str_array(tdr, "errors", out.errors);

    read_bool(summary, "overall_pass", out.overall_pass);
    read_bool(summary, "has_warnings", out.has_warnings);
    read_bool(summary, "has_errors", out.has_errors);

    out.valid = true;
    return true;
}

bool ParseWarmupSummaryLine(
    std::string_view line,
    bool dry_run,
    WarmupSummary& out,
    std::string& named_failure_out) {
    out = WarmupSummary{};
    named_failure_out.clear();

    const std::size_t prefix_pos = line.find("[warmup] ");
    if (prefix_pos == std::string_view::npos) {
        named_failure_out = "warmup-malformed: missing [warmup] prefix";
        return false;
    }

    std::string rest(line.substr(prefix_pos + 9));
    std::istringstream iss(rest);
    std::string token;
    std::unordered_map<std::string, std::string> kv;
    while (iss >> token) {
        const std::size_t eq = token.find('=');
        if (eq == std::string::npos || eq == 0) {
            named_failure_out = "warmup-malformed: invalid token '" + token + "'";
            return false;
        }
        kv[token.substr(0, eq)] = token.substr(eq + 1);
    }

    static const char* const kRequiredKeys[] = {
        "dir", "shard", "entries", "unique", "warmed", "failed", "skipped_bad",
        "deferred", "deferred_bytes", "preload_stop", "no_blob", "shaders",
        "bytes", "slow", "elapsed_ms"
    };
    for (const char* req : kRequiredKeys) {
        if (kv.find(req) == kv.end()) {
            named_failure_out = std::string("warmup-malformed: missing key '") + req + "'";
            return false;
        }
    }

    out.dir = kv["dir"];
    out.shard = kv["shard"];
    out.preload_stop = kv["preload_stop"];

    auto req_u64 = [&](const char* key, std::uint64_t& dst) -> bool {
        if (!ParseUint64Strict(kv[key], dst)) {
            named_failure_out = std::string("warmup-malformed: invalid integer for '") + key + "'";
            return false;
        }
        return true;
    };

    if (!req_u64("entries", out.entries) ||
        !req_u64("unique", out.unique) ||
        !req_u64("warmed", out.warmed) ||
        !req_u64("failed", out.failed) ||
        !req_u64("skipped_bad", out.skipped_bad) ||
        !req_u64("deferred", out.deferred) ||
        !req_u64("deferred_bytes", out.deferred_bytes) ||
        !req_u64("no_blob", out.no_blob) ||
        !req_u64("shaders", out.shaders) ||
        !req_u64("bytes", out.bytes) ||
        !req_u64("slow", out.slow) ||
        !req_u64("elapsed_ms", out.elapsed_ms)) {
        return false;
    }

    if (out.failed > 0) {
        named_failure_out = "warmup-failed";
        return false;
    }
    if (!dry_run && out.entries > 0 && out.warmed == 0) {
        named_failure_out = "warmup-no-progress";
        return false;
    }
    return true;
}

RedactionContext CaptureRedactionContext() {
    RedactionContext ctx;
#if defined(_WIN32)
    ctx.user_name = GetEnvVarSafe("USERNAME");
    ctx.machine_name = GetEnvVarSafe("COMPUTERNAME");
    ctx.profile_dir = GetEnvVarSafe("USERPROFILE");
#else
    ctx.user_name = GetEnvVarSafe("USER");
    ctx.machine_name = GetEnvVarSafe("HOSTNAME");
    ctx.profile_dir = GetEnvVarSafe("HOME");
#endif
    return ctx;
}

std::string RedactSensitiveText(std::string_view text, const RedactionContext& ctx) {
    std::string out(text);
    if (!ctx.profile_dir.empty()) {
        out = ReplaceAllCaseInsensitive(out, ctx.profile_dir, "<USERPROFILE>");
    }
    if (!ctx.machine_name.empty()) {
        out = ReplaceAllCaseInsensitive(out, ctx.machine_name, "<HOST>");
    }
    if (!ctx.user_name.empty()) {
        out = ReplaceAllCaseInsensitive(out, ctx.user_name, "<USER>");
    }
    return out;
}

bool ExportDiagnosticsBundle(
    const std::filesystem::path& data_root,
    const LauncherConfig& cfg,
    const std::vector<LogEntry>& recent_logs,
    const std::string& doctor_json,
    std::filesystem::path& out_bundle_dir,
    std::string& error_out) {
    error_out.clear();
    const std::filesystem::path base = data_root.empty() ? DefaultLauncherDataDir() : data_root;
    const std::filesystem::path diag_root = base / "diagnostics";
    out_bundle_dir = diag_root / ("lilith-diagnostics-" + CurrentUtcTimestampCompact());

    std::error_code ec;
    std::filesystem::create_directories(out_bundle_dir, ec);
    if (ec) {
        error_out = "Cannot create diagnostics directory: " + ec.message();
        return false;
    }

    const RedactionContext ctx = CaptureRedactionContext();

    {
        std::string err;
        const std::string redacted_cfg = RedactSensitiveText(SerializeConfig(cfg), ctx);
        if (!AtomicWriteFile(out_bundle_dir / "lilith_config.redacted.json", redacted_cfg, err)) {
            error_out = err;
            return false;
        }
    }

    {
        std::ostringstream log_ss;
        for (const auto& entry : recent_logs) {
            log_ss << "[" << LogSignalTag(entry.signal) << "][" << entry.source << "] "
                   << RedactSensitiveText(entry.text, ctx) << "\n";
        }
        std::string err;
        if (!AtomicWriteFile(out_bundle_dir / "lilith_session.redacted.log", log_ss.str(), err)) {
            error_out = err;
            return false;
        }
    }

    if (!doctor_json.empty()) {
        std::string err;
        const std::string redacted_doc = RedactSensitiveText(doctor_json, ctx);
        if (!AtomicWriteFile(out_bundle_dir / "doctor_report.redacted.json", redacted_doc, err)) {
            error_out = err;
            return false;
        }
    }

    return true;
}

const char* RunOutcomeName(RunOutcome outcome) {
    switch (outcome) {
        case RunOutcome::kRunning: return "running";
        case RunOutcome::kClean: return "clean";
        case RunOutcome::kCrashed: return "crashed";
        case RunOutcome::kStoppedByUser: return "stopped_by_user";
        case RunOutcome::kFailedToStart: return "unrecorded";
    }
    return "unrecorded";
}

ChildProcessRunner::~ChildProcessRunner() {
    if (IsRunning()) {
        RequestStop(500);
    }
    JoinThreads();
}

void ChildProcessRunner::JoinThreads() {
    if (wait_thread_.joinable()) {
        wait_thread_.join();
    }
#if defined(_WIN32)
    if (process_handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(process_handle_));
        process_handle_ = nullptr;
    }
    if (job_handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(job_handle_));
        job_handle_ = nullptr;
    }
    process_id_ = 0;
#else
    child_pid_ = -1;
#endif
}

bool ChildProcessRunner::Start(
    const StageCommand& cmd,
    const EnvBuildResult& env_res,
    const std::filesystem::path& logs_dir,
    BoundedLogBuffer& log_buffer,
    bool dry_run_warmup,
    std::string& error_out) {
    error_out.clear();
    if (IsRunning()) {
        error_out = "A child process is already running.";
        return false;
    }
    JoinThreads();

    std::error_code ec;
    const std::filesystem::path effective_logs_dir =
        logs_dir.empty() ? (DefaultLauncherDataDir() / "logs") : logs_dir;
    std::filesystem::create_directories(effective_logs_dir, ec);
    if (ec) {
        error_out = "Cannot create logs directory: " + ec.message();
        return false;
    }

    const bool is_safe_mode_cmd =
        std::find(cmd.args.begin(), cmd.args.end(), "--safe-mode") != cmd.args.end();
    log_path_ = effective_logs_dir /
                ("lilith-" + std::string(LaunchStageName(cmd.stage)) +
                 (is_safe_mode_cmd ? "-safemode-" : "-") +
                 CurrentUtcTimestampCompact() + ".log");
    stage_ = cmd.stage;
    dry_run_warmup_ = dry_run_warmup;
    stop_requested_.store(false);
    result_ = RunResult{};
    result_.log_path = log_path_;

#if defined(_WIN32)
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
        error_out = "CreateJobObjectW failed (Win32 error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
        CloseHandle(job);
        error_out = "SetInformationJobObject failed (Win32 error " + std::to_string(GetLastError()) + ")";
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE stdout_r = nullptr;
    HANDLE stdout_w = nullptr;
    HANDLE stderr_r = nullptr;
    HANDLE stderr_w = nullptr;
    if (!CreatePipe(&stdout_r, &stdout_w, &sa, 0) ||
        !CreatePipe(&stderr_r, &stderr_w, &sa, 0)) {
        if (stdout_r) CloseHandle(stdout_r);
        if (stdout_w) CloseHandle(stdout_w);
        if (stderr_r) CloseHandle(stderr_r);
        if (stderr_w) CloseHandle(stderr_w);
        CloseHandle(job);
        error_out = "CreatePipe failed";
        return false;
    }
    SetHandleInformation(stdout_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(stderr_r, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul_in != INVALID_HANDLE_VALUE ? nul_in : nullptr;
    si.hStdOutput = stdout_w;
    si.hStdError = stderr_w;

    std::wstring cmdline_w = Utf8ToWide(cmd.command_line);
    std::wstring env_block = BuildWindowsEnvBlock(env_res.env);

    DWORD creation_flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED;
    creation_flags |= (cmd.below_normal_priority ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        nullptr,
        cmdline_w.data(),
        nullptr,
        nullptr,
        TRUE,
        creation_flags,
        env_block.data(),
        nullptr,
        &si,
        &pi);

    CloseHandle(stdout_w);
    CloseHandle(stderr_w);
    if (nul_in != INVALID_HANDLE_VALUE) {
        CloseHandle(nul_in);
    }

    if (!ok) {
        const DWORD err = GetLastError();
        CloseHandle(stdout_r);
        CloseHandle(stderr_r);
        CloseHandle(job);
        error_out = "CreateProcessW failed (Win32 error " + std::to_string(err) + ") for: " + cmd.command_line;
        return false;
    }

    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    job_handle_ = job;
    process_handle_ = pi.hProcess;
    process_id_ = pi.dwProcessId;
    running_.store(true);

    log_buffer.Push(LogSignal::kStage, "lilith",
                    std::string("Started stage '") + LaunchStageName(cmd.stage) + "' -> " + cmd.command_line);

    wait_thread_ = std::thread([this, stdout_r, stderr_r, &log_buffer]() {
        std::mutex file_mutex;
        std::ofstream log_file(log_path_, std::ios::binary | std::ios::trunc);
        if (log_file.is_open()) {
            log_file << "[lilith] stage=" << LaunchStageName(stage_) << " started_utc="
                     << CurrentUtcTimestampIso() << "\n";
        }

        auto pump_pipe = [&](HANDLE pipe, LogSignal sig, const char* src_name) {
            std::string pending;
            char buf[4096];
            DWORD read_bytes = 0;
            bool draining_long_line = false;

            auto emit_line = [&](std::string_view line) {
                log_buffer.PushRawLine(sig, src_name, line);
                {
                    std::lock_guard<std::mutex> lock(file_mutex);
                    if (log_file.is_open()) {
                        log_file << "[" << src_name << "] " << line << "\n";
                    }
                }
                if (stage_ == LaunchStage::kWarmup && line.find("[warmup] ") != std::string_view::npos) {
                    WarmupSummary ws;
                    std::string wf;
                    const bool ok_parse = ParseWarmupSummaryLine(line, dry_run_warmup_, ws, wf);
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    result_.has_warmup_summary = true;
                    result_.warmup_summary = ws;
                    if (!ok_parse && result_.named_failure.empty()) {
                        result_.named_failure = wf;
                    }
                }
            };

            while (ReadFile(pipe, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0) {
                for (DWORD i = 0; i < read_bytes; ++i) {
                    const char ch = buf[i];
                    if (ch == '\n') {
                        if (draining_long_line) {
                            emit_line(pending + " ... [truncated]");
                            pending.clear();
                            draining_long_line = false;
                        } else {
                            if (!pending.empty() && pending.back() == '\r') {
                                pending.pop_back();
                            }
                            emit_line(pending);
                            pending.clear();
                        }
                    } else if (!draining_long_line) {
                        if (pending.size() < kMaxLogLineBytes) {
                            pending.push_back(ch);
                        } else {
                            draining_long_line = true;
                        }
                    }
                }
            }
            if (!pending.empty()) {
                emit_line(draining_long_line ? (pending + " ... [truncated]") : pending);
            }
            CloseHandle(pipe);
        };

        std::thread t_out(pump_pipe, stdout_r, LogSignal::kStdout, "stdout");
        std::thread t_err(pump_pipe, stderr_r, LogSignal::kStderr, "stderr");

        WaitForSingleObject(static_cast<HANDLE>(process_handle_), INFINITE);
        DWORD exit_code = 1;
        GetExitCodeProcess(static_cast<HANDLE>(process_handle_), &exit_code);

        t_out.join();
        t_err.join();

        RunOutcome outcome = RunOutcome::kCrashed;
        if (stop_requested_.load()) {
            outcome = RunOutcome::kStoppedByUser;
        } else if (exit_code == 0) {
            outcome = RunOutcome::kClean;
        }

        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (stage_ == LaunchStage::kWarmup && outcome == RunOutcome::kClean &&
                !result_.has_warmup_summary && result_.named_failure.empty()) {
                result_.named_failure = "warmup-malformed: missing [warmup] summary line";
                outcome = RunOutcome::kCrashed;
            } else if (stage_ == LaunchStage::kWarmup && !result_.named_failure.empty()) {
                outcome = RunOutcome::kCrashed;
            }
            result_.exit_code = static_cast<int>(exit_code);
            result_.outcome = outcome;
            result_.finished = true;
        }

        {
            std::lock_guard<std::mutex> lock(file_mutex);
            if (log_file.is_open()) {
                log_file << "[lilith] exit_code=" << exit_code
                         << " outcome=" << RunOutcomeName(outcome) << "\n";
                log_file.flush();
            }
        }

        log_buffer.Push(
            outcome == RunOutcome::kClean ? LogSignal::kPass : LogSignal::kFail,
            "lilith",
            "Process exited with code " + std::to_string(exit_code) +
                " (" + RunOutcomeName(outcome) + ")");
        running_.store(false);
    });

    return true;
#else
    (void)env_res;
    (void)log_buffer;
    error_out = "Async ChildProcessRunner is only implemented for Windows in this build.";
    return false;
#endif
}

bool ChildProcessRunner::IsRunning() const {
    return running_.load();
}

void ChildProcessRunner::RequestStop(std::uint32_t grace_ms) {
    if (!IsRunning()) {
        return;
    }
    stop_requested_.store(true);
#if defined(_WIN32)
    if (process_id_ != 0) {
        EnumCloseData data{process_id_};
        EnumWindows(PostCloseToPidWindows, reinterpret_cast<LPARAM>(&data));
    }
    if (process_handle_ != nullptr) {
        const DWORD wait_res = WaitForSingleObject(static_cast<HANDLE>(process_handle_), grace_ms);
        if (wait_res != WAIT_OBJECT_0 && job_handle_ != nullptr) {
            TerminateJobObject(static_cast<HANDLE>(job_handle_), 1);
        }
    }
#else
    (void)grace_ms;
#endif
}

bool ChildProcessRunner::WaitForExit(RunResult& out) {
    JoinThreads();
    std::lock_guard<std::mutex> lock(state_mutex_);
    out = result_;
    return result_.finished;
}

bool ChildProcessRunner::PollResult(RunResult& out) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    out = result_;
    return result_.finished;
}

bool RunCommandCapture(
    const StageCommand& cmd,
    const EnvBuildResult& env_res,
    std::string& stdout_out,
    std::string& stderr_out,
    int& exit_code_out,
    std::string& error_out) {
    stdout_out.clear();
    stderr_out.clear();
    exit_code_out = -1;
    error_out.clear();

#if defined(_WIN32)
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE stdout_r = nullptr;
    HANDLE stdout_w = nullptr;
    HANDLE stderr_r = nullptr;
    HANDLE stderr_w = nullptr;
    if (!CreatePipe(&stdout_r, &stdout_w, &sa, 0) ||
        !CreatePipe(&stderr_r, &stderr_w, &sa, 0)) {
        if (stdout_r) CloseHandle(stdout_r);
        if (stdout_w) CloseHandle(stdout_w);
        if (stderr_r) CloseHandle(stderr_r);
        if (stderr_w) CloseHandle(stderr_w);
        error_out = "CreatePipe failed";
        return false;
    }
    SetHandleInformation(stdout_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(stderr_r, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul_in != INVALID_HANDLE_VALUE ? nul_in : nullptr;
    si.hStdOutput = stdout_w;
    si.hStdError = stderr_w;

    std::wstring cmdline_w = Utf8ToWide(cmd.command_line);
    std::wstring env_block = BuildWindowsEnvBlock(env_res.env);

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        nullptr,
        cmdline_w.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
        env_block.data(),
        nullptr,
        &si,
        &pi);

    CloseHandle(stdout_w);
    CloseHandle(stderr_w);
    if (nul_in != INVALID_HANDLE_VALUE) {
        CloseHandle(nul_in);
    }

    if (!ok) {
        const DWORD err = GetLastError();
        CloseHandle(stdout_r);
        CloseHandle(stderr_r);
        error_out = "CreateProcessW failed (Win32 error " + std::to_string(err) + ")";
        return false;
    }

    auto read_all = [](HANDLE pipe, std::string& dst) {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(pipe, buf, sizeof(buf), &n, nullptr) && n > 0) {
            dst.append(buf, n);
        }
        CloseHandle(pipe);
    };

    std::thread t1(read_all, stdout_r, std::ref(stdout_out));
    std::thread t2(read_all, stderr_r, std::ref(stderr_out));

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    exit_code_out = static_cast<int>(code);

    t1.join();
    t2.join();
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#else
    (void)cmd;
    (void)env_res;
    error_out = "RunCommandCapture is only implemented for Windows in this build.";
    return false;
#endif
}

std::string CurrentUtcTimestampCompact() {
    const std::time_t now = std::time(nullptr);
    std::tm utc_tm{};
#if defined(_WIN32)
    gmtime_s(&utc_tm, &now);
#else
    gmtime_r(&now, &utc_tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%dT%H%M%SZ", &utc_tm);
    return std::string(buf);
}

std::string CurrentUtcTimestampIso() {
    const std::time_t now = std::time(nullptr);
    std::tm utc_tm{};
#if defined(_WIN32)
    gmtime_s(&utc_tm, &now);
#else
    gmtime_r(&now, &utc_tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm);
    return std::string(buf);
}

}  // namespace lilith
