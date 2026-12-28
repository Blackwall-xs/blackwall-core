// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/diagnose_report.h"

#include "blackwall/runtime/boot_report.h"
#include "blackwall/runtime/crash_classification.h"
#include "blackwall/runtime/crash_report.h"
#include "blackwall/runtime/unclean_end_marker.h"
#include "blackwall/runtime/run_evidence.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/frame_stall_watchdog.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace blackwall::diagnose {
namespace {

// ---------------------------------------------------------------------------
// Text helpers. Every one reads a line the runner wrote; none names a title.
// ---------------------------------------------------------------------------

std::string Trim(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end &&
           std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return text.substr(begin, end - begin);
}

bool StartsWith(const std::string& text, const char* prefix) {
    const size_t length = std::char_traits<char>::length(prefix);
    return text.size() >= length && text.compare(0, length, prefix) == 0;
}

bool Contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t newline = text.find('\n', start);
        const size_t end = newline == std::string::npos ? text.size() : newline;
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (newline == std::string::npos) break;
        start = newline + 1;
    }
    return lines;
}

// The token after `marker`, up to the next space, or empty.
std::string AfterToken(const std::string& text, const char* marker) {
    const size_t at = text.find(marker);
    if (at == std::string::npos) return std::string();
    size_t start = at + std::char_traits<char>::length(marker);
    size_t end = start;
    while (end < text.size() &&
           std::isspace(static_cast<unsigned char>(text[end])) == 0) {
        ++end;
    }
    return text.substr(start, end - start);
}

// The substring between `open` and `close`, or empty.
std::string Between(const std::string& text, const char* open, const char* close) {
    const size_t at = text.find(open);
    if (at == std::string::npos) return std::string();
    const size_t start = at + std::char_traits<char>::length(open);
    const size_t end = text.find(close, start);
    if (end == std::string::npos) return text.substr(start);
    return text.substr(start, end - start);
}

// The remainder after `marker`, trimmed, or empty.
std::string After(const std::string& text, const char* marker) {
    const size_t at = text.find(marker);
    if (at == std::string::npos) return std::string();
    return Trim(text.substr(at + std::char_traits<char>::length(marker)));
}

// A `%p` handle or a `0x` value, folded to one spelling so the create line and
// the release line always meet: lowercase, no leading zeros, `0x` prefix.
std::string CanonicalHandle(const std::string& raw) {
    std::string text = Trim(raw);
    if (text.empty()) return std::string();
    size_t at = 0;
    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) at = 2;
    bool all_hex = at < text.size();
    for (size_t i = at; i < text.size(); ++i) {
        if (std::isxdigit(static_cast<unsigned char>(text[i])) == 0) {
            all_hex = false;
            break;
        }
    }
    if (!all_hex) return text;
    std::string digits = text.substr(at);
    size_t begin = 0;
    while (begin + 1 < digits.size() && digits[begin] == '0') ++begin;
    std::string out = "0x";
    for (size_t i = begin; i < digits.size(); ++i) {
        out += static_cast<char>(std::tolower(static_cast<unsigned char>(digits[i])));
    }
    return out;
}

// Folds the volatile parts of a refusal reason out so one shape is one class:
// addresses and numbers become placeholders, and runs of spaces collapse.
std::string NormalizeReason(const std::string& raw) {
    std::string text = Trim(raw);
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (text[i] == '0' && i + 1 < text.size() && (text[i + 1] == 'x' || text[i + 1] == 'X')) {
            size_t j = i + 2;
            while (j < text.size() && std::isxdigit(static_cast<unsigned char>(text[j])) != 0) ++j;
            if (j > i + 2) {
                out += "0x<num>";
                i = j;
                continue;
            }
        }
        if (std::isdigit(static_cast<unsigned char>(text[i])) != 0) {
            size_t j = i;
            while (j < text.size() && std::isdigit(static_cast<unsigned char>(text[j])) != 0) ++j;
            out += '#';
            i = j;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(text[i])) != 0) {
            if (!out.empty() && out.back() != ' ') out += ' ';
            ++i;
            continue;
        }
        out += text[i];
        ++i;
    }
    if (out.size() > 160) out.resize(160);
    return Trim(out);
}

std::string HexString(uint32_t value) {
    char buffer[16] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%08x", value);
    return buffer;
}

const char* ExceptionName(uint32_t code) {
    switch (code) {
        case 0xC0000005u: return "ACCESS_VIOLATION";
        case 0xC0000409u: return "FAST_FAIL";
        case 0x80000003u: return "BREAKPOINT";
        case 0xC000001Du: return "ILLEGAL_INSTRUCTION";
        case 0xC0000094u: return "INTEGER_DIVIDE_BY_ZERO";
        case 0xC00000FDu: return "STACK_OVERFLOW";
        case 0xE06D7363u: return "CPP_EXCEPTION";
        default: return "EXCEPTION";
    }
}

bool IsFatalCode(uint32_t code) {
    return code == 0xC0000005u || code == 0xC0000409u;
}

// ---------------------------------------------------------------------------
// Stub thunks
// ---------------------------------------------------------------------------

void ParseStubLine(const std::string& line, std::map<std::string, uint64_t>* stubs) {
    const std::string rest = After(line, "[Blackwall][STUB] ");
    if (rest.empty()) return;
    const size_t hit = rest.find(" (hit #");
    if (hit == std::string::npos) return;
    const std::string symbol = Trim(rest.substr(0, hit));
    if (symbol.empty()) return;
    const size_t number = rest.find_first_of("0123456789", hit);
    if (number == std::string::npos) return;
    const uint64_t hits = std::strtoull(rest.c_str() + number, nullptr, 10);
    auto it = stubs->find(symbol);
    if (it == stubs->end() || it->second < hits) (*stubs)[symbol] = hits;
}

// ---------------------------------------------------------------------------
// Refusal classes
// ---------------------------------------------------------------------------

void ParseRefusalLine(const std::string& line,
                      std::map<std::pair<std::string, std::string>, RefusalClass>* classes) {
    std::string category;
    std::string reason;
    bool exact_reason = false;
    if (Contains(line, "PSO desc refused ")) {
        category = "pso-desc";
        const std::string hr = Between(line, "(hr=0x", ")");
        reason = hr.empty() ? std::string("refused") : ("hr 0x" + hr);
        // The HRESULT is the class here: two different refusals of one field
        // must not fold into one row.
        exact_reason = true;
    } else if (Contains(line, "pipeline-cache record ") && Contains(line, " refused: ")) {
        category = "cache-record";
        reason = Between(line, " refused: ", " (hr=");
    } else if (Contains(line, "pipeline-cache rec#") && Contains(line, " was refused: ")) {
        category = "cache-block";
        reason = After(line, " was refused: ");
    } else if (Contains(line, "module failed DXIL validation: ")) {
        category = "dxil";
        reason = After(line, "module failed DXIL validation: ");
    } else if (Contains(line, "validator call failed (")) {
        category = "dxil";
        std::string hr = Between(line, "validator call failed (", ")");
        // The producer writes `(0x%08x)`, so the captured text already carries
        // the prefix; strip it here and add exactly one below.
        if (StartsWith(hr, "0x") || StartsWith(hr, "0X")) hr = hr.substr(2);
        const bool passed = Contains(line, "passed through");
        reason = "call failed 0x" + hr + (passed ? ", passed through" : ", refused by policy");
    } else {
        return;
    }
    if (!exact_reason) reason = NormalizeReason(reason);
    if (reason.empty()) reason = "unstated";
    const std::pair<std::string, std::string> key(category, reason);
    RefusalClass& entry = (*classes)[key];
    if (entry.count == 0) {
        entry.category = category;
        entry.reason = reason;
        entry.example = Trim(line);
    }
    entry.count += 1;
}

// ---------------------------------------------------------------------------
// Sync objects
// ---------------------------------------------------------------------------

struct SyncAccumulator {
    std::vector<SyncObject> objects;
    std::map<std::string, size_t> by_handle;

    size_t Add(const std::string& kind, const std::string& handle, const std::string& caller,
               int64_t initial) {
        auto it = by_handle.find(handle);
        if (it != by_handle.end()) return it->second;
        SyncObject object;
        object.kind = kind;
        object.handle = handle;
        object.caller = caller;
        object.initial = initial;
        objects.push_back(std::move(object));
        const size_t index = objects.size() - 1;
        by_handle[handle] = index;
        return index;
    }

    void Signal(const std::string& handle) {
        auto it = by_handle.find(handle);
        if (it != by_handle.end()) objects[it->second].signals += 1;
    }
};

int64_t FieldInteger(const std::string& line, const char* key, int64_t fallback) {
    const std::string value = AfterToken(line, key);
    if (value.empty()) return fallback;
    char* end = nullptr;
    const long long parsed = std::strtoll(value.c_str(), &end, 10);
    if (end == value.c_str()) return fallback;
    return static_cast<int64_t>(parsed);
}

void ParseSyncLine(const std::string& line, SyncAccumulator* sync) {
    if (!Contains(line, "[Blackwall][sync] ")) return;
    const std::string rest = After(line, "[Blackwall][sync] ");
    const std::string caller = AfterToken(rest, "caller=");
    if (StartsWith(rest, "CreateSemaphoreExW ") || StartsWith(rest, "CreateSemaphoreW ")) {
        const std::string handle = CanonicalHandle(AfterToken(rest, "-> "));
        if (handle.empty()) return;
        sync->Add("semaphore", handle, caller, FieldInteger(rest, "initial=", 0));
        return;
    }
    if (StartsWith(rest, "CreateEventW ") || StartsWith(rest, "CreateEventA ")) {
        const std::string handle = CanonicalHandle(AfterToken(rest, "-> "));
        if (handle.empty()) return;
        sync->Add("event", handle, caller, FieldInteger(rest, "initial=", 0));
        return;
    }
    if (StartsWith(rest, "CreateThread ")) {
        const std::string handle = CanonicalHandle(AfterToken(rest, "-> "));
        if (handle.empty()) return;
        sync->Add("thread", handle, caller, 0);
        return;
    }
    if (StartsWith(rest, "ReleaseSemaphore ")) {
        if (FieldInteger(rest, "-> ", 0) == 0) return;
        sync->Signal(CanonicalHandle(AfterToken(rest, "handle=")));
        return;
    }
    if (StartsWith(rest, "SetEvent ")) {
        if (!Contains(rest, "-> 1")) return;
        sync->Signal(CanonicalHandle(AfterToken(rest, "handle=")));
        return;
    }
}

// ---------------------------------------------------------------------------
// Thread samples
// ---------------------------------------------------------------------------

struct ThreadState {
    uint32_t tid = 0;
    std::string rip;
    std::string rcx;
    std::vector<std::string> frames;
    unsigned samples = 0;
};

std::string ChainOf(const ThreadState& thread) {
    std::string chain = thread.rip.empty() ? "?" : thread.rip;
    for (const std::string& frame : thread.frames) {
        chain += " -> ";
        chain += frame.empty() ? "?" : frame;
    }
    return chain;
}

void ParseThreadSampleLines(const std::vector<std::string>& lines,
                            std::map<uint32_t, ThreadState>* last_by_tid) {
    uint32_t current_tid = 0;
    for (const std::string& line : lines) {
        if (Contains(line, "[Blackwall][tsample] t=")) current_tid = 0;
        if (Contains(line, "[Blackwall][tsample] thread ")) {
            const std::string rest = After(line, "[Blackwall][tsample] thread ");
            const size_t tid_end = rest.find_first_of(" \t");
            const std::string tid_text =
                tid_end == std::string::npos ? rest : rest.substr(0, tid_end);
            if (tid_text.empty()) {
                current_tid = 0;
                continue;
            }
            char* end = nullptr;
            const unsigned long parsed = std::strtoul(tid_text.c_str(), &end, 10);
            if (end == tid_text.c_str()) {
                current_tid = 0;
                continue;
            }
            current_tid = static_cast<uint32_t>(parsed);
            ThreadState& state = (*last_by_tid)[current_tid];
            state.tid = current_tid;
            state.rip = Trim(AfterToken(rest, "rip="));
            state.rcx = CanonicalHandle(AfterToken(rest, "rcx="));
            state.frames.clear();
            state.samples += 1;
            continue;
        }
        if (current_tid == 0) continue;
        const std::string trimmed = Trim(line);
        if (!StartsWith(trimmed, "f")) continue;
        const size_t equals = trimmed.find("=");
        if (equals == std::string::npos) continue;
        auto it = last_by_tid->find(current_tid);
        if (it == last_by_tid->end()) continue;
        it->second.frames.push_back(Trim(trimmed.substr(equals + 1)));
    }
}

void RankWaitGroups(const std::map<uint32_t, ThreadState>& threads,
                    std::vector<WaitGroup>* groups) {
    std::map<std::pair<std::string, std::string>, WaitGroup> by_chain;
    for (const auto& entry : threads) {
        const ThreadState& thread = entry.second;
        if (thread.rip.empty()) continue;
        const std::string chain = ChainOf(thread);
        const auto key = std::make_pair(chain, thread.rcx);
        WaitGroup& group = by_chain[key];
        if (group.threads == 0) {
            group.chain = chain;
            group.rip = thread.rip;
            group.wait_handle = thread.rcx;
        }
        group.threads += 1;
    }
    for (const auto& entry : by_chain) {
        groups->push_back(entry.second);
    }
    std::sort(groups->begin(), groups->end(), [](const WaitGroup& a, const WaitGroup& b) {
        if (a.threads != b.threads) return a.threads > b.threads;
        return a.chain < b.chain;
    });
}

// ---------------------------------------------------------------------------
// The terminating fault
// ---------------------------------------------------------------------------

struct FaultAccumulator {
    bool seen = false;
    size_t line_index = 0;
    uint32_t code = 0;
    std::string address;
    std::string rip;
};

void ParseFirstChanceLine(const std::string& line, size_t index, FaultAccumulator* fault) {
    if (!Contains(line, "[Blackwall][av-trace] first-chance 0x")) return;
    const std::string code_text = Between(line, "first-chance 0x", " at ");
    if (code_text.empty()) return;
    const uint32_t code = static_cast<uint32_t>(std::strtoul(code_text.c_str(), nullptr, 16));
    if (!IsFatalCode(code)) return;
    fault->seen = true;
    fault->line_index = index;
    fault->code = code;
    fault->address = CanonicalHandle(AfterToken(line, " at "));
    fault->rip = CanonicalHandle(AfterToken(line, "rip="));
}

// The av-trace fault block prints the host frames as `[NN] <module>+0x<off>`.
// That block is written on the first-chance pass, so it is the only host stack
// a fault that never reaches the unhandled filter leaves behind.
bool ParseAvTraceHostFrame(const std::string& line, std::string* frame) {
    if (!Contains(line, "[Blackwall][av-trace]")) return false;
    const std::string trimmed = Trim(After(line, "[Blackwall][av-trace]"));
    if (trimmed.size() < 4 || trimmed[0] != '[') return false;
    const size_t close = trimmed.find(']');
    if (close == std::string::npos || close < 2) return false;
    for (size_t i = 1; i < close; ++i) {
        if (std::isdigit(static_cast<unsigned char>(trimmed[i])) == 0) return false;
    }
    if (trimmed.find("+0x", close) == std::string::npos) return false;
    *frame = trimmed;
    return true;
}

void ParseStackLine(const std::string& line, FaultInfo* info) {
    const std::string rva = CanonicalHandle(AfterToken(line, "rva="));
    if (rva.empty()) return;
    std::string address;
    const size_t open = line.find("stack[");
    const size_t close = open == std::string::npos ? std::string::npos : line.find(']', open);
    if (close != std::string::npos) {
        size_t start = close + 1;
        while (start < line.size() && std::isspace(static_cast<unsigned char>(line[start])) != 0) {
            ++start;
        }
        size_t end = start;
        while (end < line.size() && std::isspace(static_cast<unsigned char>(line[end])) == 0) ++end;
        address = CanonicalHandle(line.substr(start, end - start));
    }
    std::string entry = rva + " (rva)";
    if (StartsWith(address, "0x") && address != "0x") {
        entry = address + " rva=" + rva;
    }
    if (std::find(info->guest_stack.begin(), info->guest_stack.end(), entry) ==
        info->guest_stack.end()) {
        info->guest_stack.push_back(std::move(entry));
    }
}

void ParseCrashReportLines(const std::vector<std::string>& lines, FaultInfo* info) {
    size_t crash_index = lines.size();
    for (size_t i = 0; i < lines.size(); ++i) {
        if (Contains(lines[i], "[Blackwall][crash] ")) crash_index = i;
    }
    if (crash_index == lines.size()) return;
    info->present = true;
    for (size_t i = crash_index + 1; i < lines.size(); ++i) {
        const std::string trimmed = Trim(lines[i]);
        if (Contains(trimmed, "[Blackwall][boot-trace]")) break;
        if (!StartsWith(trimmed, "#")) continue;
        if (Contains(trimmed, " (guest)")) {
            info->guest_stack.push_back(trimmed);
            if (info->guest_rva.empty()) {
                const std::string offset = AfterToken(trimmed, "+");
                if (!offset.empty()) {
                    info->guest_rva = StartsWith(offset, "0x") ? offset : ("0x" + offset);
                }
            }
        } else {
            info->host_stack.push_back(trimmed);
        }
    }
    // The exception line the symbolizer prints leads the block: it names the
    // code and the address when the first-chance tracer said nothing.
    const std::string head = Trim(lines[crash_index + 1 < lines.size() ? crash_index + 1 : crash_index]);
    if (Contains(head, " at 0x")) {
        if (info->address.empty()) info->address = CanonicalHandle(AfterToken(head, " at "));
        const std::string code = Between(head, "(", ")");
        if (!code.empty() && info->code == 0) {
            info->code = static_cast<uint32_t>(std::strtoul(code.c_str(), nullptr, 16));
        }
    }
}

void ParseBootTraceLines(const std::vector<std::string>& lines, FaultInfo* info) {
    size_t start = lines.size();
    for (size_t i = 0; i < lines.size(); ++i) {
        if (Contains(lines[i], "[Blackwall][boot-trace]")) start = i;
    }
    if (start == lines.size()) return;
    std::string block;
    for (size_t i = start; i < lines.size(); ++i) {
        if (i > start && StartsWith(lines[i], "[Blackwall][") &&
            !Contains(lines[i], "[Blackwall][boot-trace]")) {
            break;
        }
        block += lines[i];
        block += "\n";
    }
    info->boot_trace = Trim(block);
    for (size_t i = start; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        if (Contains(line, "imports resolved:")) {
            std::string value = After(line, "last");
            value = Trim(value);
            if (!value.empty() && value[0] == '+') {
                value = After(value, "ms");
            }
            const size_t bracket = value.rfind(" [");
            if (bracket != std::string::npos && !value.empty() && value.back() == ']') {
                info->last_import_route = value.substr(bracket + 2, value.size() - bracket - 3);
                value = Trim(value.substr(0, bracket));
            }
            info->last_import = value;
        } else if (Contains(line, "routed calls:")) {
            std::string value = After(line, "last");
            value = Trim(value);
            if (!value.empty() && value[0] == '+') value = After(value, "ms");
            info->last_call = value;
        }
    }
}

void ParseLastShimLine(const std::string& line, FaultInfo* info) {
    if (!Contains(line, "shim[") || !Contains(line, " api=")) return;
    info->last_shim = Trim(line);
}

// ---------------------------------------------------------------------------
// Ranking
// ---------------------------------------------------------------------------

// Issue #1109: the memory and frame figures the first removal captured, in the
// record's own words, so the removal finding and the boot report line state
// the same values.
std::string RemovalSnapshotText(const BootReportInfo& boot) {
    std::ostringstream out;
    out << "tracked_gpu_bytes=" << boot.removal_tracked_gpu_bytes
        << " gpu_budget_bytes=" << boot.removal_gpu_budget_bytes
        << " gpu_usage_bytes=" << boot.removal_gpu_usage_bytes
        << " peak_commit_bytes=" << boot.removal_peak_commit_bytes
        << " rss_bytes=" << boot.removal_rss_bytes
        << " frames_presented=" << boot.removal_frames_presented
        << " in_flight_compiles=" << boot.removal_in_flight_compiles
        << " ms_since_boot=" << boot.removal_ms_since_boot
        << " compiles_created=" << boot.removal_compiles_created
        << " com_created=" << boot.removal_com_created
        << " com_reused=" << boot.removal_com_reused
        << " com_resident=" << boot.removal_com_resident
        << " com_swept=" << boot.removal_com_swept
        << " com_ceiling_refused=" << boot.removal_com_ceiling_refused;
    return out.str();
}

int64_t ScoreOfCount(uint64_t count, int64_t base, int64_t cap) {
    if (count == 0) return base;
    const int64_t scaled = static_cast<int64_t>(std::log2(static_cast<double>(count) + 1.0) * 4.0);
    return base + std::min(scaled, cap);
}

void BuildFindings(DiagnoseReport* report) {
    std::vector<Finding>& findings = report->findings;
    if (report->fault.present) {
        Finding finding;
        finding.kind = "fault";
        finding.score = 1000 + static_cast<int64_t>(report->fault.guest_stack.size()) * 5;
        const char* name = ExceptionName(report->fault.code);
        finding.title = std::string("terminating fault ") + name;
        if (!report->fault.address.empty()) finding.title += " at " + report->fault.address;
        if (!report->fault.guest_rva.empty()) finding.title += " (guest " + report->fault.guest_rva + ")";
        std::string detail;
        if (!report->fault.rip.empty()) detail += "rip " + report->fault.rip + ". ";
        if (!report->fault.guest_stack.empty()) {
            detail += "guest stack: " + report->fault.guest_stack.front() + ". ";
        }
        if (!report->fault.last_shim.empty()) {
            detail += "last shim result: " + report->fault.last_shim + ". ";
        }
        if (!report->fault.last_import.empty()) {
            detail += "last import: " + report->fault.last_import;
            if (!report->fault.last_import_route.empty()) {
                detail += " [" + report->fault.last_import_route + "]";
            }
            detail += ". ";
        }
        finding.detail = Trim(detail);
        findings.push_back(std::move(finding));
    }
    if (report->boot_exit_class == "stall") {
        Finding finding;
        finding.kind = "stall";
        finding.score = 900;
        finding.title = "frame stall watchdog exit";
        finding.detail = "the run wrote the frame-stall report and exited with code " +
                         std::to_string(runtime::kFrameStallExitCode) +
                         " (exit class stall)";
        findings.push_back(std::move(finding));
    }
    // Issue #768: a run whose XAudio2 mastering voice fell back to the silent
    // null output engine looks healthy while every sample was discarded, so
    // the fallback is its own ranked finding naming it.
    if (report->silent_audio_fallbacks > 0) {
        Finding finding;
        finding.kind = "audio";
        finding.score = 95;
        finding.title = "silent XAudio2 output fallback: no host audio device";
        finding.detail = std::to_string(report->silent_audio_fallbacks) +
                         " silent output engine(s) created; every sample was discarded";
        findings.push_back(std::move(finding));
    }
    // Issue #954: a parsed unclean-end marker means the previous boot did not
    // leave cleanly; rank it as its own finding below the boot-report rows.
    if (report->unclean_end.present) {
        Finding finding;
        finding.kind = "unclean-end";
        finding.score = 140;
        finding.title = "unclean end marker from the previous boot";
        finding.detail = "the previous boot did not leave cleanly (boot " +
                         report->unclean_end.boot_id + ")";
        findings.push_back(std::move(finding));
    }
    // Issue #848: a requested boot report that is absent or refused is named
    // as its own finding, so a reader sees the fallback to the log scrape
    // instead of a missing artifact passing as a clean run.
    if (report->boot_report.state == "missing") {
        Finding finding;
        finding.kind = "boot-report";
        finding.score = 130;
        finding.title = "boot report missing";
        finding.detail =
            "the bounded boot exited without writing the requested blackwall.boot-report/1 "
            "document";
        findings.push_back(std::move(finding));
    } else if (report->boot_report.state == "malformed") {
        Finding finding;
        finding.kind = "boot-report";
        finding.score = 135;
        finding.title = "boot report malformed";
        finding.detail = "the boot report was refused: " + report->boot_report.error;
        findings.push_back(std::move(finding));
    }
    // Issue #1109: the memory and frame snapshot the first device removal
    // captured is named as its own finding, so the report states which cause
    // hypothesis the run's own figures fit.
    if (report->boot_report.present && report->boot_report.has_device_removal) {
        Finding finding;
        finding.kind = "device-removal";
        finding.score = 950;
        finding.title = "device removal: " +
                        (report->boot_report.device_lost_reason.empty()
                             ? std::string("unknown")
                             : report->boot_report.device_lost_reason);
        finding.detail = "the first removal captured " + RemovalSnapshotText(report->boot_report);
        findings.push_back(std::move(finding));
    }
    for (const RefusalClass& refusal : report->refusals) {
        Finding finding;
        finding.kind = "refusal";
        finding.score = 100 + ScoreOfCount(refusal.count, 0, 60) +
                        (refusal.category == "dxil" ? 20 : 0);
        finding.title = refusal.category + ": " + refusal.reason;
        finding.detail = std::to_string(refusal.count) + " refusal(s); example: " + refusal.example;
        findings.push_back(std::move(finding));
    }
    size_t emitted_unreleased = 0;
    for (const SyncObject& object : report->unreleased) {
        if (object.waiters == 0 && emitted_unreleased >= 8) continue;
        Finding finding;
        finding.kind = "sync";
        finding.score = object.waiters > 0 ? 80 + static_cast<int64_t>(object.waiters) * 10
                                           : 15 + ScoreOfCount(object.signals, 0, 5);
        finding.title = "unreleased " + object.kind + " " + object.handle;
        finding.detail = std::to_string(object.waiters) + " parked thread(s), " +
                         std::to_string(object.signals) + " signal(s), created by " +
                         (object.caller.empty() ? std::string("an unrecorded caller") : object.caller);
        findings.push_back(std::move(finding));
        ++emitted_unreleased;
    }
    for (const WaitGroup& group : report->wait_groups) {
        if (group.threads < 2) continue;
        Finding finding;
        finding.kind = "wait-chain";
        finding.score = 60 + static_cast<int64_t>(group.threads) * 5;
        finding.title = std::to_string(group.threads) + " thread(s) parked on the same chain";
        finding.detail = group.chain;
        if (!group.wait_handle.empty()) finding.detail += " (handle " + group.wait_handle + ")";
        findings.push_back(std::move(finding));
    }
    for (const StubHit& stub : report->stubs) {
        Finding finding;
        finding.kind = "stub";
        finding.score = 10 + ScoreOfCount(stub.hits, 0, 30);
        finding.title = "stub hit " + stub.symbol;
        finding.detail = std::to_string(stub.hits) + " call(s) answered by a stub thunk";
        findings.push_back(std::move(finding));
    }
    std::sort(findings.begin(), findings.end(), [](const Finding& a, const Finding& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.kind != b.kind) return a.kind < b.kind;
        return a.title < b.title;
    });
    if (findings.size() > 40) findings.resize(40);
}

std::string BuildVerdict(const DiagnoseReport& report) {
    std::ostringstream out;
    if (report.boot.timed_out) {
        out << "The bounded boot was terminated after " << report.boot.wall_ms << " ms";
        // A fatal first-chance that did not end the process before the bound is
        // still the fault the next clause names; never print both claims.
        if (!report.fault.present) out << " without a terminating fault";
        out << ".";
    } else if (report.boot.ran) {
        out << "The boot ended with exit code " << report.boot.exit_code << " after "
            << report.boot.wall_ms << " ms.";
    } else {
        out << "The boot could not be started.";
    }
    if (report.boot_exit_class == "stall") {
        out << " The frame stall watchdog ended the run (exit class stall).";
    }
    if (report.fault.present) {
        out << " It terminated in " << ExceptionName(report.fault.code);
        if (!report.fault.address.empty()) out << " at " << report.fault.address;
        if (!report.fault.guest_rva.empty()) out << " (guest " << report.fault.guest_rva << ")";
        out << ".";
    }
    if (!report.refusals.empty()) {
        out << " The largest refusal class is " << report.refusals.front().category << " ("
            << report.refusals.front().count << "): " << report.refusals.front().reason << ".";
    }
    if (!report.unreleased.empty()) {
        const SyncObject& first = report.unreleased.front();
        out << " The highest-ranked unreleased object is " << first.kind << " " << first.handle
            << " with " << first.waiters << " parked thread(s).";
    }
    return out.str();
}

// ---------------------------------------------------------------------------
// Crash evidence classification (issue #758)
// ---------------------------------------------------------------------------

// Folds the report's own evidence into the classifier input. The exit class
// comes from the bounded outcome the same way #617 derives it, so the
// classifier and the report agree about a stall. The device-lost state is the
// trap's own log line or a DXGI removal code in the fault or exit code.
// A run that ended clean with nothing to classify emits nothing new, so its
// JSON and Markdown stay byte-identical to the pre-#758 report.
runtime::CrashClassificationInput BuildCrashClassificationInput(
    const DiagnoseReport& report, const BootOutcome& outcome, const std::string& memory_class,
    bool device_lost_observed) {
    runtime::CrashClassificationInput input;
    input.record_present = report.crash_evidence.present;
    input.record_phase = report.crash_evidence.phase;
    input.record_address_class = report.crash_evidence.address_class;
    input.record_exception_code = report.crash_evidence.exception_code;
    if (report.boot_report.present) {
        // Issue #848: the bounded boot's own report is the preferred input,
        // so its exit class, fault class, fault code and device-lost fields
        // win over the bounded outcome and the log scrape.
        input.boot_exit_class = report.boot_report.exit_class;
        input.fault_class = report.boot_report.fault_class;
        input.fault_code = report.boot_report.fault_code_value;
        input.device_lost = report.boot_report.device_lost;
        input.device_lost_reason = report.boot_report.device_lost_reason.empty()
                                       ? std::string("none")
                                       : report.boot_report.device_lost_reason;
    } else {
        if (!report.boot_exit_class.empty()) {
            input.boot_exit_class = report.boot_exit_class;
        } else if (!outcome.ran) {
            input.boot_exit_class = "boot-error";
        } else if (outcome.timed_out) {
            input.boot_exit_class = "timeout";
        } else {
            input.boot_exit_class = runtime::BootExitClassName(
                runtime::BootExitClassForProcessExit(outcome.timed_out, outcome.exit_code,
                                                     runtime::FrameStallWantedByEnvironment()));
        }
        if (report.fault.present) {
            input.fault_code = report.fault.code;
            input.fault_class = runtime::BootFaultClassName(report.fault.code);
        } else {
            input.fault_class = "none";
        }
    }
    if (outcome.ran && !outcome.timed_out) {
        input.exit_code = static_cast<uint32_t>(outcome.exit_code);
    }
    input.memory_class = memory_class;
    input.unclean_previous_end = report.unclean_end.present;
    input.unclean_previous_boot_id = report.unclean_end.boot_id;
    if (!report.boot_report.present) {
        input.device_lost = device_lost_observed ||
                            runtime::BootCodeNamesDeviceLost(input.fault_code) ||
                            runtime::BootCodeNamesDeviceLost(input.exit_code);
        if (input.device_lost) {
            const uint32_t code = runtime::BootCodeNamesDeviceLost(input.fault_code)
                                      ? input.fault_code
                                      : input.exit_code;
            input.device_lost_reason = runtime::BootCodeNamesDeviceLost(code)
                                           ? runtime::BootDeviceLostReasonName(code)
                                           : "unknown";
        }
    }
    return input;
}

runtime::CrashClassification ClassifyDiagnoseEvidence(const DiagnoseReport& report,
                                                     const BootOutcome& outcome,
                                                     const std::string& memory_class,
                                                     bool device_lost_observed) {
    const runtime::CrashClassificationInput input =
        BuildCrashClassificationInput(report, outcome, memory_class, device_lost_observed);
    runtime::CrashClassification result = runtime::ClassifyCrashEvidence(input);
    if (result.matched && result.crash_class == runtime::CrashClass::CleanExit) {
        return runtime::CrashClassification{};
    }
    return result;
}

// ---------------------------------------------------------------------------
// Formatting helpers
// ---------------------------------------------------------------------------

std::string Cell(const std::string& text) {
    std::string out = text;
    std::string escaped;
    escaped.reserve(out.size());
    for (char c : out) {
        if (c == '|') escaped += "\\|";
        else if (c == '\n' || c == '\r') escaped += ' ';
        else escaped += c;
    }
    return escaped;
}

// A single-line value for a Markdown line: a newline in a crash evidence
// record would break the line it is printed on.
std::string LineText(const std::string& text) {
    std::string out = text;
    for (char& c : out) {
        if (c == '\n' || c == '\r') c = ' ';
    }
    return out;
}

// A value for a Markdown code span: a backtick in the record would close the
// span early and a newline would break it, so both are folded to plain text.
std::string CodeText(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '`') out += '\'';
        else if (c == '\n' || c == '\r') out += ' ';
        else out += c;
    }
    return out;
}

// ---------------------------------------------------------------------------
// The crash evidence record (issue #624)
// ---------------------------------------------------------------------------

std::string JsonStringMember(const blackwall::diag::Json& object, const char* key) {
    const blackwall::diag::Json* member = object.Find(key);
    if (member == nullptr || member->type != blackwall::diag::Json::Type::kString) {
        return std::string();
    }
    return member->text;
}

bool JsonBoolMember(const blackwall::diag::Json& object, const char* key, bool fallback) {
    const blackwall::diag::Json* member = object.Find(key);
    if (member == nullptr || member->type != blackwall::diag::Json::Type::kBool) {
        return fallback;
    }
    return member->boolean;
}

// Folds one `blackwall.crash-evidence/1` document into the report. A record
// that is missing, malformed or tagged with another schema folds nothing.
CrashEvidenceInfo ParseCrashEvidence(const std::string& text) {
    CrashEvidenceInfo info;
    if (text.empty()) return info;
    blackwall::diag::Json document;
    std::string error;
    if (!blackwall::diag::Json::Parse(text, &document, &error)) return info;
    if (document.type != blackwall::diag::Json::Type::kObject) return info;
    if (JsonStringMember(document, "schema") != kCrashEvidenceSchema) return info;
    info.present = true;
    info.schema = kCrashEvidenceSchema;
    info.phase = JsonStringMember(document, "phase");
    const blackwall::diag::Json* exception = document.Find("exception");
    if (exception != nullptr && exception->type == blackwall::diag::Json::Type::kObject) {
        info.exception_code = JsonStringMember(*exception, "code");
        info.exception_name = JsonStringMember(*exception, "name");
    }
    const blackwall::diag::Json* fault = document.Find("fault");
    if (fault != nullptr && fault->type == blackwall::diag::Json::Type::kObject) {
        info.address_class = JsonStringMember(*fault, "address_class");
        info.module = JsonStringMember(*fault, "module");
        info.module_offset = JsonStringMember(*fault, "module_offset");
    }
    const blackwall::diag::Json* dump_written = document.Find("dump_written");
    if (dump_written != nullptr && dump_written->type == blackwall::diag::Json::Type::kBool) {
        info.dump_written = dump_written->boolean;
    }
    const blackwall::diag::Json* frames = document.Find("frames");
    if (frames != nullptr && frames->type == blackwall::diag::Json::Type::kArray) {
        for (const blackwall::diag::Json& frame : frames->array) {
            if (frame.type == blackwall::diag::Json::Type::kString) {
                info.frames.push_back(frame.text);
            }
        }
    }
    const blackwall::diag::Json* switches = document.Find("switches");
    if (switches != nullptr && switches->type == blackwall::diag::Json::Type::kArray) {
        for (const blackwall::diag::Json& name : switches->array) {
            if (name.type == blackwall::diag::Json::Type::kString) {
                info.switches.push_back(name.text);
            }
        }
    }
    // Issue #766: the additive `av_trace` object (bounded ring tail) and `dred`
    // object (capture state). A member of another type folds nothing, and an
    // entry of another shape is skipped rather than failing the record.
    const blackwall::diag::Json* av_trace = document.Find("av_trace");
    if (av_trace != nullptr && av_trace->type == blackwall::diag::Json::Type::kObject) {
        info.av_trace.present = true;
        info.av_trace.enabled = JsonBoolMember(*av_trace, "enabled", false);
        info.av_trace.readable = JsonBoolMember(*av_trace, "readable", true);
        const blackwall::diag::Json* recorded = av_trace->Find("recorded");
        if (recorded != nullptr && recorded->type == blackwall::diag::Json::Type::kNumber &&
            recorded->number >= 0.0) {
            info.av_trace.recorded = static_cast<uint64_t>(recorded->number);
        }
        const blackwall::diag::Json* entries = av_trace->Find("entries");
        if (entries != nullptr && entries->type == blackwall::diag::Json::Type::kArray) {
            for (const blackwall::diag::Json& item : entries->array) {
                if (info.av_trace.entries.size() >= kCrashEvidenceAvTraceMax) break;
                if (item.type != blackwall::diag::Json::Type::kObject) continue;
                AvTraceEvidenceEntry entry;
                const blackwall::diag::Json* seq = item.Find("seq");
                if (seq != nullptr && seq->type == blackwall::diag::Json::Type::kNumber &&
                    seq->number >= 0.0) {
                    entry.seq = static_cast<uint64_t>(seq->number);
                }
                entry.api = JsonStringMember(item, "api");
                entry.detail = JsonStringMember(item, "detail");
                entry.result = JsonStringMember(item, "result");
                info.av_trace.entries.push_back(std::move(entry));
            }
        }
    }
    const blackwall::diag::Json* dred = document.Find("dred");
    if (dred != nullptr && dred->type == blackwall::diag::Json::Type::kObject) {
        info.dred.present = true;
        info.dred.armed = JsonBoolMember(*dred, "armed", false);
        info.dred.capture_requested = JsonBoolMember(*dred, "capture_requested", false);
        info.dred.readable = JsonBoolMember(*dred, "readable", true);
        info.dred.settings = JsonBoolMember(*dred, "settings", false);
        info.dred.settings1 = JsonBoolMember(*dred, "settings1", false);
        info.dred.auto_breadcrumbs = JsonBoolMember(*dred, "auto_breadcrumbs", false);
        info.dred.page_fault = JsonBoolMember(*dred, "page_fault", false);
        info.dred.breadcrumb_context = JsonBoolMember(*dred, "breadcrumb_context", false);
    }
    return info;
}

}  // namespace

// ---------------------------------------------------------------------------
// The aggregation
// ---------------------------------------------------------------------------

DiagnoseReport BuildDiagnoseReport(const std::string& log_text,
                                   const DiagnoseOptions& options,
                                   const BootOutcome& outcome,
                                   const ArtifactSummary& artifacts) {
    DiagnoseReport report;
    report.package = options.package;
    report.boot_flags.safe_mode = options.safe_mode;
    report.boot_flags.profile = options.profile_path;
    report.boot_flags.package_drive = options.package_drive;
    report.boot_flags.frames = options.frames;
    report.boot = outcome;
    // Issue #617: only a frame-stall exit names an exit class, so the JSON and
    // Markdown of every other run stay byte-identical to the pre-#617 report.
    // The class is emitted only while BLACKWALL_FRAME_STALL_MS is armed, the
    // same gate the boot report applies to a child exit code 86; a host's own
    // exit 86 with the switch off stays a plain non-zero exit.
    if (outcome.ran && !outcome.timed_out &&
        runtime::BootExitClassForProcessExit(outcome.timed_out, outcome.exit_code,
                                             runtime::FrameStallWantedByEnvironment()) ==
            runtime::BootExitClass::Stall) {
        report.boot_exit_class = runtime::BootExitClassName(runtime::BootExitClass::Stall);
    }
    report.artifacts = artifacts;
    report.crash_evidence = ParseCrashEvidence(artifacts.crash_evidence);
    // Issue #954: fold the unclean-end marker the previous boot left into the
    // report and into the crash-classification input. A missing marker folds
    // nothing and a malformed marker is counted but never fails the report.
    if (!artifacts.unclean_end_marker.empty()) {
        runtime::UncleanEndMarker parsed;
        std::string parse_error;
        if (runtime::ParseUncleanEndMarker(artifacts.unclean_end_marker, &parsed,
                                           &parse_error)) {
            report.unclean_end.present = true;
            report.unclean_end.boot_id = parsed.boot_id;
            report.unclean_end.started_unix_ms = parsed.started_unix_ms;
            report.unclean_end.safe_mode = parsed.safe_mode;
        } else {
            report.unclean_end.malformed = true;
            report.unclean_end.malformed_count = 1;
        }
    }
    if (!artifacts.boot_report.empty()) {
        runtime::BootReport parsed;
        std::string parse_error;
        if (runtime::ParseBootReportJson(artifacts.boot_report, &parsed, &parse_error)) {
            report.boot_report.present = true;
            report.boot_report.state = "parsed";
            report.boot_report.exit_class = runtime::BootExitClassName(parsed.exit_class);
            report.boot_report.fault_class = parsed.fault_class;
            report.boot_report.fault_code = parsed.fault_code;
            (void)runtime::ParseBootReportFaultCode(parsed.fault_code,
                                                    &report.boot_report.fault_code_value);
            report.boot_report.fault = parsed.fault;
            report.boot_report.last_stage = parsed.last_stage;
            report.boot_report.device_lost = parsed.device_lost;
            report.boot_report.device_lost_reason = parsed.device_lost_reason;
            // Issue #834: the capped boot's presented frame count and cap stop
            // counter are carried only when the report states them.
            if (parsed.frames.presented != 0) {
                report.boot_report.has_frames_presented = true;
                report.boot_report.frames_presented = parsed.frames.presented;
            }
            if (parsed.max_frames_stops != 0) {
                report.boot_report.has_max_frames_stops = true;
                report.boot_report.max_frames_stops = parsed.max_frames_stops;
            }
            // Issue #1109: the memory and frame snapshot the first device
            // removal captured, carried only when the report states one.
            if (parsed.device_removal.present) {
                report.boot_report.has_device_removal = true;
                report.boot_report.removal_tracked_gpu_bytes =
                    parsed.device_removal.tracked_gpu_bytes;
                report.boot_report.removal_gpu_budget_bytes =
                    parsed.device_removal.gpu_budget_bytes;
                report.boot_report.removal_gpu_usage_bytes =
                    parsed.device_removal.gpu_usage_bytes;
                report.boot_report.removal_peak_commit_bytes =
                    parsed.device_removal.peak_commit_bytes;
                report.boot_report.removal_rss_bytes = parsed.device_removal.rss_bytes;
                report.boot_report.removal_frames_presented =
                    parsed.device_removal.frames_presented;
                report.boot_report.removal_in_flight_compiles =
                    parsed.device_removal.in_flight_compiles;
                report.boot_report.removal_ms_since_boot = parsed.device_removal.ms_since_boot;
                report.boot_report.removal_compiles_created =
                    parsed.device_removal.compiles_created;
                // Issue #1223: the COM cache-record counters at that removal,
                // zero when an older report carried none of these keys.
                report.boot_report.removal_com_created = parsed.device_removal.com_created;
                report.boot_report.removal_com_reused = parsed.device_removal.com_reused;
                report.boot_report.removal_com_resident = parsed.device_removal.com_resident;
                report.boot_report.removal_com_swept = parsed.device_removal.com_swept;
                report.boot_report.removal_com_ceiling_refused =
                    parsed.device_removal.com_ceiling_refused;
            }
            // Issue #1201: the armed environment switches, carried only when
            // the report states them so an older report keeps its shape.
            if (parsed.armed_env_switches.present) {
                report.boot_report.has_armed_env_switches = true;
                report.boot_report.armed_env_switches_count = parsed.armed_env_switches.count;
                for (const runtime::BootArmedEnvSwitch& armed :
                     parsed.armed_env_switches.switches) {
                    report.boot_report.armed_env_switches.push_back(
                        DiagnoseArmedEnvSwitch{armed.name, armed.value});
                }
            }
        } else {
            report.boot_report.state = "malformed";
            report.boot_report.error = parse_error.empty()
                                           ? std::string("the boot report was refused")
                                           : parse_error;
        }
    } else if (!options.report_path.empty()) {
        report.boot_report.state = "missing";
    }

    const std::vector<std::string> lines = SplitLines(log_text);
    std::map<std::string, uint64_t> stubs;
    std::map<std::pair<std::string, std::string>, RefusalClass> classes;
    SyncAccumulator sync;
    std::map<uint32_t, ThreadState> threads;
    FaultAccumulator fault_seen;
    FaultInfo fault;
    // Issue #758: the memory class and the device-lost observation the run's
    // own log lines name, fed to the crash classifier.
    std::string memory_class;
    bool device_lost_observed = false;

    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        ParseStubLine(line, &stubs);
        ParseRefusalLine(line, &classes);
        ParseSyncLine(line, &sync);
        ParseFirstChanceLine(line, i, &fault_seen);
        if (fault_seen.seen && fault_seen.line_index == i) {
            // A later fatal fault is the terminating one: the stack lines
            // below it replace whatever an earlier armed fault collected.
            fault.guest_stack.clear();
            fault.host_stack.clear();
            fault.guest_rva.clear();
        }
        ParseLastShimLine(line, &fault);
        if (Contains(line, "pipeline-cache records: ")) {
            report.pso_cache_summary = Trim(line);
        }
        // Issue #616: one line per host compile the stall bound refused.
        if (Contains(line, "[Blackwall][pipeline] compile_stalled ")) {
            ++report.stalled_compiles;
        }
        // Issue #768: one line per silent null engine the run fell back to.
        if (Contains(line, "[Blackwall][xaudio2_9] silent output fallback:")) {
            ++report.silent_audio_fallbacks;
        }
        // Issue #758: the commit classes the runner's own lines name. The
        // commit valve at or over its ceiling is the commit limit; the F57
        // shed names the commit-headroom floor.
        if (Contains(line, "[Blackwall][commit-valve]") &&
            (Contains(line, "state=at-limit") || Contains(line, "state=over-limit"))) {
            memory_class = "commit-limit";
        } else if (Contains(line, "commit-headroom shed") && memory_class.empty()) {
            memory_class = "commit-headroom";
        }
        // Only the trap's removal observation counts, never its startup arming
        // notice (`[Blackwall][device-lost] trap installed`), so a clean run
        // with BLACKWALL_D3D_LOST_TRAP armed keeps its pre-#758 report.
        if (Contains(line, "[Blackwall][device-lost] thread ")) device_lost_observed = true;
        if (fault_seen.seen && i > fault_seen.line_index) {
            if (Contains(line, "[Blackwall][av-trace] stack[")) {
                ParseStackLine(line, &fault);
            } else {
                std::string frame;
                if (ParseAvTraceHostFrame(line, &frame) &&
                    std::find(fault.host_stack.begin(), fault.host_stack.end(), frame) ==
                        fault.host_stack.end()) {
                    fault.host_stack.push_back(std::move(frame));
                }
            }
        }
    }

    ParseThreadSampleLines(lines, &threads);
    ParseCrashReportLines(lines, &fault);
    ParseBootTraceLines(lines, &fault);

    if (fault_seen.seen) {
        fault.present = true;
        if (fault.code == 0) fault.code = fault_seen.code;
        if (fault.address.empty()) fault.address = fault_seen.address;
        if (fault.rip.empty()) fault.rip = fault_seen.rip;
    }
    if (fault.present && fault.code == 0) fault.code = fault_seen.code;
    // The crash report prints the RVA itself; a fault that only the tracer saw
    // still has one, and the guest window is the runner's own constant, not a
    // title-specific offset.
    if (fault.guest_rva.empty() && !fault.rip.empty()) {
        const uint64_t rip = std::strtoull(fault.rip.c_str(), nullptr, 0);
        if (rip >= kGuestBase && rip < kGuestLimit) {
            char buffer[24] = {};
            std::snprintf(buffer, sizeof(buffer), "0x%llx",
                          static_cast<unsigned long long>(rip - kGuestBase));
            fault.guest_rva = buffer;
        }
    }
    fault.code_name = ExceptionName(fault.code);
    report.fault = fault;

    for (const auto& entry : stubs) {
        StubHit hit;
        hit.symbol = entry.first;
        hit.hits = entry.second;
        report.stubs.push_back(std::move(hit));
    }
    std::sort(report.stubs.begin(), report.stubs.end(), [](const StubHit& a, const StubHit& b) {
        if (a.hits != b.hits) return a.hits > b.hits;
        return a.symbol < b.symbol;
    });

    for (auto& entry : classes) {
        report.refusals.push_back(std::move(entry.second));
    }
    std::sort(report.refusals.begin(), report.refusals.end(),
              [](const RefusalClass& a, const RefusalClass& b) {
                  if (a.count != b.count) return a.count > b.count;
                  if (a.category != b.category) return a.category < b.category;
                  return a.reason < b.reason;
              });

    // The sampler's last state per thread is the parked state; a handle in rcx
    // is the wait's first argument, so it names the object the thread parks on.
    std::map<std::string, uint64_t> waiters_by_handle;
    for (const auto& entry : threads) {
        if (!entry.second.rcx.empty()) waiters_by_handle[entry.second.rcx] += 1;
    }
    for (SyncObject& object : sync.objects) {
        if (object.kind != "semaphore" && object.kind != "event") continue;
        if (object.initial != 0) continue;
        if (object.signals != 0) continue;
        auto it = waiters_by_handle.find(object.handle);
        object.waiters = it == waiters_by_handle.end() ? 0 : it->second;
        report.unreleased.push_back(object);
    }
    const auto kind_rank = [](const std::string& kind) {
        if (kind == "semaphore") return 0;
        if (kind == "event") return 1;
        return 2;
    };
    std::sort(report.unreleased.begin(), report.unreleased.end(),
              [&kind_rank](const SyncObject& a, const SyncObject& b) {
                  if (a.waiters != b.waiters) return a.waiters > b.waiters;
                  const int rank_a = kind_rank(a.kind);
                  const int rank_b = kind_rank(b.kind);
                  if (rank_a != rank_b) return rank_a < rank_b;
                  return a.handle < b.handle;
              });

    RankWaitGroups(threads, &report.wait_groups);
    BuildFindings(&report);
    report.verdict = BuildVerdict(report);
    report.crash_classification =
        ClassifyDiagnoseEvidence(report, outcome, memory_class, device_lost_observed);
    return report;
}

// ---------------------------------------------------------------------------
// The bounded boot's argument list (issue #769)
// ---------------------------------------------------------------------------

void AppendBootLaunchFlags(bool safe_mode, const std::string& profile_path,
                           const std::string& package_drive,
                           std::vector<std::string>* args) {
    if (safe_mode) args->push_back("--safe-mode");
    if (!profile_path.empty()) {
        args->push_back("--profile");
        args->push_back(profile_path);
    }
    if (!package_drive.empty()) {
        args->push_back("--package-drive");
        args->push_back(package_drive);
    }
}

std::vector<std::string> BuildDiagnoseBootArgs(const DiagnoseOptions& options) {
    std::vector<std::string> args = {"boot",
                                     options.package,
                                     "--headless",
                                     "--in-process",
                                     options.prefer_warp ? "--warp" : "--gpu",
                                     "--boot-trace",
                                     "--import-routing",
                                     "--tls-slot0-redirect",
                                     "--trace",
                                     "--frames",
                                     std::to_string(options.frames)};
    AppendBootLaunchFlags(options.safe_mode, options.profile_path, options.package_drive,
                          &args);
    // Issue #848: the bounded boot writes its own report at this path, the
    // input the classifier prefers over the log scrape. An empty path appends
    // nothing, so the argument list stays the one the command always built.
    if (!options.report_path.empty()) {
        args.push_back("--report");
        args.push_back(options.report_path);
    }
    return args;
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------

std::string FormatDiagnoseJson(const DiagnoseReport& report) {
    using blackwall::diag::Json;
    Json root = Json::MakeObject();
    root.Set("schema", Json::MakeString("blackwall.diagnose/1"));
    root.Set("package", Json::MakeString(report.package));
    root.Set("verdict", Json::MakeString(report.verdict));

    // Issue #769: the launch flags the bounded boot ran with, always present
    // with their defaults when no flag was given.
    Json boot_flags = Json::MakeObject();
    boot_flags.Set("safe_mode", Json::MakeBool(report.boot_flags.safe_mode));
    boot_flags.Set("profile", Json::MakeString(report.boot_flags.profile));
    boot_flags.Set("package_drive", Json::MakeString(report.boot_flags.package_drive));
    boot_flags.Set("frames", Json::MakeNumber(static_cast<double>(report.boot_flags.frames)));
    root.Set("boot_flags", std::move(boot_flags));

    Json boot = Json::MakeObject();
    boot.Set("ran", Json::MakeBool(report.boot.ran));
    boot.Set("timed_out", Json::MakeBool(report.boot.timed_out));
    boot.Set("exit_code", Json::MakeNumber(static_cast<double>(report.boot.exit_code)));
    // Issue #617: the key is emitted only for a stall exit, so a non-stall
    // diagnose JSON is byte-identical to the one before the watchdog existed.
    if (!report.boot_exit_class.empty()) {
        boot.Set("exit_class", Json::MakeString(report.boot_exit_class));
    }
    boot.Set("wall_ms", Json::MakeNumber(static_cast<double>(report.boot.wall_ms)));
    boot.Set("log_path", Json::MakeString(report.boot.log_path));
    root.Set("boot", std::move(boot));

    Json artifacts = Json::MakeObject();
    artifacts.Set("dxil_modules", Json::MakeNumber(static_cast<double>(report.artifacts.dxil_modules)));
    artifacts.Set("pso_states", Json::MakeNumber(static_cast<double>(report.artifacts.pso_states)));
    artifacts.Set("minidumps", Json::MakeNumber(static_cast<double>(report.artifacts.minidumps)));
    root.Set("artifacts", std::move(artifacts));
    root.Set("pso_cache_summary", Json::MakeString(report.pso_cache_summary));
    root.Set("stalled_compiles", Json::MakeNumber(static_cast<double>(report.stalled_compiles)));

    Json fault = Json::MakeObject();
    fault.Set("present", Json::MakeBool(report.fault.present));
    fault.Set("code", Json::MakeString(HexString(report.fault.code)));
    fault.Set("code_name", Json::MakeString(ExceptionName(report.fault.code)));
    fault.Set("address", Json::MakeString(report.fault.address));
    fault.Set("rip", Json::MakeString(report.fault.rip));
    fault.Set("guest_rva", Json::MakeString(report.fault.guest_rva));
    Json guest_stack = Json::MakeArray();
    for (const std::string& frame : report.fault.guest_stack) {
        guest_stack.Push(Json::MakeString(frame));
    }
    fault.Set("guest_stack", std::move(guest_stack));
    Json host_stack = Json::MakeArray();
    for (const std::string& frame : report.fault.host_stack) {
        host_stack.Push(Json::MakeString(frame));
    }
    fault.Set("host_stack", std::move(host_stack));
    fault.Set("last_shim_result", Json::MakeString(report.fault.last_shim));
    fault.Set("last_call", Json::MakeString(report.fault.last_call));
    fault.Set("last_import", Json::MakeString(report.fault.last_import));
    fault.Set("last_import_route", Json::MakeString(report.fault.last_import_route));
    fault.Set("boot_trace", Json::MakeString(report.fault.boot_trace));
    root.Set("fault", std::move(fault));

    Json evidence = Json::MakeObject();
    evidence.Set("present", Json::MakeBool(report.crash_evidence.present));
    evidence.Set("schema", Json::MakeString(report.crash_evidence.schema));
    evidence.Set("phase", Json::MakeString(report.crash_evidence.phase));
    evidence.Set("exception_code", Json::MakeString(report.crash_evidence.exception_code));
    evidence.Set("exception_name", Json::MakeString(report.crash_evidence.exception_name));
    evidence.Set("address_class", Json::MakeString(report.crash_evidence.address_class));
    evidence.Set("module", Json::MakeString(report.crash_evidence.module));
    evidence.Set("module_offset", Json::MakeString(report.crash_evidence.module_offset));
    evidence.Set("dump_written", Json::MakeBool(report.crash_evidence.dump_written));
    Json evidence_frames = Json::MakeArray();
    for (const std::string& frame : report.crash_evidence.frames) {
        evidence_frames.Push(Json::MakeString(frame));
    }
    evidence.Set("frames", std::move(evidence_frames));
    Json evidence_switches = Json::MakeArray();
    for (const std::string& name : report.crash_evidence.switches) {
        evidence_switches.Push(Json::MakeString(name));
    }
    evidence.Set("switches", std::move(evidence_switches));
    // Issue #766: the additive objects are emitted only when the record carried
    // them, so an older or malformed record keeps the pre-#766 JSON shape.
    if (report.crash_evidence.av_trace.present) {
        const AvTraceEvidence& av = report.crash_evidence.av_trace;
        Json av_json = Json::MakeObject();
        av_json.Set("enabled", Json::MakeBool(av.enabled));
        av_json.Set("readable", Json::MakeBool(av.readable));
        av_json.Set("recorded", Json::MakeNumber(static_cast<double>(av.recorded)));
        Json av_entries = Json::MakeArray();
        for (const AvTraceEvidenceEntry& entry : av.entries) {
            Json row = Json::MakeObject();
            row.Set("seq", Json::MakeNumber(static_cast<double>(entry.seq)));
            row.Set("api", Json::MakeString(entry.api));
            row.Set("detail", Json::MakeString(entry.detail));
            row.Set("result", Json::MakeString(entry.result));
            av_entries.Push(std::move(row));
        }
        av_json.Set("entries", std::move(av_entries));
        evidence.Set("av_trace", std::move(av_json));
    }
    if (report.crash_evidence.dred.present) {
        const DredEvidence& dred = report.crash_evidence.dred;
        Json dred_json = Json::MakeObject();
        dred_json.Set("armed", Json::MakeBool(dred.armed));
        dred_json.Set("capture_requested", Json::MakeBool(dred.capture_requested));
        dred_json.Set("readable", Json::MakeBool(dred.readable));
        dred_json.Set("settings", Json::MakeBool(dred.settings));
        dred_json.Set("settings1", Json::MakeBool(dred.settings1));
        dred_json.Set("auto_breadcrumbs", Json::MakeBool(dred.auto_breadcrumbs));
        dred_json.Set("page_fault", Json::MakeBool(dred.page_fault));
        dred_json.Set("breadcrumb_context", Json::MakeBool(dred.breadcrumb_context));
        evidence.Set("dred", std::move(dred_json));
    }
    root.Set("crash_evidence", std::move(evidence));

    // Issue #848: the bounded boot's own report, emitted only when a report
    // was requested or found, so an older fixture keeps the pre-#848 JSON.
    if (!report.boot_report.state.empty()) {
        const BootReportInfo& boot_report = report.boot_report;
        Json object = Json::MakeObject();
        object.Set("state", Json::MakeString(boot_report.state));
        if (!boot_report.error.empty()) object.Set("error", Json::MakeString(boot_report.error));
        if (boot_report.present) {
            object.Set("exit_class", Json::MakeString(boot_report.exit_class));
            if (boot_report.has_frames_presented) {
                object.Set("frames_presented",
                           Json::MakeNumber(static_cast<double>(boot_report.frames_presented)));
            }
            if (boot_report.has_max_frames_stops) {
                object.Set("max_frames_stops",
                           Json::MakeNumber(static_cast<double>(boot_report.max_frames_stops)));
            }
            object.Set("fault_class", Json::MakeString(boot_report.fault_class));
            object.Set("fault_code", Json::MakeString(boot_report.fault_code));
            // Issue #1208: emitted only when the report carried a stage mark.
            if (!boot_report.last_stage.empty()) {
                object.Set("last_stage", Json::MakeString(boot_report.last_stage));
            }
            object.Set("device_lost", Json::MakeBool(boot_report.device_lost));
            object.Set("device_lost_reason", Json::MakeString(boot_report.device_lost_reason));
            // Issue #1109: the removal snapshot, emitted only when the boot
            // report carried one, so an older fixture keeps its shape.
            if (boot_report.has_device_removal) {
                Json removal = Json::MakeObject();
                removal.Set("tracked_gpu_bytes",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_tracked_gpu_bytes)));
                removal.Set("gpu_budget_bytes",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_gpu_budget_bytes)));
                removal.Set("gpu_usage_bytes",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_gpu_usage_bytes)));
                removal.Set("peak_commit_bytes",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_peak_commit_bytes)));
                removal.Set("rss_bytes",
                            Json::MakeNumber(static_cast<double>(boot_report.removal_rss_bytes)));
                removal.Set("frames_presented",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_frames_presented)));
                removal.Set("in_flight_compiles",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_in_flight_compiles)));
                removal.Set("ms_since_boot",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_ms_since_boot)));
                removal.Set("compiles_created",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_compiles_created)));
                // Issue #1223: the COM cache-record counters at that removal.
                removal.Set("com_created",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_com_created)));
                removal.Set("com_reused",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_com_reused)));
                removal.Set("com_resident",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_com_resident)));
                removal.Set("com_swept",
                            Json::MakeNumber(
                                static_cast<double>(boot_report.removal_com_swept)));
                removal.Set("com_ceiling_refused",
                            Json::MakeNumber(static_cast<double>(
                                boot_report.removal_com_ceiling_refused)));
                object.Set("device_removal", std::move(removal));
            }
            // Issue #1201: the armed environment switches, emitted only when
            // the boot report carried them so an older fixture keeps its shape.
            if (boot_report.has_armed_env_switches) {
                Json armed_json = Json::MakeObject();
                armed_json.Set(
                    "count",
                    Json::MakeNumber(static_cast<double>(boot_report.armed_env_switches_count)));
                Json armed_list = Json::MakeArray();
                for (const DiagnoseArmedEnvSwitch& armed : boot_report.armed_env_switches) {
                    Json entry = Json::MakeObject();
                    entry.Set("name", Json::MakeString(armed.name));
                    entry.Set("value", Json::MakeString(armed.value));
                    armed_list.Push(std::move(entry));
                }
                armed_json.Set("switches", std::move(armed_list));
                object.Set("armed_env_switches", std::move(armed_json));
            }
        }
        root.Set("boot_report", std::move(object));
    }

    // Issue #954: the unclean-end marker, emitted only when it parsed, so a
    // switch-unset, missing-marker or malformed-marker run keeps the
    // pre-#954 JSON unchanged.
    if (report.unclean_end.present) {
        Json unclean_end = Json::MakeObject();
        unclean_end.Set("present", Json::MakeBool(true));
        unclean_end.Set("boot_id", Json::MakeString(report.unclean_end.boot_id));
        unclean_end.Set("started_unix_ms",
                        Json::MakeNumber(static_cast<double>(report.unclean_end.started_unix_ms)));
        unclean_end.Set("safe_mode", Json::MakeBool(report.unclean_end.safe_mode));
        root.Set("unclean_end", std::move(unclean_end));
    }

    // Issue #758: the crash classification, emitted only when a rule matched,
    // so a clean run's JSON is unchanged. Issue #1106 adds the ordered events
    // list while the class, confidence and evidence members keep the first
    // match's values.
    if (report.crash_classification.matched) {
        Json classification = Json::MakeObject();
        classification.Set(
            "class",
            Json::MakeString(runtime::CrashClassName(report.crash_classification.crash_class)));
        classification.Set(
            "confidence",
            Json::MakeString(runtime::CrashConfidenceName(report.crash_classification.confidence)));
        classification.Set("evidence", Json::MakeString(report.crash_classification.evidence));
        Json events = Json::MakeArray();
        for (const runtime::CrashClassificationEvent& event :
             report.crash_classification.events) {
            Json row = Json::MakeObject();
            row.Set("row", Json::MakeNumber(static_cast<double>(event.row)));
            row.Set("class", Json::MakeString(runtime::CrashClassName(event.crash_class)));
            row.Set("confidence",
                    Json::MakeString(runtime::CrashConfidenceName(event.confidence)));
            row.Set("evidence", Json::MakeString(event.evidence));
            events.Push(std::move(row));
        }
        classification.Set("events", std::move(events));
        root.Set("crash_classification", std::move(classification));
    }

    Json refusals = Json::MakeArray();
    for (const RefusalClass& refusal : report.refusals) {
        Json row = Json::MakeObject();
        row.Set("category", Json::MakeString(refusal.category));
        row.Set("reason", Json::MakeString(refusal.reason));
        row.Set("count", Json::MakeNumber(static_cast<double>(refusal.count)));
        row.Set("example", Json::MakeString(refusal.example));
        refusals.Push(std::move(row));
    }
    root.Set("refusals", std::move(refusals));

    Json unreleased = Json::MakeArray();
    for (const SyncObject& object : report.unreleased) {
        Json row = Json::MakeObject();
        row.Set("kind", Json::MakeString(object.kind));
        row.Set("handle", Json::MakeString(object.handle));
        row.Set("caller", Json::MakeString(object.caller));
        row.Set("initial", Json::MakeNumber(static_cast<double>(object.initial)));
        row.Set("signals", Json::MakeNumber(static_cast<double>(object.signals)));
        row.Set("waiters", Json::MakeNumber(static_cast<double>(object.waiters)));
        unreleased.Push(std::move(row));
    }
    root.Set("unreleased_sync", std::move(unreleased));

    Json wait_chains = Json::MakeArray();
    for (const WaitGroup& group : report.wait_groups) {
        Json row = Json::MakeObject();
        row.Set("threads", Json::MakeNumber(static_cast<double>(group.threads)));
        row.Set("rip", Json::MakeString(group.rip));
        row.Set("wait_handle", Json::MakeString(group.wait_handle));
        row.Set("chain", Json::MakeString(group.chain));
        wait_chains.Push(std::move(row));
    }
    root.Set("wait_chains", std::move(wait_chains));

    Json stubs = Json::MakeArray();
    for (const StubHit& stub : report.stubs) {
        Json row = Json::MakeObject();
        row.Set("symbol", Json::MakeString(stub.symbol));
        row.Set("hits", Json::MakeNumber(static_cast<double>(stub.hits)));
        stubs.Push(std::move(row));
    }
    root.Set("stubs", std::move(stubs));

    Json findings = Json::MakeArray();
    for (size_t i = 0; i < report.findings.size(); ++i) {
        const Finding& finding = report.findings[i];
        Json row = Json::MakeObject();
        row.Set("rank", Json::MakeNumber(static_cast<double>(i + 1)));
        row.Set("kind", Json::MakeString(finding.kind));
        row.Set("score", Json::MakeNumber(static_cast<double>(finding.score)));
        row.Set("title", Json::MakeString(finding.title));
        row.Set("detail", Json::MakeString(finding.detail));
        findings.Push(std::move(row));
    }
    root.Set("ranked_findings", std::move(findings));
    return root.Dump();
}

// ---------------------------------------------------------------------------
// Markdown
// ---------------------------------------------------------------------------

std::string FormatDiagnoseMarkdown(const DiagnoseReport& report) {
    std::ostringstream out;
    out << "# Blackwall diagnose report\n\n";
    out << "- Package: `" << report.package << "`\n";
    out << "- Boot: " << (report.boot.ran ? "ran" : "not started");
    if (report.boot.timed_out) out << ", timed out";
    else if (report.boot.ran) out << ", exit code " << report.boot.exit_code;
    // Issue #617: appended only for a stall exit (empty for every other run),
    // so non-stall Markdown is byte-identical to the pre-#617 report.
    if (!report.boot_exit_class.empty()) out << ", exit class " << report.boot_exit_class;
    out << ", " << report.boot.wall_ms << " ms\n";
    if (!report.boot.log_path.empty()) out << "- Log: `" << report.boot.log_path << "`\n";
    const std::string profile_text =
        report.boot_flags.profile.empty()
            ? std::string("-")
            : "`" + CodeText(report.boot_flags.profile) + "`";
    out << "- Boot flags: safe mode " << (report.boot_flags.safe_mode ? "on" : "off")
        << ", profile " << profile_text << ", package drive "
        << (report.boot_flags.package_drive.empty()
                ? std::string("-")
                : "`" + CodeText(report.boot_flags.package_drive) + "`")
        << ", frames " << report.boot_flags.frames << "\n";
    out << "- Artifacts: " << report.artifacts.dxil_modules << " DXIL module(s), "
        << report.artifacts.pso_states << " refused PSO state(s), "
        << report.artifacts.minidumps << " minidump(s)\n";
    // Issue #848: one line names the bounded boot's own report or why it is
    // absent, printed only when a report was requested or found, so an older
    // fixture keeps the pre-#848 Markdown.
    if (!report.boot_report.state.empty()) {
        out << "- Boot report: ";
        if (report.boot_report.present) {
            const std::string code_text = report.boot_report.fault_code.empty()
                                              ? std::string("none")
                                              : CodeText(report.boot_report.fault_code);
            out << "parsed, exit class `" << CodeText(report.boot_report.exit_class) << "`";
            if (report.boot_report.has_frames_presented) {
                out << ", frames " << report.boot_report.frames_presented;
            }
            if (report.boot_report.has_max_frames_stops) {
                out << ", max frames stops " << report.boot_report.max_frames_stops;
            }
            out << ", fault class `" << CodeText(report.boot_report.fault_class)
                << "`, fault code `" << code_text << "`";
            // Issue #1208: the last boot stage reached, printed once when the
            // report carried one, so an older fixture keeps its Markdown.
            if (!report.boot_report.last_stage.empty()) {
                out << ", last stage `" << CodeText(report.boot_report.last_stage) << "`";
            }
            out << ", device lost "
                << (report.boot_report.device_lost ? "yes" : "no") << " ("
                << CodeText(report.boot_report.device_lost_reason) << ")";
            // Issue #1109: the same device-removal line names the memory and
            // frame figures captured at that removal, printed only when the
            // report carried them.
            if (report.boot_report.has_device_removal) {
                out << ", removal snapshot " << RemovalSnapshotText(report.boot_report);
            }
            // Issue #1201: the armed environment switches, printed once when
            // the report carried them, so an older fixture keeps its Markdown.
            if (report.boot_report.has_armed_env_switches) {
                out << ", armed env switches " << report.boot_report.armed_env_switches_count;
                if (!report.boot_report.armed_env_switches.empty()) {
                    out << " (";
                    for (size_t i = 0; i < report.boot_report.armed_env_switches.size(); ++i) {
                        const DiagnoseArmedEnvSwitch& armed =
                            report.boot_report.armed_env_switches[i];
                        if (i != 0) out << ", ";
                        out << "`" << CodeText(armed.name) << "=" << CodeText(armed.value)
                            << "`";
                    }
                    out << ")";
                }
            }
        } else if (report.boot_report.state == "missing") {
            out << "missing (the bounded boot wrote no report)";
        } else {
            out << "malformed (" << LineText(report.boot_report.error) << ")";
        }
        out << "\n";
    }
    out << "\n**Verdict.** " << report.verdict << "\n";
    // Issue #758: the crash class beside the verdict, printed only when a rule
    // matched, so a clean run's Markdown is unchanged. Issue #1106 prints one
    // secondary line with every matched class only when more than one matched.
    if (report.crash_classification.matched) {
        out << "**Crash class.** `"
            << runtime::CrashClassName(report.crash_classification.crash_class)
            << "` (confidence "
            << runtime::CrashConfidenceName(report.crash_classification.confidence) << "): "
            << LineText(report.crash_classification.evidence) << "\n";
        if (report.crash_classification.events.size() > 1) {
            out << "**Crash classes.** " << report.crash_classification.events.size()
                << " matched:";
            for (size_t i = 0; i < report.crash_classification.events.size(); ++i) {
                const runtime::CrashClassificationEvent& event =
                    report.crash_classification.events[i];
                out << (i == 0 ? " " : "; ") << "[row " << event.row << "] `"
                    << runtime::CrashClassName(event.crash_class) << "` (confidence "
                    << runtime::CrashConfidenceName(event.confidence) << "): "
                    << LineText(event.evidence);
            }
            out << "\n";
        }
    }
    // Issue #954: the unclean-end marker, emitted only when it parsed, so a
    // switch-unset, missing-marker or malformed-marker run keeps the
    // pre-#954 Markdown unchanged.
    if (report.unclean_end.present) {
        out << "**Unclean end.** previous boot `" << CodeText(report.unclean_end.boot_id)
            << "` started at " << report.unclean_end.started_unix_ms
            << " ms, safe mode " << (report.unclean_end.safe_mode ? "on" : "off") << "\n";
    }

    out << "\n## Ranked findings\n\n";
    if (report.findings.empty()) {
        out << "No finding was recorded.\n";
    } else {
        out << "| # | Score | Kind | Finding |\n";
        out << "|---:|---:|---|---|\n";
        for (size_t i = 0; i < report.findings.size(); ++i) {
            const Finding& finding = report.findings[i];
            out << "| " << (i + 1) << " | " << finding.score << " | " << Cell(finding.kind)
                << " | " << Cell(finding.title);
            if (!finding.detail.empty()) out << " - " << Cell(finding.detail);
            out << " |\n";
        }
    }

    out << "\n## Terminating fault\n\n";
    if (!report.fault.present) {
        out << "No terminating fault was recorded.\n";
    } else {
        out << "- Code: " << report.fault.code_name << " (" << HexString(report.fault.code) << ")\n";
        if (!report.fault.address.empty()) out << "- Address: `" << report.fault.address << "`\n";
        if (!report.fault.rip.empty()) out << "- Rip: `" << report.fault.rip << "`\n";
        if (!report.fault.guest_rva.empty()) out << "- Guest RVA: `" << report.fault.guest_rva << "`\n";
        if (!report.fault.last_shim.empty()) {
            out << "- Last shim result: `" << report.fault.last_shim << "`\n";
        }
        if (!report.fault.last_import.empty()) {
            out << "- Last import: `" << report.fault.last_import << "`";
            if (!report.fault.last_import_route.empty()) {
                out << " [" << report.fault.last_import_route << "]";
            }
            out << "\n";
        }
        if (!report.fault.last_call.empty()) {
            out << "- Last routed call: `" << report.fault.last_call << "`\n";
        }
        out << "\n**Guest stack**\n\n";
        if (report.fault.guest_stack.empty()) out << "None recorded.\n";
        for (const std::string& frame : report.fault.guest_stack) {
            out << "- `" << frame << "`\n";
        }
        out << "\n**Host stack**\n\n";
        if (report.fault.host_stack.empty()) out << "None recorded.\n";
        for (const std::string& frame : report.fault.host_stack) {
            out << "- `" << frame << "`\n";
        }
        if (!report.fault.boot_trace.empty()) {
            out << "\n**Start-up trace**\n\n```\n" << report.fault.boot_trace << "\n```\n";
        }
    }

    out << "\n## Crash evidence record\n\n";
    if (!report.crash_evidence.present) {
        out << "No crash evidence record was found.\n";
    } else {
        // The record's strings come from a file outside this process, so every
        // one printed here is folded to one line with no backtick.
        out << "- Schema: `" << CodeText(report.crash_evidence.schema) << "`\n";
        out << "- Phase: `" << CodeText(report.crash_evidence.phase) << "`\n";
        out << "- Exception: " << LineText(report.crash_evidence.exception_name) << " ("
            << LineText(report.crash_evidence.exception_code) << ")\n";
        out << "- Address class: " << LineText(report.crash_evidence.address_class) << "\n";
        if (!report.crash_evidence.module.empty()) {
            out << "- Module: `" << CodeText(report.crash_evidence.module) << "`+"
                << CodeText(report.crash_evidence.module_offset) << "\n";
        }
        out << "- Dump written: " << (report.crash_evidence.dump_written ? "yes" : "no") << "\n";
        if (!report.crash_evidence.frames.empty()) {
            out << "- Frames: " << report.crash_evidence.frames.size() << "\n";
        }
        if (!report.crash_evidence.switches.empty()) {
            out << "- Switches:";
            for (const std::string& name : report.crash_evidence.switches) {
                out << " `" << CodeText(name) << "`";
            }
            out << "\n";
        }
        // Issue #766: one line each for the AV trace ring tail and the DRED
        // capture state, printed only when the record carried the object.
        if (report.crash_evidence.av_trace.present) {
            const AvTraceEvidence& av = report.crash_evidence.av_trace;
            out << "- AV trace: ";
            if (!av.enabled) {
                out << "not armed\n";
            } else if (!av.readable) {
                out << "unreadable (ring lock held)\n";
            } else if (av.entries.empty()) {
                out << "armed, no entries of " << av.recorded << " recorded\n";
            } else {
                const AvTraceEvidenceEntry& newest = av.entries.back();
                out << av.entries.size() << " entries of " << av.recorded << " recorded";
                if (!newest.api.empty()) out << ", newest `" << CodeText(newest.api) << "`";
                if (!newest.result.empty()) out << " -> `" << CodeText(newest.result) << "`";
                if (!newest.detail.empty()) out << " (" << CodeText(newest.detail) << ")";
                out << "\n";
            }
        }
        if (report.crash_evidence.dred.present) {
            const DredEvidence& dred = report.crash_evidence.dred;
            out << "- DRED: ";
            if (!dred.readable) {
                out << "unreadable (state lock held)\n";
            } else {
                out << (dred.armed ? "armed" : "not armed") << ", "
                    << (dred.capture_requested ? "capture requested" : "no capture requested");
                if (dred.capture_requested) {
                    out << " (settings " << (dred.settings ? "present" : "absent")
                        << ", Settings1 " << (dred.settings1 ? "present" : "absent")
                        << ", breadcrumb context " << (dred.breadcrumb_context ? "on" : "off")
                        << ")";
                }
                out << "\n";
            }
        }
    }

    out << "\n## Refusal classes\n\n";
    if (!report.pso_cache_summary.empty()) {
        out << "Run totals: `" << report.pso_cache_summary << "`\n\n";
    }
    if (report.stalled_compiles != 0) {
        out << "Stalled host compiles (the stall bound refused them): "
            << report.stalled_compiles << "\n\n";
    }
    if (report.refusals.empty()) {
        out << "No refusal class was recorded.\n";
    } else {
        out << "| # | Count | Category | Reason |\n";
        out << "|---:|---:|---|---|\n";
        for (size_t i = 0; i < report.refusals.size(); ++i) {
            const RefusalClass& refusal = report.refusals[i];
            out << "| " << (i + 1) << " | " << refusal.count << " | "
                << Cell(refusal.category) << " | " << Cell(refusal.reason) << " |\n";
        }
        out << "\nFirst example per class:\n\n";
        for (const RefusalClass& refusal : report.refusals) {
            out << "- **" << Cell(refusal.category) << " / " << Cell(refusal.reason) << "**: `"
                << refusal.example << "`\n";
        }
    }

    out << "\n## Unreleased sync objects\n\n";
    if (report.unreleased.empty()) {
        out << "Every object created with no initial count was signalled.\n";
    } else {
        out << "| # | Waiters | Kind | Handle | Signals | Created by |\n";
        out << "|---:|---:|---|---|---:|---|\n";
        const size_t shown = std::min<size_t>(report.unreleased.size(), 24);
        for (size_t i = 0; i < shown; ++i) {
            const SyncObject& object = report.unreleased[i];
            out << "| " << (i + 1) << " | " << object.waiters << " | " << object.kind << " | `"
                << object.handle << "` | " << object.signals << " | " << Cell(object.caller)
                << " |\n";
        }
        if (report.unreleased.size() > shown) {
            out << "\n" << (report.unreleased.size() - shown)
                << " more are in the JSON document.\n";
        }
    }

    out << "\n## Parked thread wait chains\n\n";
    if (report.wait_groups.empty()) {
        out << "No thread sample was recorded.\n";
    } else {
        out << "| # | Threads | Last rip | Wait handle | Chain |\n";
        out << "|---:|---:|---|---|---|\n";
        const size_t shown = std::min<size_t>(report.wait_groups.size(), 20);
        for (size_t i = 0; i < shown; ++i) {
            const WaitGroup& group = report.wait_groups[i];
            out << "| " << (i + 1) << " | " << group.threads << " | `" << group.rip << "` | `"
                << group.wait_handle << "` | " << Cell(group.chain) << " |\n";
        }
        if (report.wait_groups.size() > shown) {
            out << "\n" << (report.wait_groups.size() - shown)
                << " more are in the JSON document.\n";
        }
    }

    out << "\n## Stubbed imports\n\n";
    if (report.stubs.empty()) {
        out << "No stub thunk was hit.\n";
    } else {
        out << "| # | Hits | Import |\n";
        out << "|---:|---:|---|\n";
        for (size_t i = 0; i < report.stubs.size(); ++i) {
            out << "| " << (i + 1) << " | " << report.stubs[i].hits << " | `"
                << Cell(report.stubs[i].symbol) << "` |\n";
        }
    }
    return out.str();
}

// ---------------------------------------------------------------------------
// Offline classification from a saved run directory (issue #1200)
// ---------------------------------------------------------------------------

namespace {

bool RegularFileExists(const std::filesystem::path& path) {
    std::error_code error;
    return std::filesystem::is_regular_file(path, error) && !error;
}

struct CrashEvidenceFile {
    bool found = false;
    std::string relative;
    std::string text;
};

// The newest blackwall-crash-evidence-<pid>-<tick>-<phase>.json in the run
// directory or its dumps subfolder, or an explicit crash-evidence.json.
CrashEvidenceFile FindOfflineCrashEvidence(const std::filesystem::path& dir) {
    CrashEvidenceFile result;
    const char* const explicit_names[] = {"crash-evidence.json", "dumps/crash-evidence.json"};
    for (const char* name : explicit_names) {
        const std::filesystem::path candidate = dir / name;
        if (RegularFileExists(candidate)) {
            result.found = true;
            result.relative = std::filesystem::path(name).generic_string();
            result.text = runtime::ReadWholeFile(candidate.generic_string());
            return result;
        }
    }
    const std::string prefix = "blackwall-crash-evidence-";
    const std::string suffix = ".json";
    bool found = false;
    unsigned long long best_tick = 0;
    std::string best_name;
    std::string best_relative;
    for (const char* sub : {"", "dumps"}) {
        const std::filesystem::path folder =
            sub[0] == '\0' ? dir : dir / sub;
        std::error_code error;
        for (std::filesystem::directory_iterator it(folder, error), end;
             !error && it != end; it.increment(error)) {
            if (!it->is_regular_file(error)) continue;
            const std::string name = it->path().filename().string();
            if (name.size() <= prefix.size() + suffix.size()) continue;
            if (name.compare(0, prefix.size(), prefix) != 0) continue;
            if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
            const std::string stamp =
                name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
            const size_t first = stamp.find('-');
            if (first == std::string::npos) continue;
            const size_t second = stamp.find('-', first + 1);
            if (second == std::string::npos || second + 1 >= stamp.size()) continue;
            const std::string tick_text = stamp.substr(first + 1, second - first - 1);
            if (tick_text.empty()) continue;
            bool digits = true;
            for (char c : tick_text) {
                if (c < '0' || c > '9') {
                    digits = false;
                    break;
                }
            }
            if (!digits) continue;
            const unsigned long long tick = std::strtoull(tick_text.c_str(), nullptr, 10);
            if (!found || tick > best_tick || (tick == best_tick && name > best_name)) {
                found = true;
                best_tick = tick;
                best_name = name;
                best_relative = sub[0] == '\0' ? name : std::string(sub) + "/" + name;
            }
        }
    }
    if (!found) return result;
    result.found = true;
    result.relative = best_relative;
    result.text = runtime::ReadWholeFile((dir / best_relative).generic_string());
    return result;
}

struct RunEvidenceRead {
    bool found = false;
    std::string relative;
    std::string exit_class;
    bool device_lost = false;
    std::string fault;
};

std::string ClassifierExitClassFromRunEvidence(const std::string& name) {
    if (name == "clean") return "clean";
    if (name == "guest_exit_nonzero") return "guest-exit-nonzero";
    if (name == "guest_timeout") return "timeout";
    if (name == "device_lost") return "host-fault";
    if (name == "boot_error") return "boot-error";
    if (name == "stall") return "stall";
    return std::string();
}

// Parses the optional run-evidence record (`blackwall.playability.evidence/1`).
// A malformed document is refused with the file name and the reason.
bool ReadOfflineRunEvidence(const std::filesystem::path& dir, RunEvidenceRead* out,
                            bool* sought, std::string* error) {
    *sought = false;
    for (const char* name : {"run-evidence.json", "evidence.json"}) {
        const std::filesystem::path candidate = dir / name;
        if (!RegularFileExists(candidate)) continue;
        *sought = true;
        out->found = true;
        out->relative = name;
        const std::string text = runtime::ReadWholeFile(candidate.generic_string());
        blackwall::diag::Json document;
        std::string parse_error;
        if (!blackwall::diag::Json::Parse(text, &document, &parse_error)) {
            *error = "malformed run-evidence record " + out->relative + ": " + parse_error;
            return false;
        }
        if (document.type != blackwall::diag::Json::Type::kObject) {
            *error = "malformed run-evidence record " + out->relative + ": not a JSON object";
            return false;
        }
        if (JsonStringMember(document, "schema") != kRunEvidenceSchema) {
            *error = "malformed run-evidence record " + out->relative +
                     ": unknown schema tag";
            return false;
        }
        const blackwall::diag::Json* boot = document.Find("boot_report");
        if (boot == nullptr || boot->type != blackwall::diag::Json::Type::kObject) {
            *error = "malformed run-evidence record " + out->relative +
                     ": no boot_report object";
            return false;
        }
        const blackwall::diag::Json* exit_class = boot->Find("exit_class");
        if (exit_class != nullptr && exit_class->type == blackwall::diag::Json::Type::kString) {
            out->exit_class = exit_class->text;
        } else if (exit_class != nullptr) {
            *error = "malformed run-evidence record " + out->relative +
                     ": boot_report.exit_class is not a string";
            return false;
        }
        const blackwall::diag::Json* device_lost = boot->Find("device_lost");
        if (device_lost != nullptr && device_lost->type == blackwall::diag::Json::Type::kBool) {
            out->device_lost = device_lost->boolean;
        } else if (device_lost != nullptr) {
            *error = "malformed run-evidence record " + out->relative +
                     ": boot_report.device_lost is not a boolean";
            return false;
        }
        const blackwall::diag::Json* fault = boot->Find("fault");
        if (fault != nullptr && fault->type == blackwall::diag::Json::Type::kString) {
            out->fault = fault->text;
        }
        return true;
    }
    return true;
}

std::string OfflineVerdict(const DiagnoseReport& report) {
    std::ostringstream out;
    out << "Offline classification of the saved run directory";
    if (report.boot_report.present) {
        out << ": boot report exit class " << report.boot_report.exit_class;
    }
    out << ".";
    return out.str();
}

}  // namespace

DiagnoseOfflineResult DiagnoseFromRunDirectory(const std::string& run_dir) {
    DiagnoseOfflineResult result;
    result.exit_code = 1;
    std::error_code ec;
    const std::filesystem::path dir(run_dir);
    if (run_dir.empty() || !std::filesystem::is_directory(dir, ec) || ec) {
        result.error = "the run directory does not exist or is not a directory: " + run_dir;
        result.exit_code = 2;
        return result;
    }

    const bool boot_present = RegularFileExists(dir / "boot-report.json");
    const CrashEvidenceFile crash = FindOfflineCrashEvidence(dir);
    const bool marker_present = RegularFileExists(dir / runtime::kUncleanEndMarkerFileName);
    RunEvidenceRead run_evidence;
    bool run_evidence_sought = false;
    std::string run_evidence_error;
    const bool run_evidence_ok = ReadOfflineRunEvidence(
        dir, &run_evidence, &run_evidence_sought, &run_evidence_error);
    if (!boot_present && !crash.found && !marker_present && !run_evidence_sought) {
        result.error = "the directory holds no run artifacts: " + run_dir;
        result.exit_code = 2;
        return result;
    }
    if (!boot_present) {
        result.error = "missing boot report: boot-report.json";
        return result;
    }

    const std::string boot_text = runtime::ReadWholeFile((dir / "boot-report.json").generic_string());
    runtime::BootReport parsed_boot;
    std::string boot_error;
    if (!runtime::ParseBootReportJson(boot_text, &parsed_boot, &boot_error)) {
        result.error = "malformed boot report boot-report.json: " + boot_error;
        return result;
    }
    if (crash.found) {
        blackwall::diag::Json document;
        std::string parse_error;
        if (!blackwall::diag::Json::Parse(crash.text, &document, &parse_error)) {
            result.error = "malformed crash evidence record " + crash.relative + ": " +
                           parse_error;
            return result;
        }
        if (document.type != blackwall::diag::Json::Type::kObject) {
            result.error = "malformed crash evidence record " + crash.relative +
                           ": not a JSON object";
            return result;
        }
        if (JsonStringMember(document, "schema") != kCrashEvidenceSchema) {
            result.error = "malformed crash evidence record " + crash.relative +
                           ": unknown schema tag";
            return result;
        }
    }
    std::string marker_text;
    if (marker_present) {
        marker_text = runtime::ReadWholeFile((dir / runtime::kUncleanEndMarkerFileName).generic_string());
        runtime::UncleanEndMarker marker;
        std::string marker_error;
        if (!runtime::ParseUncleanEndMarker(marker_text, &marker, &marker_error)) {
            result.error = std::string("malformed unclean-end marker ") +
                           runtime::kUncleanEndMarkerFileName + ": " + marker_error;
            return result;
        }
    }
    if (!run_evidence_ok) {
        result.error = run_evidence_error;
        return result;
    }

    DiagnoseOptions options;
    options.package = dir.filename().generic_string();
    options.report_path = "boot-report.json";
    ArtifactSummary artifacts;
    artifacts.crash_evidence = crash.found ? crash.text : std::string();
    artifacts.boot_report = boot_text;
    artifacts.unclean_end_marker = marker_text;
    const BootOutcome outcome;
    DiagnoseReport report = BuildDiagnoseReport("", options, outcome, artifacts);

    runtime::CrashClassificationInput input =
        BuildCrashClassificationInput(report, outcome, std::string(), false);
    if (run_evidence.found) {
        if (input.boot_exit_class.empty()) {
            input.boot_exit_class = ClassifierExitClassFromRunEvidence(run_evidence.exit_class);
        }
        if (run_evidence.device_lost && !input.device_lost) {
            input.device_lost = true;
            if (input.device_lost_reason.empty() || input.device_lost_reason == "none") {
                input.device_lost_reason = "unknown";
            }
        }
    }
    // The offline path always prints the classifier answer, including the
    // clean-exit row the live path keeps out of its report.
    report.crash_classification = runtime::ClassifyCrashEvidence(input);
    report.verdict = OfflineVerdict(report);
    result.report = std::move(report);
    result.error.clear();
    result.exit_code = 0;
    result.ok = true;
    return result;
}

int RunDiagnoseFromRunCommand(int argc, char** argv) {
    std::string run_dir;
    std::string out_dir;
    if (argc >= 4) run_dir = argv[3];
    if (run_dir.empty() || run_dir[0] == '-') {
        std::cerr << "[diagnose] --from-run needs a run directory before the options\n";
        return 2;
    }
    for (int i = 4; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--out" && i + 1 < argc) {
            out_dir = argv[++i];
            if (out_dir.empty()) {
                std::cerr << "[diagnose] --out needs a directory path\n";
                return 2;
            }
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: blackwall diagnose --from-run DIR [--out DIR]\n"
                      << "  Classifies a saved run directory offline (boot-report.json,\n"
                      << "  newest crash evidence record, unclean-end marker and\n"
                      << "  run-evidence record) without booting anything.\n";
            return 0;
        } else {
            std::cerr << "[diagnose] unknown option: " << arg << "\n";
            return 2;
        }
    }
    const DiagnoseOfflineResult result = DiagnoseFromRunDirectory(run_dir);
    if (!result.ok) {
        std::cerr << "[diagnose] " << result.error << "\n";
        return result.exit_code;
    }
    const std::string json = FormatDiagnoseJson(result.report);
    const std::string markdown = FormatDiagnoseMarkdown(result.report);
    if (!out_dir.empty()) {
        if (!runtime::EnsureDirectory(out_dir)) {
            std::cerr << "[diagnose] cannot create the artifact directory " << out_dir << "\n";
            return 1;
        }
        const std::filesystem::path out(out_dir);
        if (!runtime::WriteWholeFile((out / "diagnose.json").generic_string(), json) ||
            !runtime::WriteWholeFile((out / "diagnose.md").generic_string(), markdown)) {
            std::cerr << "[diagnose] cannot write the report under " << out_dir << "\n";
            return 1;
        }
    }
    std::cout << json << "\n" << markdown << "\n";
    return 0;
}

}  // namespace blackwall::diagnose
