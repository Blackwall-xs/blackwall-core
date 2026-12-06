// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/loader/import_router.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <system_error>

namespace blackwall {

namespace {

bool EndsWithCaseInsensitive(const std::string& value, const std::string& suffix) {
    if (value.size() < suffix.size()) {
        return false;
    }
    const size_t offset = value.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(value[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

void InsertShippedDlls(std::unordered_set<std::string>& into, const std::string& directory) {
    if (directory.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::directory_iterator it(directory, ec);
    if (ec) {
        return;
    }
    const std::filesystem::directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            return;
        }
        const auto& entry = *it;
        if (!entry.is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (EndsWithCaseInsensitive(name, ".dll")) {
            into.insert(NormalizeModuleName(name));
        }
    }
}

std::string EscapeJson(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (const char c : value) {
        const unsigned char u = static_cast<unsigned char>(c);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (u < 0x20) {
                    char buf[8] = {};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", u);
                    out += buf;
                } else {
                    out += c;
                }
                break;
        }
    }
    return out;
}

std::string HexValue(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

std::string StubSymbolKey(const StubCallRecord& record) {
    if (record.by_ordinal) {
        return "#" + std::to_string(record.ordinal);
    }
    return record.symbol_name;
}

}  // namespace

const char* ImportBucketName(ImportBucket bucket) noexcept {
    switch (bucket) {
        case ImportBucket::Replacement: return "replacement";
        case ImportBucket::TitleDll: return "title_dll";
        case ImportBucket::WindowsDll: return "windows_dll";
        case ImportBucket::LoggedStub: return "logged_stub";
    }
    return "unknown";
}

std::string NormalizeModuleName(const std::string& module_name) {
    size_t start = 0;
    for (size_t i = 0; i < module_name.size(); ++i) {
        if (module_name[i] == '/' || module_name[i] == '\\') {
            start = i + 1;
        }
    }
    std::string out = module_name.substr(start);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

void ImportRoutingSummary::Count(ImportBucket bucket) noexcept {
    switch (bucket) {
        case ImportBucket::Replacement: ++replacement; break;
        case ImportBucket::TitleDll: ++title_dll; break;
        case ImportBucket::WindowsDll: ++windows_dll; break;
        case ImportBucket::LoggedStub: ++logged_stub; break;
    }
}

void ImportRouter::RegisterReplacementModule(const std::string& module_name) {
    const std::string key = NormalizeModuleName(module_name);
    if (!key.empty()) {
        replacement_modules_.insert(key);
    }
}

bool ImportRouter::IsReplacementModule(const std::string& module_name) const {
    const std::string key = NormalizeModuleName(module_name);
    return !key.empty() && replacement_modules_.count(key) != 0;
}

void ImportRouter::SetShimDirectory(const std::string& directory) {
    shim_directory_ = directory;
    InsertShippedDlls(replacement_modules_, directory);
}

void ImportRouter::SetTitleModuleDirectory(const std::string& directory) {
    title_module_directory_ = directory;
    title_modules_.clear();
    InsertShippedDlls(title_modules_, directory);
}

bool ImportRouter::HasTitleModule(const std::string& module_name) const {
    const std::string key = NormalizeModuleName(module_name);
    return !key.empty() && title_modules_.count(key) != 0;
}

void ImportRouter::SetReplacementSymbolProbe(ReplacementSymbolProbe probe) {
    replacement_symbol_probe_ = std::move(probe);
}

bool ImportRouter::IsReplacementSymbol(const std::string& module_name,
                                       const std::string& symbol_name,
                                       bool by_ordinal,
                                       uint16_t ordinal) const {
    return replacement_symbol_probe_ &&
           replacement_symbol_probe_(NormalizeModuleName(module_name), symbol_name, by_ordinal,
                                     ordinal);
}

void ImportRouter::SetHostModuleProbe(HostModuleProbe probe) {
    host_module_probe_ = std::move(probe);
}

ImportRoute ImportRouter::Classify(const std::string& module_name,
                                   const std::string& symbol_name,
                                   bool by_ordinal,
                                   uint16_t ordinal) const {
    ImportRoute route;
    route.module = NormalizeModuleName(module_name);

    // Rule 1: a replacement library owns the module, or the symbol is one of
    // the targeted overrides inside an otherwise native Windows module.
    if (IsReplacementModule(route.module) ||
        IsReplacementSymbol(route.module, symbol_name, by_ordinal, ordinal)) {
        route.bucket = ImportBucket::Replacement;
        return route;
    }
    // Rule 2: the title ships this module side-by-side.
    if (HasTitleModule(route.module)) {
        route.bucket = ImportBucket::TitleDll;
        return route;
    }
    // Rule 3: the module resolves on a stock Windows x64 host.
    if (host_module_probe_ && host_module_probe_(route.module)) {
        route.bucket = ImportBucket::WindowsDll;
        return route;
    }
    // Rule 4: unclassified, bind a logged diagnostic stub.
    route.bucket = ImportBucket::LoggedStub;
    return route;
}

Status WriteRunReportJson(const std::string& path,
                          const ImportRoutingSummary& routing,
                          size_t delay_load_imports,
                          const std::vector<StubCallRecord>& stub_calls) {
    if (path.empty()) {
        return Status::Error(StatusCode::InvalidArgument, "Run report path is empty");
    }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return Status::Error(StatusCode::IoError, "Cannot open run report for writing: " + path);
    }

    uint64_t total_hits = 0;
    for (const auto& record : stub_calls) {
        total_hits += record.hit_count;
    }

    out << "{\n";
    out << "  \"schema\": \"blackwall.run-report.v1\",\n";
    out << "  \"import_routing\": {\n";
    out << "    \"replacement\": " << routing.replacement << ",\n";
    out << "    \"title_dll\": " << routing.title_dll << ",\n";
    out << "    \"windows_dll\": " << routing.windows_dll << ",\n";
    out << "    \"logged_stub\": " << routing.logged_stub << ",\n";
    out << "    \"delay_load_imports\": " << delay_load_imports << "\n";
    out << "  },\n";
    out << "  \"stub_calls\": [";
    for (size_t i = 0; i < stub_calls.size(); ++i) {
        const auto& record = stub_calls[i];
        out << (i == 0 ? "\n" : ",\n");
        out << "    {\n";
        out << "      \"module\": \"" << EscapeJson(record.dll_name) << "\",\n";
        out << "      \"symbol\": \"" << EscapeJson(StubSymbolKey(record)) << "\",\n";
        out << "      \"by_ordinal\": " << (record.by_ordinal ? "true" : "false") << ",\n";
        out << "      \"ordinal\": " << record.ordinal << ",\n";
        out << "      \"hits\": " << record.hit_count << ",\n";
        out << "      \"return_value\": \"" << HexValue(record.return_value) << "\",\n";
        out << "      \"last_args\": [";
        for (int a = 0; a < 4; ++a) {
            out << (a == 0 ? "" : ", ") << "\"" << HexValue(record.last_args[a]) << "\"";
        }
        out << "]\n";
        out << "    }";
    }
    if (!stub_calls.empty()) {
        out << "\n  ";
    }
    out << "],\n";
    out << "  \"stub_hits_total\": " << total_hits << "\n";
    out << "}\n";

    if (!out) {
        return Status::Error(StatusCode::IoError, "Failed while writing run report: " + path);
    }
    return Status::Ok();
}

}  // namespace blackwall
