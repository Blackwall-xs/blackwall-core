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
using blackwall::ImportRouter;
using blackwall::ImportRoutingSummary;
using blackwall::ImportRoute;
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
    }

    // 7. The writer refuses an empty path instead of silently dropping the report.
    SX_REQUIRE(!blackwall::WriteRunReportJson("", summary, 0, {}).ok());

    std::filesystem::remove_all(scratch);
    std::cout << "[test_import_router] PASSED\n";
    return 0;
}
