#include "blackwall/loader/import_router.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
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

}  // namespace blackwall
