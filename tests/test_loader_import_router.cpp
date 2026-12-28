// Import routing (E1 classification rule) and the post-run report writer.
// SPDX-License-Identifier: GPL-3.0-or-later
// Pure logic: no PE image, no guest execution, no game data.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "sx_check.h"

#include "blackwall/loader/import_router.h"
#include "blackwall/loader/pe_loader.h"
#include "blackwall/loader/pe_loader.h"

namespace {

using blackwall::ImportBucket;
using blackwall::ImportDisagreementRow;
using blackwall::ImportRouter;
using blackwall::ImportRoutingSummary;
using blackwall::ImportRoute;
using blackwall::ImportRouteClass;
using blackwall::StubCallRecord;

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void WriteDummyDll(const std::filesystem::path& dir, const std::string& name) {
    std::ofstream(dir / name, std::ios::binary) << "not a real image\n";
}

// A router with one fact per bucket.
ImportRouter MakeRouter(const std::filesystem::path& scratch) {
    const std::filesystem::path shim_dir = scratch / "shims";
    const std::filesystem::path title_dir = scratch / "title";
    std::filesystem::create_directories(shim_dir);
    std::filesystem::create_directories(title_dir);
    WriteDummyDll(shim_dir, "d3d12_xs.dll");
    WriteDummyDll(title_dir, "TitleEngine.DLL");

    ImportRouter router;
    router.SetShimDirectory(shim_dir.string());
    router.SetTitleModuleDirectory(title_dir.string());
    router.RegisterReplacementModule("xgameruntime.dll");
    router.SetReplacementSymbolProbe(
        [](const std::string& module, const std::string& symbol, bool by_ordinal,
           uint16_t ordinal) {
            (void)ordinal;
            return !by_ordinal && module == "kernel32.dll" &&
                   (symbol == "CreateFileW" || symbol == "GetFileAttributesW");
        });
    router.SetHostModuleProbe([](const std::string& module) {
        return module == "kernel32.dll" || module == "ucrtbase.dll" ||
               module == "titleengine.dll";
    });
    return router;
}

}  // namespace

int main() {
    // 1. Module name normalization.
    SX_REQUIRE(blackwall::NormalizeModuleName("C:\\games\\Title\\D3D12_XS.DLL") == "d3d12_xs.dll");
    SX_REQUIRE(blackwall::NormalizeModuleName("dir/sub/Xgameruntime.dll") == "xgameruntime.dll");
    SX_REQUIRE(blackwall::NormalizeModuleName("KERNEL32.dll") == "kernel32.dll");
    SX_REQUIRE(blackwall::NormalizeModuleName("") == "");

    const std::filesystem::path scratch =
        std::filesystem::temp_directory_path() / "blackwall_test_import_router";
    std::filesystem::remove_all(scratch);
    const ImportRouter router = MakeRouter(scratch);

    // 2. Ordered classification, one case per bucket.
    SX_REQUIRE(router.Classify("d3d12_xs.dll").bucket == ImportBucket::Replacement);   // shim dir
    SX_REQUIRE(router.Classify("xgameruntime.dll").bucket == ImportBucket::Replacement);  // explicit
    SX_REQUIRE(router.Classify("XGameruntime.dll").bucket == ImportBucket::Replacement);  // case
    SX_REQUIRE(router.Classify("TitleEngine.dll").bucket == ImportBucket::TitleDll);     // side-by-side
    SX_REQUIRE(router.Classify("KERNEL32.dll").bucket == ImportBucket::WindowsDll);      // host
    SX_REQUIRE(router.Classify("ucrtbase.dll").bucket == ImportBucket::WindowsDll);
    SX_REQUIRE(router.Classify("xunknown_middleware.dll").bucket == ImportBucket::LoggedStub);

    // 3. A targeted HLE override outranks the host module bucket.
    SX_REQUIRE(router.Classify("kernel32.dll", "CreateFileW").bucket == ImportBucket::Replacement);
    SX_REQUIRE(router.Classify("kernel32.dll", "GetFileAttributesW", false, 0).bucket ==
               ImportBucket::Replacement);
    SX_REQUIRE(router.Classify("kernel32.dll", "VirtualAlloc").bucket == ImportBucket::WindowsDll);
    // Replacement outranks title side-by-side even when both exist.
    SX_REQUIRE(router.Classify("titleengine.dll").bucket == ImportBucket::TitleDll);
    // Title side-by-side outranks the host module of the same name.
    ImportRouter host_and_title = router;
    host_and_title.RegisterReplacementModule("kernel32.dll");
    SX_REQUIRE(host_and_title.Classify("kernel32.dll", "VirtualAlloc").bucket ==
               ImportBucket::Replacement);

    // 4. A missing directory leaves the sets unchanged and never throws.
    ImportRouter empty;
    empty.SetShimDirectory((scratch / "does-not-exist").string());
    empty.SetTitleModuleDirectory("");
    SX_REQUIRE(empty.Classify("d3d12_xs.dll").bucket == ImportBucket::LoggedStub);

    // 5. Delay-load descriptor field decoding (RVA-based and VA-based forms).
    SX_REQUIRE(blackwall::DelayLoadFieldToRva(1, 0x1234, 0x140000000ull) == 0x1234u);
    SX_REQUIRE(blackwall::DelayLoadFieldToRva(0, 0x10001234u, 0x10000000ull) == 0x1234u);
    SX_REQUIRE(blackwall::DelayLoadFieldToRva(1, 0, 0x140000000ull) == 0u);
    SX_REQUIRE(blackwall::DelayLoadFieldToRva(0, 0, 0x140000000ull) == 0u);

    // 6. Routing summary counters.
    ImportRoutingSummary summary;
    summary.Count(ImportBucket::Replacement);
    summary.Count(ImportBucket::Replacement);
    summary.Count(ImportBucket::TitleDll);
    summary.Count(ImportBucket::WindowsDll);
    summary.Count(ImportBucket::LoggedStub);
    SX_REQUIRE(summary.replacement == 2);
    SX_REQUIRE(summary.title_dll == 1 && summary.windows_dll == 1 && summary.logged_stub == 1);
    SX_REQUIRE(summary.total() == 5);

    // 6a. Fixed class vocabulary and one import per class.
    SX_REQUIRE(std::string(blackwall::ImportRouteClassName(ImportRouteClass::Replacement)) ==
               "replacement");
    SX_REQUIRE(std::string(blackwall::ImportRouteClassName(ImportRouteClass::TitleDll)) ==
               "title_dll");
    SX_REQUIRE(std::string(blackwall::ImportRouteClassName(ImportRouteClass::WindowsDll)) ==
               "windows_dll");
    SX_REQUIRE(std::string(blackwall::ImportRouteClassName(ImportRouteClass::Stub)) == "stub");
    SX_REQUIRE(std::string(blackwall::ImportRouteClassName(ImportRouteClass::Missing)) ==
               "missing");
    SX_REQUIRE(std::string(blackwall::ImportRouteClassName(ImportRouteClass::Unverified)) ==
               "unverified");
    SX_REQUIRE(blackwall::ImportRouteClassFromBucket(ImportBucket::Replacement) ==
               ImportRouteClass::Replacement);
    SX_REQUIRE(blackwall::ImportRouteClassFromBucket(ImportBucket::TitleDll) ==
               ImportRouteClass::TitleDll);
    SX_REQUIRE(blackwall::ImportRouteClassFromBucket(ImportBucket::WindowsDll) ==
               ImportRouteClass::WindowsDll);
    SX_REQUIRE(blackwall::ImportRouteClassFromBucket(ImportBucket::LoggedStub) ==
               ImportRouteClass::Stub);

    ImportRoutingSummary one_per_class;
    one_per_class.CountClass(ImportRouteClass::Replacement);
    one_per_class.CountClass(ImportRouteClass::TitleDll);
    one_per_class.CountClass(ImportRouteClass::WindowsDll);
    one_per_class.CountClass(ImportRouteClass::Stub);
    one_per_class.CountClass(ImportRouteClass::Missing);
    one_per_class.CountClass(ImportRouteClass::Unverified);
    SX_REQUIRE(one_per_class.replacement == 1 && one_per_class.title_dll == 1 &&
               one_per_class.windows_dll == 1 && one_per_class.logged_stub == 1 &&
               one_per_class.missing == 1 && one_per_class.unverified == 1);
    SX_REQUIRE(one_per_class.total() == 6);
    SX_REQUIRE(one_per_class.disagreement_total == 0);
    SX_REQUIRE(one_per_class.disagreements.empty());

    // 6b. A deliberate disagreement produces the expected pair count and row,
    //     and the prediction miss on a required import has one named line.
    ImportDisagreementRow deliberate;
    deliberate.module = "xmissing.dll";
    deliberate.symbol = "XAbsentSymbol";
    deliberate.predicted = ImportRouteClass::WindowsDll;
    deliberate.bound = ImportRouteClass::Stub;
    one_per_class.RecordDisagreement(deliberate);
    SX_REQUIRE(one_per_class.disagreement_total == 1);
    SX_REQUIRE(one_per_class.disagreement_pairs.size() == 1);
    SX_REQUIRE(one_per_class.disagreement_pairs[0].predicted == ImportRouteClass::WindowsDll);
    SX_REQUIRE(one_per_class.disagreement_pairs[0].bound == ImportRouteClass::Stub);
    SX_REQUIRE(one_per_class.disagreement_pairs[0].count == 1);
    const std::string miss_line = blackwall::FormatImportPredictionMiss(deliberate);
    SX_REQUIRE(miss_line.find("import_routing_prediction_miss") != std::string::npos);
    SX_REQUIRE(miss_line.find("module=xmissing.dll") != std::string::npos);
    SX_REQUIRE(miss_line.find("symbol=XAbsentSymbol") != std::string::npos);
    SX_REQUIRE(miss_line.find("predicted=windows_dll") != std::string::npos);
    SX_REQUIRE(miss_line.find("bound=stub") != std::string::npos);

    const std::filesystem::path disagreement_report = scratch / "disagreement.json";
    SX_REQUIRE(blackwall::WriteRunReportJson(disagreement_report.string(), one_per_class, 0, {})
                   .ok());
    const std::string disagreement_json = ReadFile(disagreement_report);
    SX_REQUIRE(disagreement_json.find("\"import_disagreements\"") != std::string::npos);
    SX_REQUIRE(disagreement_json.find("\"total\": 1") != std::string::npos);
    SX_REQUIRE(disagreement_json.find("\"predicted\": \"windows_dll\"") != std::string::npos);
    SX_REQUIRE(disagreement_json.find("\"bound\": \"stub\"") != std::string::npos);
    SX_REQUIRE(disagreement_json.find("xmissing.dll") != std::string::npos);
    SX_REQUIRE(disagreement_json.find("XAbsentSymbol") != std::string::npos);

    // 6c. Cap and determinism: 40 disagreements emit the first 32 sorted rows
    //     and the same bytes regardless of insertion order.
    ImportRoutingSummary capped;
    for (size_t i = 0; i < 40; ++i) {
        ImportDisagreementRow row;
        row.module = "module_" + (i < 10 ? std::string("0") : std::string()) +
                     std::to_string(i) + ".dll";
        row.symbol = "Symbol";
        row.predicted = (i % 2 == 0) ? ImportRouteClass::WindowsDll
                                     : ImportRouteClass::Replacement;
        row.bound = ImportRouteClass::Stub;
        capped.RecordDisagreement(row);
    }
    const std::filesystem::path capped_a = scratch / "capped_a.json";
    SX_REQUIRE(blackwall::WriteRunReportJson(capped_a.string(), capped, 0, {}).ok());
    const std::string capped_json_a = ReadFile(capped_a);
    SX_REQUIRE(capped_json_a.find("\"total\": 40") != std::string::npos);
    SX_REQUIRE(capped_json_a.find("\"cap\": 32") != std::string::npos);
    SX_REQUIRE(capped_json_a.find("\"truncated\": true") != std::string::npos);
    SX_REQUIRE(capped_json_a.find("module_31.dll") != std::string::npos);
    SX_REQUIRE(capped_json_a.find("module_32.dll") == std::string::npos);

    ImportRoutingSummary capped_reversed;
    for (size_t i = 40; i > 0; --i) {
        ImportDisagreementRow row;
        const size_t index = i - 1;
        row.module = "module_" + (index < 10 ? std::string("0") : std::string()) +
                     std::to_string(index) + ".dll";
        row.symbol = "Symbol";
        row.predicted = (index % 2 == 0) ? ImportRouteClass::WindowsDll
                                         : ImportRouteClass::Replacement;
        row.bound = ImportRouteClass::Stub;
        capped_reversed.RecordDisagreement(row);
    }
    const std::filesystem::path capped_b = scratch / "capped_b.json";
    SX_REQUIRE(blackwall::WriteRunReportJson(capped_b.string(), capped_reversed, 0, {}).ok());
    SX_REQUIRE(ReadFile(capped_b) == capped_json_a);

    // 6. report.json records every logged stub and the routing counts.
    {
        StubCallRecord named;
        named.stub_id = 0;
        named.dll_name = "xgameoverlay_missing.dll";
        named.symbol_name = "XOverlayShowNotice";
        named.hit_count = 3;
        named.return_value = 0x55AA1234ull;
        named.last_args[0] = 0x10;

        StubCallRecord ordinal;
        ordinal.stub_id = 1;
        ordinal.dll_name = "xtelemetry_missing.dll";
        ordinal.by_ordinal = true;
        ordinal.ordinal = 42;
        ordinal.hit_count = 1;
        ordinal.return_value = 0;

        ImportRoutingSummary report_summary;
        report_summary.replacement = 41;
        report_summary.windows_dll = 128;
        report_summary.logged_stub = 2;

        const std::filesystem::path report_path = scratch / "report.json";
        auto st = blackwall::WriteRunReportJson(report_path.string(), report_summary, 5,
                                                {named, ordinal});
        SX_REQUIRE(st.ok());

        const std::string json = ReadFile(report_path);
        SX_REQUIRE(!json.empty());
        SX_REQUIRE(json.find("\"replacement\": 41") != std::string::npos);
        SX_REQUIRE(json.find("\"windows_dll\": 128") != std::string::npos);
        SX_REQUIRE(json.find("\"logged_stub\": 2") != std::string::npos);
        SX_REQUIRE(json.find("\"delay_load_imports\": 5") != std::string::npos);
        SX_REQUIRE(json.find("xgameoverlay_missing.dll") != std::string::npos);
        SX_REQUIRE(json.find("XOverlayShowNotice") != std::string::npos);
        SX_REQUIRE(json.find("\"symbol\": \"#42\"") != std::string::npos);
        SX_REQUIRE(json.find("\"hits\": 3") != std::string::npos);
        SX_REQUIRE(json.find("\"return_value\": \"0x55aa1234\"") != std::string::npos);
        SX_REQUIRE(json.find("\"stub_hits_total\": 4") != std::string::npos);
        // A report with no disagreements keeps the older report shape: the
        // additive member is absent, so older readers still parse it.
        SX_REQUIRE(json.find("\"import_disagreements\"") == std::string::npos);
        SX_REQUIRE(json.find("\"missing\": 0") != std::string::npos);
        SX_REQUIRE(json.find("\"unverified\": 0") != std::string::npos);
    }

    // 7. The writer refuses an empty path instead of silently dropping the report.
    SX_REQUIRE(!blackwall::WriteRunReportJson("", summary, 0, {}).ok());

    std::filesystem::remove_all(scratch);
    std::cout << "[test_loader_import_router] PASSED\n";
    return 0;
}
