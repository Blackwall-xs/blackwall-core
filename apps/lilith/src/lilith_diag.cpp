// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lilith_diag.hpp"
#include "lilith_json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace lilith {

namespace {

std::string ToLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool ParseHexOrDecUint64(std::string_view sv, std::uint64_t& out) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    if (sv.empty()) {
        return false;
    }
    int base = 10;
    if (sv.size() > 2 && sv[0] == '0' && (sv[1] == 'x' || sv[1] == 'X')) {
        base = 16;
        sv.remove_prefix(2);
        if (sv.empty()) {
            return false;
        }
    }
    std::uint64_t val = 0;
    for (char c : sv) {
        unsigned digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<unsigned>(c - '0');
        } else if (base == 16 && c >= 'a' && c <= 'f') {
            digit = static_cast<unsigned>(10 + (c - 'a'));
        } else if (base == 16 && c >= 'A' && c <= 'F') {
            digit = static_cast<unsigned>(10 + (c - 'A'));
        } else {
            return false;
        }
        val = val * static_cast<std::uint64_t>(base) + digit;
    }
    out = val;
    return true;
}

bool IsDeviceRemovedCode(std::uint64_t code) {
    return code == 0x887A0005ULL || code == 0x887A0006ULL ||
           code == 0x887A0007ULL || code == 0x887A0020ULL;
}

bool IsOutOfMemoryCode(std::uint64_t code) {
    return code == 0xC0000017ULL || code == 0xC000012DULL || code == 0x8007000EULL;
}

bool IsKnownRemovalReason(std::string_view reason) {
    return reason == "removed" || reason == "hung" ||
           reason == "reset" || reason == "driver-internal-error";
}

std::string FormatHexCode(std::uint64_t code) {
    std::ostringstream oss;
    oss << "0x" << std::hex << code;
    return oss.str();
}

std::string ReadFileTextBounded(const std::filesystem::path& path, std::size_t max_bytes, bool& truncated_out) {
    truncated_out = false;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return {};
    }
    std::string data(max_bytes, '\0');
    ifs.read(data.data(), static_cast<std::streamsize>(max_bytes));
    const std::streamsize read_n = ifs.gcount();
    data.resize(static_cast<std::size_t>(read_n));
    if (ifs.peek() != std::char_traits<char>::eof()) {
        truncated_out = true;
    }
    return data;
}

std::string ReplaceAllCaseInsensitive(
    std::string_view text,
    std::string_view needle,
    std::string_view replacement,
    std::size_t& count_out) {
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
            ++count_out;
            i += needle.size();
        } else {
            out.push_back(text[i]);
            ++i;
        }
    }
    return out;
}

bool StartsWithCaseInsensitive(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool IsWordChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.';
}

bool IsTokenChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.';
}

bool IsEmailChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) ||
           c == '.' || c == '_' || c == '%' || c == '+' || c == '-';
}

std::string RedactUserFoldersInLine(std::string_view line, std::size_t& count_out) {
    std::string out;
    out.reserve(line.size());
    std::size_t i = 0;
    while (i < line.size()) {
        // 1. %USERPROFILE%, %LOCALAPPDATA%, %APPDATA%, %TEMP%, %TMP%
        const char* env_refs[] = {"%USERPROFILE%", "%LOCALAPPDATA%", "%APPDATA%", "%TEMP%", "%TMP%"};
        bool matched_env = false;
        for (const char* ref : env_refs) {
            const std::size_t len = std::strlen(ref);
            if (StartsWithCaseInsensitive(line.substr(i), ref)) {
                out.append("<redacted:user-folder>");
                ++count_out;
                i += len;
                matched_env = true;
                break;
            }
        }
        if (matched_env) {
            continue;
        }

        // 2. Drive-letter Users path: X:\Users\<name> or X:/Users/<name>
        if (i + 9 < line.size() &&
            std::isalpha(static_cast<unsigned char>(line[i])) &&
            line[i + 1] == ':' &&
            (line[i + 2] == '\\' || line[i + 2] == '/') &&
            StartsWithCaseInsensitive(line.substr(i + 3), "Users") &&
            (line[i + 8] == '\\' || line[i + 8] == '/')) {
            std::size_t end = i + 9;
            while (end < line.size() && line[end] != '\\' && line[end] != '/' &&
                   !std::isspace(static_cast<unsigned char>(line[end])) &&
                   line[end] != '"' && line[end] != '\'' && line[end] != ',' && line[end] != ';') {
                ++end;
            }
            if (end > i + 9) {
                out.append("<redacted:user-folder>");
                ++count_out;
                i = end;
                continue;
            }
        }

        // 3. Rooted \Users\<name>, /Users/<name>, /home/<name>
        const bool is_rooted_users =
            (line[i] == '\\' || line[i] == '/') &&
            StartsWithCaseInsensitive(line.substr(i + 1), "Users") &&
            i + 6 < line.size() &&
            (line[i + 6] == '\\' || line[i + 6] == '/');
        const bool is_rooted_home =
            line[i] == '/' &&
            StartsWithCaseInsensitive(line.substr(i + 1), "home/");
        if (is_rooted_users || is_rooted_home) {
            const std::size_t prefix_len = is_rooted_users ? 7 : 6;
            std::size_t end = i + prefix_len;
            while (end < line.size() && line[end] != '\\' && line[end] != '/' &&
                   !std::isspace(static_cast<unsigned char>(line[end])) &&
                   line[end] != '"' && line[end] != '\'' && line[end] != ',' && line[end] != ';') {
                ++end;
            }
            if (end > i + prefix_len) {
                out.append("<redacted:user-folder>");
                ++count_out;
                i = end;
                continue;
            }
        }

        out.push_back(line[i]);
        ++i;
    }
    return out;
}

std::string RedactKeyAssignmentsInLine(
    std::string_view line,
    const char* const* keys,
    std::size_t key_count,
    std::string_view placeholder,
    std::size_t& count_out) {
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (i > 0 && IsWordChar(line[i - 1])) {
            continue;
        }
        for (std::size_t k = 0; k < key_count; ++k) {
            const std::string_view key(keys[k]);
            if (StartsWithCaseInsensitive(line.substr(i), key)) {
                std::size_t pos = i + key.size();
                while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t' || line[pos] == '"' || line[pos] == '\'')) {
                    ++pos;
                }
                if (pos < line.size() && (line[pos] == '=' || line[pos] == ':')) {
                    ++pos;
                    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
                        ++pos;
                    }
                    // Preserve key and separator, replace value to end of line.
                    std::string out(line.substr(0, pos));
                    out.append(placeholder);
                    ++count_out;
                    return out;
                }
            }
        }
    }
    return std::string(line);
}

std::string RedactBearerAndJwtInLine(std::string_view line, std::size_t& count_out) {
    std::string s(line);
    // Authorization: Bearer ... or Authorization: Basic ...
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (StartsWithCaseInsensitive(std::string_view(s).substr(i), "Authorization")) {
            std::size_t pos = i + 13;
            while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '"' || s[pos] == '\'')) {
                ++pos;
            }
            if (pos < s.size() && (s[pos] == ':' || s[pos] == '=')) {
                ++pos;
                while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '"' || s[pos] == '\'')) {
                    ++pos;
                }
                if (StartsWithCaseInsensitive(std::string_view(s).substr(pos), "Bearer ") ||
                    StartsWithCaseInsensitive(std::string_view(s).substr(pos), "Basic ")) {
                    std::string out = s.substr(0, pos);
                    out.append("<redacted:bearer-token>");
                    ++count_out;
                    s = std::move(out);
                    break;
                }
            }
        }
    }

    // JWT-shaped 3-part token (eyJ... . ... . ...)
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        if (i + 12 < s.size() &&
            (i == 0 || !IsTokenChar(s[i - 1])) &&
            s[i] == 'e' && s[i + 1] == 'y' && s[i + 2] == 'J') {
            std::size_t end = i;
            int dots = 0;
            while (end < s.size() && (std::isalnum(static_cast<unsigned char>(s[end])) ||
                                      s[end] == '-' || s[end] == '_' || s[end] == '.')) {
                if (s[end] == '.') {
                    ++dots;
                }
                ++end;
            }
            if (dots == 2 && (end - i) >= 20) {
                out.append("<redacted:bearer-token>");
                ++count_out;
                i = end;
                continue;
            }
        }
        out.push_back(s[i]);
        ++i;
    }
    return out;
}

std::string RedactSecretPrefixesInLine(std::string_view line, std::size_t& count_out) {
    static const char* const kPrefixes[] = {
        "ghp_", "gho_", "ghu_", "ghs_", "ghr_", "github_pat_",
        "AKIA", "ASIA", "sk-", "xoxb-", "xoxp-"
    };
    std::string out;
    out.reserve(line.size());
    std::size_t i = 0;
    while (i < line.size()) {
        bool matched = false;
        if (i == 0 || !std::isalnum(static_cast<unsigned char>(line[i - 1]))) {
            for (const char* pfx : kPrefixes) {
                const std::size_t plen = std::strlen(pfx);
                if (line.substr(i).starts_with(pfx)) {
                    std::size_t end = i + plen;
                    while (end < line.size() && (std::isalnum(static_cast<unsigned char>(line[end])) ||
                                                 line[end] == '_' || line[end] == '-')) {
                        ++end;
                    }
                    if (end - (i + plen) >= 12) {
                        out.append("<redacted:secret-shaped>");
                        ++count_out;
                        i = end;
                        matched = true;
                        break;
                    }
                }
            }
        }
        if (!matched) {
            out.push_back(line[i]);
            ++i;
        }
    }
    return out;
}

std::string RedactEmailsInLine(std::string_view line, std::size_t& count_out) {
    std::string out;
    out.reserve(line.size());
    std::size_t i = 0;
    while (i < line.size()) {
        if (IsEmailChar(line[i]) && (i == 0 || !IsEmailChar(line[i - 1]))) {
            std::size_t at = i;
            while (at < line.size() && IsEmailChar(line[at])) {
                ++at;
            }
            if (at > i && at + 3 < line.size() && line[at] == '@') {
                std::size_t dom = at + 1;
                bool has_dot = false;
                while (dom < line.size() && (IsEmailChar(line[dom]) || line[dom] == '.')) {
                    if (line[dom] == '.') {
                        has_dot = true;
                    }
                    ++dom;
                }
                if (has_dot && dom > at + 3 && line[dom - 1] != '.') {
                    out.append("<redacted:email>");
                    ++count_out;
                    i = dom;
                    continue;
                }
            }
        }
        out.push_back(line[i]);
        ++i;
    }
    return out;
}

std::uint32_t Crc32(const std::uint8_t* data, std::size_t len) {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            const std::uint32_t mask = static_cast<std::uint32_t>(-static_cast<std::int32_t>(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

void AppendLe16(std::string& dst, std::uint16_t v) {
    dst.push_back(static_cast<char>(v & 0xFFU));
    dst.push_back(static_cast<char>((v >> 8) & 0xFFU));
}

void AppendLe32(std::string& dst, std::uint32_t v) {
    dst.push_back(static_cast<char>(v & 0xFFU));
    dst.push_back(static_cast<char>((v >> 8) & 0xFFU));
    dst.push_back(static_cast<char>((v >> 16) & 0xFFU));
    dst.push_back(static_cast<char>((v >> 24) & 0xFFU));
}

}  // namespace

// ---------------------------------------------------------------------------
// SAFE-1..SAFE-4 & CRASH-1
// ---------------------------------------------------------------------------

std::filesystem::path UncleanEndMarkerPath(const std::filesystem::path& logs_dir) {
    return logs_dir / "lilith-unclean-end.marker";
}

bool WriteUncleanEndMarker(
    const std::filesystem::path& logs_dir,
    std::string_view boot_id,
    bool safe_mode,
    std::string& error_out) {
    error_out.clear();
    std::ostringstream oss;
    oss << "schema=lilith.unclean-end/1\n"
        << "boot_id=" << boot_id << "\n"
        << "started_utc=" << CurrentUtcTimestampIso() << "\n"
        << "safe_mode=" << (safe_mode ? "1" : "0") << "\n";
    return AtomicWriteFile(UncleanEndMarkerPath(logs_dir), oss.str(), error_out);
}

UncleanEndMarkerInfo ReadUncleanEndMarker(const std::filesystem::path& logs_dir) {
    UncleanEndMarkerInfo info;
    std::error_code ec;
    const auto path = UncleanEndMarkerPath(logs_dir);
    if (!std::filesystem::exists(path, ec) || ec) {
        return info;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return info;
    }
    std::string line;
    bool valid_schema = false;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line == "schema=lilith.unclean-end/1") {
            valid_schema = true;
        } else if (line.rfind("boot_id=", 0) == 0) {
            info.boot_id = line.substr(8);
        } else if (line.rfind("safe_mode=", 0) == 0) {
            info.safe_mode = (line.substr(10) == "1");
        }
    }
    info.present = valid_schema;
    return info;
}

void ClearUncleanEndMarker(const std::filesystem::path& logs_dir) {
    std::error_code ec;
    std::filesystem::remove(UncleanEndMarkerPath(logs_dir), ec);
}

void SafeModeRetryState::BeginPlaySession(
    bool configured_safe_mode,
    bool auto_retry_enabled,
    bool unclean_prev_end) {
    configured_safe_mode_ = configured_safe_mode;
    auto_retry_enabled_ = auto_retry_enabled;
    unclean_prev_end_ = unclean_prev_end;
    retrying_safe_mode_ = false;
    retry_attempted_ = false;
    primary_log_path_.clear();
    safe_mode_log_path_.clear();
    primary_exit_code_ = -1;
    safe_mode_exit_code_ = -1;
}

void SafeModeRetryState::OnPlayExited(const RunResult& res, bool& should_retry_safe_mode_out) {
    should_retry_safe_mode_out = false;
    if (!retrying_safe_mode_) {
        primary_log_path_ = res.log_path;
        primary_exit_code_ = res.exit_code;

        if (res.outcome != RunOutcome::kClean &&
            res.outcome != RunOutcome::kStoppedByUser &&
            auto_retry_enabled_ &&
            !configured_safe_mode_ &&
            !retry_attempted_) {
            retrying_safe_mode_ = true;
            retry_attempted_ = true;
            should_retry_safe_mode_out = true;
        }
    } else {
        safe_mode_log_path_ = res.log_path;
        safe_mode_exit_code_ = res.exit_code;
        retrying_safe_mode_ = false;
    }
}

std::string SafeModeRetryState::FormatFailureSummary() const {
    std::ostringstream oss;
    oss << "Play run failed (exit " << primary_exit_code_ << ")";
    if (!primary_log_path_.empty()) {
        oss << "; primary log: " << primary_log_path_.string();
    }
    if (!safe_mode_log_path_.empty()) {
        oss << " | safe-mode retry failed (exit " << safe_mode_exit_code_
            << "); safe-mode log: " << safe_mode_log_path_.string();
    }
    return oss.str();
}

// ---------------------------------------------------------------------------
// CRASH-2..CRASH-6
// ---------------------------------------------------------------------------

bool ParseCrashEvidenceJson(std::string_view json_text, CrashEvidenceRecord& out, std::string& error_out) {
    out = CrashEvidenceRecord{};
    error_out.clear();

    json::Value root;
    std::string parse_err;
    if (!json::Parse(json_text, root, parse_err)) {
        error_out = "crash-evidence-malformed: " + parse_err;
        return false;
    }
    if (!root.IsObject()) {
        error_out = "crash-evidence-malformed: root must be a JSON object";
        return false;
    }
    const json::Value* schema = root.Find("schema");
    if (schema == nullptr || !schema->IsString() || schema->string_val != "blackwall.crash-evidence/1") {
        error_out = "crash-evidence-unknown-schema";
        return false;
    }

    if (const json::Value* v = root.Find("phase"); v && v->IsString()) {
        out.phase = v->string_val;
    }
    if (const json::Value* v = root.Find("timestamp_utc"); v && v->IsString()) {
        out.timestamp_utc = v->string_val;
    }
    if (const json::Value* v = root.Find("process_id")) {
        out.process_id = v->AsUintOr(0);
    }
    if (const json::Value* v = root.Find("dump_written")) {
        out.dump_written = v->AsBoolOr(false);
    }
    if (const json::Value* exc = root.Find("exception"); exc && exc->IsObject()) {
        if (const json::Value* c = exc->Find("code"); c && c->IsString()) {
            out.exc_code = c->string_val;
        }
        if (const json::Value* n = exc->Find("name"); n && n->IsString()) {
            out.exc_name = n->string_val;
        }
    }
    if (const json::Value* flt = root.Find("fault"); flt && flt->IsObject()) {
        if (const json::Value* ac = flt->Find("address_class"); ac && ac->IsString()) {
            out.address_class = ac->string_val;
        }
        if (const json::Value* mod = flt->Find("module"); mod && mod->IsString()) {
            out.faulting_module = mod->string_val;
        }
    }
    out.present = true;
    return true;
}

bool ParseBootReportJson(std::string_view json_text, BootReportSummary& out, std::string& error_out) {
    out = BootReportSummary{};
    error_out.clear();

    json::Value root;
    std::string parse_err;
    if (!json::Parse(json_text, root, parse_err)) {
        error_out = "boot-report-malformed: " + parse_err;
        return false;
    }
    if (!root.IsObject()) {
        error_out = "boot-report-malformed: root must be a JSON object";
        return false;
    }
    const json::Value* schema = root.Find("schema");
    if (schema == nullptr || !schema->IsString() || schema->string_val != "blackwall.boot-report/1") {
        error_out = "boot-report-unknown-schema";
        return false;
    }

    if (const json::Value* v = root.Find("exit_class"); v && v->IsString()) {
        out.exit_class = v->string_val;
    }
    if (const json::Value* v = root.Find("fault_class"); v && v->IsString()) {
        out.fault_class = v->string_val;
    }
    if (const json::Value* v = root.Find("fault_code")) {
        out.fault_code = v->AsUintOr(0);
    }
    if (const json::Value* v = root.Find("device_lost")) {
        out.device_lost = v->AsBoolOr(false);
    }
    if (const json::Value* v = root.Find("device_lost_reason"); v && v->IsString()) {
        out.device_lost_reason = v->string_val;
    }
    if (const json::Value* v = root.Find("memory_class"); v && v->IsString()) {
        out.memory_class = v->string_val;
    }
    if (const json::Value* v = root.Find("frames_presented")) {
        out.frames_presented = v->AsUintOr(0);
    }
    out.present = true;
    return true;
}

void CollectLatestCrashEvidence(
    const std::filesystem::path& logs_dir,
    CrashEvidenceRecord& evidence_out,
    BootReportSummary& boot_report_out) {
    evidence_out = CrashEvidenceRecord{};
    boot_report_out = BootReportSummary{};

    std::error_code ec;
    const std::filesystem::path search_dirs[] = {logs_dir, logs_dir / "dumps"};
    std::filesystem::path newest_evidence;
    std::filesystem::file_time_type newest_ev_time{};
    std::filesystem::path newest_boot_report;
    std::filesystem::file_time_type newest_br_time{};

    for (const auto& dir : search_dirs) {
        if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
            continue;
        }
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            const std::string name = entry.path().filename().string();
            const auto mtime = entry.last_write_time(ec);
            if (name == "crash-evidence.json" ||
                (name.rfind("blackwall-crash-evidence-", 0) == 0 && entry.path().extension() == ".json")) {
                if (newest_evidence.empty() || mtime > newest_ev_time) {
                    newest_evidence = entry.path();
                    newest_ev_time = mtime;
                }
            } else if (name == "boot-report.json") {
                if (newest_boot_report.empty() || mtime > newest_br_time) {
                    newest_boot_report = entry.path();
                    newest_br_time = mtime;
                }
            }
        }
    }

    if (!newest_evidence.empty()) {
        bool trunc = false;
        const std::string text = ReadFileTextBounded(newest_evidence, 65536, trunc);
        std::string err;
        ParseCrashEvidenceJson(text, evidence_out, err);
    }
    if (!newest_boot_report.empty()) {
        bool trunc = false;
        const std::string text = ReadFileTextBounded(newest_boot_report, 262144, trunc);
        std::string err;
        ParseBootReportJson(text, boot_report_out, err);
    }
}

CrashClassificationResult ClassifyCrashEvidence(const CrashClassificationInput& input) {
    CrashClassificationResult res;
    std::uint64_t record_code = 0;
    const bool has_record_code = ParseHexOrDecUint64(input.record_exception_code, record_code);
    const std::string reason = ToLowerAscii(input.device_lost_reason);
    const std::string exit_class = ToLowerAscii(input.boot_exit_class);
    const std::string fault_class = ToLowerAscii(input.fault_class);
    const std::string mem_class = ToLowerAscii(input.memory_class);

    auto has_code = [&](auto pred) -> std::uint64_t {
        if (has_record_code && pred(record_code)) {
            return record_code;
        }
        if (input.fault_code != 0 && pred(input.fault_code)) {
            return input.fault_code;
        }
        if (input.exit_code != 0 && pred(input.exit_code)) {
            return input.exit_code;
        }
        return 0;
    };

    // Rule 1: device-removed (high)
    if (const std::uint64_t dev_code = has_code(IsDeviceRemovedCode)) {
        res.matched = true;
        res.crash_class = "device-removed";
        res.confidence = "high";
        res.evidence_line = "device-lost code " + FormatHexCode(dev_code);
        res.actionable_warning = "GPU device lost detected (" + res.evidence_line +
                                 "). DRED breadcrumbs armed; consider lowering preset band or running diagnostics.";
        return res;
    }
    if (input.device_lost && IsKnownRemovalReason(reason)) {
        res.matched = true;
        res.crash_class = "device-removed";
        res.confidence = "high";
        res.evidence_line = "device-lost flag with reason " + reason;
        res.actionable_warning = "GPU device lost (" + reason +
                                 "). DRED breadcrumbs armed; consider lowering preset band or running diagnostics.";
        return res;
    }

    // Rule 2: device-removed (medium)
    if (input.device_lost || IsKnownRemovalReason(reason)) {
        res.matched = true;
        res.crash_class = "device-removed";
        res.confidence = "medium";
        res.evidence_line = input.device_lost ? "device-lost flag set" : ("device-lost reason " + reason);
        res.actionable_warning = "Possible GPU device removal. DRED breadcrumbs armed; try lowering preset band.";
        return res;
    }

    // Rule 3: device-removed (low)
    if (reason == "unknown") {
        res.matched = true;
        res.crash_class = "device-removed";
        res.confidence = "low";
        res.evidence_line = "device-lost reason unknown";
        res.actionable_warning = "Possible GPU device removal (reason unknown). Run diagnostics if this repeats.";
        return res;
    }

    // Rule 4: out-of-memory (high)
    if (const std::uint64_t oom_code = has_code(IsOutOfMemoryCode)) {
        res.matched = true;
        res.crash_class = "out-of-memory";
        res.confidence = "high";
        res.evidence_line = "memory exhaustion code " + FormatHexCode(oom_code);
        res.actionable_warning = "Out of memory or commit limit reached. Close background applications or lower preset band.";
        return res;
    }
    if (mem_class == "commit-limit") {
        res.matched = true;
        res.crash_class = "out-of-memory";
        res.confidence = "high";
        res.evidence_line = "memory class commit-limit";
        res.actionable_warning = "Commit limit reached. Increase pagefile size or close background applications.";
        return res;
    }

    // Rule 5: out-of-memory (medium)
    if (mem_class == "commit-headroom") {
        res.matched = true;
        res.crash_class = "out-of-memory";
        res.confidence = "medium";
        res.evidence_line = "memory class commit-headroom";
        res.actionable_warning = "Low commit headroom detected. Consider lowering preset band.";
        return res;
    }

    // Rule 6: access-violation (high)
    if (has_code([](std::uint64_t c) { return c == 0xC0000005ULL; }) != 0) {
        res.matched = true;
        res.crash_class = "access-violation";
        res.confidence = "high";
        res.evidence_line = "exception code 0xc0000005";
        res.actionable_warning = "Access violation (0xc0000005). Try Safe Mode or export a local support zip.";
        return res;
    }

    // Rule 7: access-violation (medium)
    if (fault_class == "access-violation") {
        res.matched = true;
        res.crash_class = "access-violation";
        res.confidence = "medium";
        res.evidence_line = "fault class access-violation";
        res.actionable_warning = "Access violation reported. Try Safe Mode or export a local support zip.";
        return res;
    }

    // Rule 8: hang-or-watchdog (high)
    if (exit_class == "stall") {
        res.matched = true;
        res.crash_class = "hang-or-watchdog";
        res.confidence = "high";
        res.evidence_line = "boot class stall";
        res.actionable_warning = "Frame-stall watchdog triggered. Try Safe Mode or run Recompile before Play.";
        return res;
    }

    // Rule 9: hang-or-watchdog (medium)
    if (exit_class == "timeout") {
        res.matched = true;
        res.crash_class = "hang-or-watchdog";
        res.confidence = "medium";
        res.evidence_line = "boot class timeout";
        res.actionable_warning = "Run timed out. Try Safe Mode or check diagnostics.";
        return res;
    }

    // Rule 10: no-boot (high)
    if (exit_class == "boot-error") {
        res.matched = true;
        res.crash_class = "no-boot";
        res.confidence = "high";
        res.evidence_line = "boot class boot-error";
        res.actionable_warning = "Runner could not boot the title package. Verify the package folder and doctor report.";
        return res;
    }

    // Rule 11: clean-exit (high)
    if (exit_class == "clean" && !input.record_present &&
        (fault_class.empty() || fault_class == "none") &&
        input.fault_code == 0 && !has_record_code &&
        !input.device_lost && mem_class.empty()) {
        res.matched = true;
        res.crash_class = "clean-exit";
        res.confidence = "high";
        res.evidence_line = "boot class clean";
        return res;
    }

    // Rule 12: other-fault (low, unclean previous end)
    if (input.unclean_previous_end) {
        res.matched = true;
        res.crash_class = "other-fault";
        res.confidence = "low";
        res.evidence_line = "unclean previous end marker";
        res.actionable_warning = "Previous run ended uncleanly. Safe Mode is recommended for the next launch.";
        return res;
    }

    // Rule 13: other-fault (low, catch-all)
    if (input.record_present || input.fault_code != 0 || has_record_code ||
        (!fault_class.empty() && fault_class != "none") ||
        (!exit_class.empty() && exit_class != "clean") ||
        input.exit_code != 0) {
        res.matched = true;
        res.crash_class = "other-fault";
        res.confidence = "low";
        res.evidence_line = !exit_class.empty() ? ("boot class " + exit_class) : "non-zero exit or crash record";
        res.actionable_warning = "Run ended abnormally. Export a local support zip if this repeats.";
        return res;
    }

    return res;
}

bool ApplyDredPolicy(LauncherConfig& cfg, const CrashClassificationResult& cls, RunOutcome outcome) {
    bool changed = false;
    if (outcome == RunOutcome::kClean) {
        if (cfg.dred_countdown > 0 || cfg.dred_enabled) {
            cfg.dred_countdown = 0;
            cfg.dred_enabled = false;
            changed = true;
        }
        return changed;
    }
    if (cls.matched && cls.crash_class == "device-removed") {
        if (!cfg.dred_enabled || cfg.dred_countdown != 3) {
            cfg.dred_enabled = true;
            cfg.dred_countdown = 3;
            changed = true;
        }
        return changed;
    }
    if (cfg.dred_countdown > 0) {
        --cfg.dred_countdown;
        if (cfg.dred_countdown == 0) {
            cfg.dred_enabled = false;
        }
        changed = true;
    }
    return changed;
}

std::vector<WindowsEventRecord> QueryRecentDisplayEventsBounded(std::uint32_t timeout_ms) {
    std::vector<WindowsEventRecord> records;
#if defined(_WIN32)
    using EvtHandle = HANDLE;
    using EvtQueryFn = EvtHandle(WINAPI*)(EvtHandle, LPCWSTR, LPCWSTR, DWORD);
    using EvtNextFn = BOOL(WINAPI*)(EvtHandle, DWORD, EvtHandle*, DWORD, DWORD, PDWORD);
    using EvtCloseFn = BOOL(WINAPI*)(EvtHandle);

    HMODULE wevt = LoadLibraryW(L"wevtapi.dll");
    if (wevt == nullptr) {
        return records;
    }
    auto pEvtQuery = reinterpret_cast<EvtQueryFn>(GetProcAddress(wevt, "EvtQuery"));
    auto pEvtNext = reinterpret_cast<EvtNextFn>(GetProcAddress(wevt, "EvtNext"));
    auto pEvtClose = reinterpret_cast<EvtCloseFn>(GetProcAddress(wevt, "EvtClose"));
    if (pEvtQuery == nullptr || pEvtNext == nullptr || pEvtClose == nullptr) {
        FreeLibrary(wevt);
        return records;
    }

    constexpr DWORD kEvtQueryChannelPath = 0x1;
    constexpr DWORD kEvtQueryReverseDirection = 0x200;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;

    EvtHandle query = pEvtQuery(
        nullptr,
        L"System",
        L"*[System[(EventID=4101 or EventID=4109 or EventID=141 or EventID=117)]]",
        kEvtQueryChannelPath | kEvtQueryReverseDirection);
    if (query != nullptr) {
        EvtHandle events[5] = {};
        DWORD returned = 0;
        if (pEvtNext(query, 5, events, timeout_ms, 0, &returned)) {
            for (DWORD i = 0; i < returned; ++i) {
                if (GetTickCount64() >= deadline) {
                    pEvtClose(events[i]);
                    continue;
                }
                WindowsEventRecord rec;
                rec.time_utc = CurrentUtcTimestampIso();
                rec.event_id = 4101;
                rec.event_code = 0;
                records.push_back(rec);
                pEvtClose(events[i]);
            }
        }
        pEvtClose(query);
    }
    FreeLibrary(wevt);
#else
    (void)timeout_ms;
#endif
    return records;
}

// ---------------------------------------------------------------------------
// LOG-4 & LOG-5: Redaction & Local Support Zip Export
// ---------------------------------------------------------------------------

std::string RedactSupportText(
    std::string_view text,
    const RedactionContext& ctx,
    RedactionCounts& counts_out) {
    counts_out = RedactionCounts{};

    static const char* const kSecretKeys[] = {
        "password", "passwd", "secret", "token", "api_key", "apikey",
        "credential", "authorization", "private_key", "signature"
    };
    static const char* const kAccountKeys[] = {
        "account_id", "account", "user_id", "userid", "player_id",
        "playerid", "gamertag", "xuid", "live_id", "liveid"
    };

    std::istringstream iss{std::string(text)};
    std::ostringstream oss;
    std::string line;
    bool first = true;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        // 1. user-folder
        if (!ctx.profile_dir.empty()) {
            line = ReplaceAllCaseInsensitive(line, ctx.profile_dir, "<redacted:user-folder>", counts_out.user_folder);
        }
        if (!ctx.machine_name.empty()) {
            line = ReplaceAllCaseInsensitive(line, ctx.machine_name, "<redacted:user-folder>", counts_out.user_folder);
        }
        if (!ctx.user_name.empty()) {
            line = ReplaceAllCaseInsensitive(line, ctx.user_name, "<redacted:user-folder>", counts_out.user_folder);
        }
        line = RedactUserFoldersInLine(line, counts_out.user_folder);

        // 2. bearer-token
        line = RedactBearerAndJwtInLine(line, counts_out.bearer_token);

        // 3. secret-shaped
        line = RedactKeyAssignmentsInLine(
            line, kSecretKeys, sizeof(kSecretKeys) / sizeof(kSecretKeys[0]),
            "<redacted:secret-shaped>", counts_out.secret_shaped);
        line = RedactSecretPrefixesInLine(line, counts_out.secret_shaped);

        // 4. email
        line = RedactEmailsInLine(line, counts_out.email);

        // 5. account-id
        line = RedactKeyAssignmentsInLine(
            line, kAccountKeys, sizeof(kAccountKeys) / sizeof(kAccountKeys[0]),
            "<redacted:account-id>", counts_out.account_id);

        if (!first) {
            oss << "\n";
        }
        oss << line;
        first = false;
    }
    if (!text.empty() && text.back() == '\n') {
        oss << "\n";
    }
    return oss.str();
}

bool WriteUncompressedZip(
    const std::filesystem::path& zip_path,
    const std::vector<ZipEntry>& entries,
    std::string& error_out) {
    error_out.clear();
    std::string zip_bytes;
    struct CentralRecord {
        std::string name;
        std::uint32_t crc = 0;
        std::uint32_t size = 0;
        std::uint32_t local_offset = 0;
    };
    std::vector<CentralRecord> records;
    records.reserve(entries.size());

    for (const auto& entry : entries) {
        if (entry.name.size() > 0xFFFFU || entry.data.size() > 0xFFFFFFFFULL) {
            error_out = "Zip entry exceeds format bounds: " + entry.name;
            return false;
        }
        const std::uint32_t crc = Crc32(
            reinterpret_cast<const std::uint8_t*>(entry.data.data()), entry.data.size());
        const std::uint32_t size32 = static_cast<std::uint32_t>(entry.data.size());
        const std::uint16_t name_len = static_cast<std::uint16_t>(entry.name.size());

        CentralRecord rec;
        rec.name = entry.name;
        rec.crc = crc;
        rec.size = size32;
        rec.local_offset = static_cast<std::uint32_t>(zip_bytes.size());
        records.push_back(rec);

        // Local file header
        AppendLe32(zip_bytes, 0x04034B50U);
        AppendLe16(zip_bytes, 20);      // version needed
        AppendLe16(zip_bytes, 0x0800U); // UTF-8 flag
        AppendLe16(zip_bytes, 0);       // compression: STORE
        AppendLe16(zip_bytes, 0);       // mod time
        AppendLe16(zip_bytes, 0x5421U); // mod date
        AppendLe32(zip_bytes, crc);
        AppendLe32(zip_bytes, size32);
        AppendLe32(zip_bytes, size32);
        AppendLe16(zip_bytes, name_len);
        AppendLe16(zip_bytes, 0);       // extra len
        zip_bytes.append(entry.name);
        zip_bytes.append(entry.data);
    }

    const std::uint32_t cd_offset = static_cast<std::uint32_t>(zip_bytes.size());
    for (const auto& rec : records) {
        const std::uint16_t name_len = static_cast<std::uint16_t>(rec.name.size());
        AppendLe32(zip_bytes, 0x02014B50U);
        AppendLe16(zip_bytes, 20);      // version made by
        AppendLe16(zip_bytes, 20);      // version needed
        AppendLe16(zip_bytes, 0x0800U); // UTF-8 flag
        AppendLe16(zip_bytes, 0);       // STORE
        AppendLe16(zip_bytes, 0);
        AppendLe16(zip_bytes, 0x5421U);
        AppendLe32(zip_bytes, rec.crc);
        AppendLe32(zip_bytes, rec.size);
        AppendLe32(zip_bytes, rec.size);
        AppendLe16(zip_bytes, name_len);
        AppendLe16(zip_bytes, 0);
        AppendLe16(zip_bytes, 0);
        AppendLe16(zip_bytes, 0);
        AppendLe16(zip_bytes, 0);
        AppendLe32(zip_bytes, 0);
        AppendLe32(zip_bytes, rec.local_offset);
        zip_bytes.append(rec.name);
    }

    const std::uint32_t cd_size = static_cast<std::uint32_t>(zip_bytes.size()) - cd_offset;
    const std::uint16_t count16 = static_cast<std::uint16_t>(records.size());
    AppendLe32(zip_bytes, 0x06054B50U);
    AppendLe16(zip_bytes, 0);
    AppendLe16(zip_bytes, 0);
    AppendLe16(zip_bytes, count16);
    AppendLe16(zip_bytes, count16);
    AppendLe32(zip_bytes, cd_size);
    AppendLe32(zip_bytes, cd_offset);
    AppendLe16(zip_bytes, 0);

    return AtomicWriteFile(zip_path, zip_bytes, error_out);
}

bool ExportSupportBundleZip(
    const std::filesystem::path& data_root,
    const LauncherConfig& cfg,
    const std::vector<LogEntry>& recent_logs,
    const std::string& doctor_json,
    const std::vector<WindowsEventRecord>& win_events,
    std::filesystem::path& out_zip_path,
    std::filesystem::path& out_bundle_dir,
    std::string& error_out) {
    error_out.clear();
    const std::filesystem::path base = data_root.empty() ? DefaultLauncherDataDir() : data_root;
    const std::filesystem::path diag_root = base / "diagnostics";
    const std::string stamp = CurrentUtcTimestampCompact();
    out_bundle_dir = diag_root / ("lilith-support-" + stamp);
    out_zip_path = diag_root / ("lilith-support-" + stamp + ".zip");

    std::error_code ec;
    std::filesystem::create_directories(out_bundle_dir, ec);
    if (ec) {
        error_out = "Cannot create diagnostics directory: " + ec.message();
        return false;
    }

    const RedactionContext ctx = CaptureRedactionContext();
    constexpr std::size_t kBundleCapBytes = 4194304U;
    std::size_t total_bytes = 0;

    struct ManifestFile {
        std::string name;
        std::size_t bytes = 0;
        bool truncated = false;
        RedactionCounts counts;
    };
    std::vector<ManifestFile> manifest_files;
    std::vector<ZipEntry> zip_entries;

    auto add_text_member = [&](const std::string& rel_name, std::string_view raw, std::size_t file_cap) -> bool {
        RedactionCounts counts;
        std::string redacted = RedactSupportText(raw, ctx, counts);
        bool truncated = false;
        if (redacted.size() > file_cap) {
            redacted.resize(file_cap);
            truncated = true;
        }
        if (total_bytes + redacted.size() > kBundleCapBytes) {
            return true;  // Omit cleanly when bundle cap would be exceeded.
        }
        std::string err;
        if (!AtomicWriteFile(out_bundle_dir / rel_name, redacted, err)) {
            error_out = err;
            return false;
        }
        total_bytes += redacted.size();
        manifest_files.push_back(ManifestFile{rel_name, redacted.size(), truncated, counts});
        zip_entries.push_back(ZipEntry{rel_name, std::move(redacted)});
        return true;
    };

    // 1. Redacted launcher config summary
    if (!add_text_member("lilith_config.redacted.json", SerializeConfig(cfg), 262144U)) {
        return false;
    }

    // 2. Redacted session log
    {
        std::ostringstream log_ss;
        for (const auto& entry : recent_logs) {
            log_ss << "[" << LogSignalTag(entry.signal) << "][" << entry.source << "] "
                   << entry.text << "\n";
        }
        if (!add_text_member("lilith_session.redacted.log", log_ss.str(), 2097152U)) {
            return false;
        }
    }

    // 3. Redacted doctor JSON
    if (!doctor_json.empty()) {
        if (!add_text_member("doctor_report.redacted.json", doctor_json, 262144U)) {
            return false;
        }
    }

    // 4. Newest crash evidence & boot report from logs_dir
    const std::filesystem::path logs_dir = base / "logs";
    const std::filesystem::path search_dirs[] = {logs_dir, logs_dir / "dumps"};
    std::filesystem::path newest_ev;
    std::filesystem::file_time_type newest_ev_time{};
    for (const auto& dir : search_dirs) {
        if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
            continue;
        }
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            const std::string fname = entry.path().filename().string();
            if (fname == "crash-evidence.json" ||
                (fname.rfind("blackwall-crash-evidence-", 0) == 0 && entry.path().extension() == ".json")) {
                const auto mt = entry.last_write_time(ec);
                if (newest_ev.empty() || mt > newest_ev_time) {
                    newest_ev = entry.path();
                    newest_ev_time = mt;
                }
            }
        }
    }
    if (!newest_ev.empty()) {
        bool trunc = false;
        const std::string ev_raw = ReadFileTextBounded(newest_ev, 65536U, trunc);
        if (!ev_raw.empty() && !add_text_member("run-1/crash-evidence.json", ev_raw, 65536U)) {
            return false;
        }
    }

    if (std::filesystem::exists(logs_dir / "boot-report.json", ec)) {
        bool trunc = false;
        const std::string br_raw = ReadFileTextBounded(logs_dir / "boot-report.json", 262144U, trunc);
        if (!br_raw.empty() && !add_text_member("run-1/boot-report.json", br_raw, 262144U)) {
            return false;
        }
    }

    // 5. Windows display-driver / live-kernel event summary (CRASH-2)
    if (!win_events.empty()) {
        json::Value arr = json::Value::MakeArray();
        for (const auto& ev : win_events) {
            json::Value obj = json::Value::MakeObject();
            obj.Set("time_utc", json::Value::MakeString(ev.time_utc));
            obj.Set("event_id", json::Value::MakeInt(ev.event_id));
            obj.Set("event_code", json::Value::MakeInt(ev.event_code));
            arr.array_val.push_back(std::move(obj));
        }
        if (!add_text_member("windows_display_events.json", json::Serialize(arr, 2), 65536U)) {
            return false;
        }
    }

    // 6. Write blackwall.support-bundle-manifest/1 at bundle root
    json::Value manifest = json::Value::MakeObject();
    manifest.Set("schema", json::Value::MakeString("blackwall.support-bundle-manifest/1"));
    manifest.Set("rules_version", json::Value::MakeInt(1));
    manifest.Set("dump_included", json::Value::MakeBool(false));
    json::Value files_arr = json::Value::MakeArray();
    for (const auto& mf : manifest_files) {
        json::Value fobj = json::Value::MakeObject();
        fobj.Set("name", json::Value::MakeString(mf.name));
        fobj.Set("bytes", json::Value::MakeInt(static_cast<std::int64_t>(mf.bytes)));
        fobj.Set("truncated", json::Value::MakeBool(mf.truncated));
        json::Value cls = json::Value::MakeObject();
        cls.Set("user-folder", json::Value::MakeInt(static_cast<std::int64_t>(mf.counts.user_folder)));
        cls.Set("bearer-token", json::Value::MakeInt(static_cast<std::int64_t>(mf.counts.bearer_token)));
        cls.Set("secret-shaped", json::Value::MakeInt(static_cast<std::int64_t>(mf.counts.secret_shaped)));
        cls.Set("email", json::Value::MakeInt(static_cast<std::int64_t>(mf.counts.email)));
        cls.Set("account-id", json::Value::MakeInt(static_cast<std::int64_t>(mf.counts.account_id)));
        fobj.Set("classes_redacted", std::move(cls));
        files_arr.array_val.push_back(std::move(fobj));
    }
    manifest.Set("files", std::move(files_arr));
    const std::string manifest_json = json::Serialize(manifest, 2);

    std::string err;
    if (!AtomicWriteFile(out_bundle_dir / "manifest.json", manifest_json, err)) {
        error_out = err;
        return false;
    }
    zip_entries.push_back(ZipEntry{"manifest.json", manifest_json});

    return WriteUncompressedZip(out_zip_path, zip_entries, error_out);
}

// ---------------------------------------------------------------------------
// PKG-6 & PKG-7
// ---------------------------------------------------------------------------

SingleInstanceGuard::~SingleInstanceGuard() {
    Release();
}

bool SingleInstanceGuard::Acquire(const std::filesystem::path& lock_dir, std::string& error_out) {
    error_out.clear();
#if defined(_WIN32)
    (void)lock_dir;
    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"Local\\BlackwallLilithSingleInstance");
    if (mtx == nullptr) {
        error_out = "Failed to create single-instance mutex.";
        return false;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mtx);
        error_out = "Another Lilith instance is already running.";
        return false;
    }
    mutex_handle_ = mtx;
    return true;
#else
    std::error_code ec;
    std::filesystem::create_directories(lock_dir, ec);
    lock_path_ = lock_dir / "lilith.lock";
    const int fd = ::open(lock_path_.c_str(), O_CREAT | O_RDWR, 0644);
    if (fd < 0) {
        error_out = "Failed to open single-instance lock file.";
        return false;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        error_out = "Another Lilith instance is already running.";
        return false;
    }
    lock_fd_ = fd;
    return true;
#endif
}

void SingleInstanceGuard::Release() {
#if defined(_WIN32)
    if (mutex_handle_ != nullptr) {
        ReleaseMutex(static_cast<HANDLE>(mutex_handle_));
        CloseHandle(static_cast<HANDLE>(mutex_handle_));
        mutex_handle_ = nullptr;
    }
#else
    if (lock_fd_ >= 0) {
        ::flock(lock_fd_, LOCK_UN);
        ::close(lock_fd_);
        lock_fd_ = -1;
    }
#endif
}

bool IsProcessElevated() {
#if defined(_WIN32)
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD size = sizeof(elev);
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &size);
    CloseHandle(token);
    return ok && elev.TokenIsElevated != 0;
#else
    return ::geteuid() == 0;
#endif
}

}  // namespace lilith
