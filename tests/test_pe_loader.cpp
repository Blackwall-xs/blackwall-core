// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <fstream>
#include "sx_check.h"
#include <cctype>
#include <filesystem>
#include <iostream>

#include "blackwall/loader/pe_loader.h"

namespace {

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

}  // namespace

// RAII helper: writes a malformed PE image to a temp file and removes it on
// destruction. File names are keyed by case so parallel runs don't collide.
struct MalformedPeFile {
    explicit MalformedPeFile(std::string case_name, std::vector<uint8_t> bytes)
        : path_(std::filesystem::temp_directory_path() /
                ("blackwall_test_malformed_pe_" + case_name + ".bin")) {
        std::ofstream out(path_, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    ~MalformedPeFile() {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }
    const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

int main() {
    blackwall::DllRedirectionTable redirects;
    const std::filesystem::path rt_exe =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "packages" / "rt_showcase" / "rt_showcase.exe";
    SX_REQUIRE(std::filesystem::exists(rt_exe));

    blackwall::PeImageInfo info;
    auto st = blackwall::InspectPeFile(rt_exe.string(), redirects, info);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(info.is_pe64);
    SX_REQUIRE(!info.sections.empty());
    SX_REQUIRE(!info.imports.empty());

    bool found_d3d12_xs = false;
    bool found_xgr = false;
    bool found_bvh = false;
    for (const auto& mod : info.imports) {
        const std::string name = ToLower(mod.dll_name);
        if (name == "d3d12_xs.dll") {
            found_d3d12_xs = true;
            SX_REQUIRE(mod.is_scarlett_hle);
            SX_REQUIRE(!mod.symbols.empty());
        } else if (name == "xgameruntime.dll") {
            found_xgr = true;
            SX_REQUIRE(mod.is_scarlett_hle);
        } else if (name == "xboxbvhbuilder.dll") {
            found_bvh = true;
            SX_REQUIRE(mod.is_scarlett_hle);
        }
    }

    SX_REQUIRE(found_d3d12_xs);
    SX_REQUIRE(found_xgr);
    SX_REQUIRE(found_bvh);

    // --- Malformed PE bounds tests (issue #457) ---
    // Each case must be rejected by InspectPeFile: status not ok.

    // a) Truncated DOS header (< 64 bytes, starts with "MZ").
    {
        std::vector<uint8_t> bytes(16, 0);
        bytes[0] = 'M';
        bytes[1] = 'Z';
        MalformedPeFile file("truncated_dos_header", bytes);
        auto st_truncated = blackwall::InspectPeFile(file.path().string(), redirects, info);
        SX_REQUIRE(!st_truncated.ok());
    }

    // b) Valid 64-byte DOS header ("MZ") with out-of-bounds e_lfanew past EOF.
    {
        std::vector<uint8_t> bytes(64, 0);
        bytes[0] = 'M';
        bytes[1] = 'Z';
        uint32_t e_lfanew = 0x10000000u;
        std::memcpy(bytes.data() + 0x3c, &e_lfanew, 4);
        MalformedPeFile file("out_of_bounds_efanew", bytes);
        auto st_efanew = blackwall::InspectPeFile(file.path().string(), redirects, info);
        SX_REQUIRE(!st_efanew.ok());
    }

    // c) Valid DOS header pointing to an invalid PE signature ("NOPE").
    {
        std::vector<uint8_t> bytes(68, 0);
        bytes[0] = 'M';
        bytes[1] = 'Z';
        uint32_t e_lfanew = 64u;
        std::memcpy(bytes.data() + 0x3c, &e_lfanew, 4);
        bytes[64] = 'N';
        bytes[65] = 'O';
        bytes[66] = 'P';
        bytes[67] = 'E';
        MalformedPeFile file("invalid_pe_signature", bytes);
        auto st_badsig = blackwall::InspectPeFile(file.path().string(), redirects, info);
        SX_REQUIRE(!st_badsig.ok());
    }

    // d) Valid PE32+ header ("PE\0\0", machine 0x8664) with NumberOfSections = 0.
    {
        std::vector<uint8_t> bytes(72, 0);
        bytes[0] = 'M';
        bytes[1] = 'Z';
        uint32_t e_lfanew = 64u;
        std::memcpy(bytes.data() + 0x3c, &e_lfanew, 4);
        bytes[64] = 'P';
        bytes[65] = 'E';
        bytes[66] = '\0';
        bytes[67] = '\0';
        uint16_t machine = 0x8664u;
        uint16_t num_sections = 0u;
        std::memcpy(bytes.data() + 68, &machine, 2);
        std::memcpy(bytes.data() + 70, &num_sections, 2);
        MalformedPeFile file("pe32plus_zero_sections", bytes);
        auto st_nosections = blackwall::InspectPeFile(file.path().string(), redirects, info);
        SX_REQUIRE(!st_nosections.ok());
    }

    std::cout << "[test_pe_loader] PASSED (imports=" << info.imports.size() << ")\n";
    return 0;
}
