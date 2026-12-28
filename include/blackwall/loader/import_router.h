// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Blackwall - import routing for guest PE32+ images.
//
// The classification rule follows the reverse-engineering study E1
// (`imports-game-exe.md`): every imported module is routed, in order, into
// exactly one of four buckets.
//
//   1. Replacement   - the module or symbol is served by a Blackwall
//                      replacement library (console-only shim, HLE override).
//   2. TitleDll      - a DLL of the same name ships side-by-side in the title
//                      package; load it from there and route its own imports
//                      recursively.
//   3. WindowsDll    - the module resolves on a stock Windows x64 host.
//   4. LoggedStub    - nothing above matched; bind a diagnostic stub thunk that
//                      records the call instead of failing the load.
//
// The router holds only the facts (which modules are replacements, which ship
// with the title, which exist on the host). It never inspects a title binary.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/loader/stub_thunk.h"

namespace blackwall {

enum class ImportBucket : uint8_t {
    Replacement = 0,
    TitleDll = 1,
    WindowsDll = 2,
    LoggedStub = 3,
};

// Stable name used by report.json and the human-readable loader log.
const char* ImportBucketName(ImportBucket bucket) noexcept;

// Issue #1232: the fixed class vocabulary the run report uses to compare the
// offline prediction with the route the loader actually bound. The four
// buckets have a one-to-one class; `Missing` is an import the loader refused
// to bind and did not stub, and `Unverified` is an import where only one side
// (or neither) spoke, so no comparison is possible.
enum class ImportRouteClass : uint8_t {
    Replacement = 0,
    TitleDll = 1,
    WindowsDll = 2,
    Stub = 3,
    Missing = 4,
    Unverified = 5,
};

constexpr size_t kImportRouteClassCount = 6;
constexpr size_t kMaxImportDisagreementRows = 32;

// Stable lower-case token used by report.json: replacement, title_dll,
// windows_dll, stub, missing, unverified.
const char* ImportRouteClassName(ImportRouteClass route_class) noexcept;
ImportRouteClass ImportRouteClassFromBucket(ImportBucket bucket) noexcept;

// Lower-case base name without directory components (and without a leading
// "\\" from a rooted path). Used as the key of every module set.
std::string NormalizeModuleName(const std::string& module_name);

struct ImportRoute {
    ImportBucket bucket = ImportBucket::LoggedStub;
    std::string module;  // normalized module name the decision was made for
};

// One import whose predicted offline class differs from the class the loader
// bound. Kept in image order while loading and sorted before the report writer
// caps the emitted list, so the same import table always writes the same rows.
struct ImportDisagreementRow {
    std::string module;
    std::string symbol;
    ImportRouteClass predicted = ImportRouteClass::Unverified;
    ImportRouteClass bound = ImportRouteClass::Unverified;
};

// Number of disagreements for one (predicted, bound) class pair.
struct ImportDisagreementPairCount {
    ImportRouteClass predicted = ImportRouteClass::Unverified;
    ImportRouteClass bound = ImportRouteClass::Unverified;
    size_t count = 0;
};

// Counts of the routing table, the shape report.json records.
struct ImportRoutingSummary {
    size_t replacement = 0;
    size_t title_dll = 0;
    size_t windows_dll = 0;
    size_t logged_stub = 0;
    size_t missing = 0;
    size_t unverified = 0;

    size_t disagreement_total = 0;
    std::vector<ImportDisagreementPairCount> disagreement_pairs;
    std::vector<ImportDisagreementRow> disagreements;

    size_t total() const noexcept {
        return replacement + title_dll + windows_dll + logged_stub + missing + unverified;
    }
    void Count(ImportBucket bucket) noexcept;
    void CountClass(ImportRouteClass route_class) noexcept;
    void RecordDisagreement(const ImportDisagreementRow& row);
};

// One named diagnostic line for a prediction miss on a required import.
std::string FormatImportPredictionMiss(const ImportDisagreementRow& row);

class ImportRouter {
public:
    using ReplacementSymbolProbe =
        std::function<bool(const std::string& module, const std::string& symbol,
                           bool by_ordinal, uint16_t ordinal)>;
    using HostModuleProbe = std::function<bool(const std::string& module)>;

    // A module served by a Blackwall replacement library.
    void RegisterReplacementModule(const std::string& module_name);
    bool IsReplacementModule(const std::string& module_name) const;

    // Every *.dll in the runner's shim directory is a replacement module.
    // Missing or unreadable directories leave the set unchanged.
    void SetShimDirectory(const std::string& directory);
    const std::string& ShimDirectory() const noexcept { return shim_directory_; }

    // Every *.dll in the title package directory ships with the title.
    void SetTitleModuleDirectory(const std::string& directory);
    const std::string& TitleModuleDirectory() const noexcept { return title_module_directory_; }
    bool HasTitleModule(const std::string& module_name) const;

    // Symbols that a replacement library overrides inside an otherwise native
    // Windows module (virtual-drive filesystem hooks, offline network, console
    // identity, the guest CRT atexit isolation, the LoadLibrary* interception).
    void SetReplacementSymbolProbe(ReplacementSymbolProbe probe);
    bool IsReplacementSymbol(const std::string& module_name, const std::string& symbol_name,
                             bool by_ordinal, uint16_t ordinal) const;

    // True when the module resolves on a stock Windows x64 host.
    void SetHostModuleProbe(HostModuleProbe probe);

    // The ordered E1 rule. Symbol-level replacement wins over the module bucket
    // so a native Windows DLL with a targeted HLE override is a replacement.
    ImportRoute Classify(const std::string& module_name,
                         const std::string& symbol_name = std::string(),
                         bool by_ordinal = false,
                         uint16_t ordinal = 0) const;

private:
    std::unordered_set<std::string> replacement_modules_;
    std::unordered_set<std::string> title_modules_;
    std::string shim_directory_;
    std::string title_module_directory_;
    ReplacementSymbolProbe replacement_symbol_probe_;
    HostModuleProbe host_module_probe_;
};

// Appends the call records of every logged stub to the post-run report.
// The report is a local diagnostic artifact: it is git-ignored, it is never
// committed, and it carries no import table, image size or module list.
Status WriteRunReportJson(const std::string& path,
                          const ImportRoutingSummary& routing,
                          size_t delay_load_imports,
                          const std::vector<StubCallRecord>& stub_calls);

}  // namespace blackwall
