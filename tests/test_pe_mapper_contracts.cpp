// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// PE mapper contracts (issue #1012):
//
//   * a forwarded export names an RVA inside the export directory, not code.
//     MappedPeImage::GetExportAddress refuses it, by name and by ordinal, the
//     way GuestGetProcAddress already does, instead of returning a pointer to
//     the forwarder string as if it were executable guest code;
//   * one load graph shares one package-module cache, so a diamond of title
//     DLL dependencies (A imports B and C, both import D) maps D once and both
//     importers bind to the same D image at the same address.

#include "blackwall/loader/pe_mapper.h"
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include "../src/loader/guest_modules.h"
#endif

namespace {

using blackwall::MappedPeImage;
using blackwall::PeMapOptions;

#if defined(_WIN32)

// ---------------------------------------------------------------------------
// A minimal synthetic PE32+ image: one .text section that carries the caller's
// code bytes, an optional export directory and an optional import directory.
// The import structures live at fixed RVAs so a caller can build code that
// loads its own IAT slot RIP-relative without a second pass.
// ---------------------------------------------------------------------------

constexpr uint32_t kHeadersSize = 0x200;
constexpr uint32_t kSectionRva = 0x1000;
constexpr uint32_t kSectionRawSize = 0x2000;
constexpr uint32_t kCodeRva = 0x1000;
constexpr uint32_t kExportDirRva = 0x1400;
constexpr uint32_t kExportFunctionsRva = 0x1440;
constexpr uint32_t kExportNamesRva = 0x1480;
constexpr uint32_t kExportOrdinalsRva = 0x14C0;
constexpr uint32_t kExportNameStringsRva = 0x1500;
constexpr uint32_t kExportForwarderStringsRva = 0x1700;
constexpr uint32_t kImportDirRva = 0x2000;
constexpr uint32_t kImportLookupRva = 0x2100;
constexpr uint32_t kImportAddressRva = 0x2200;
constexpr uint32_t kImportHintNameRva = 0x2400;
constexpr uint32_t kImportDllNameRva = 0x2C00;

struct SyntheticExport {
    std::string name;
    uint32_t rva = 0;       // target code RVA when `forwarder` is empty
    std::string forwarder;  // e.g. "d.dll.DEntry" when the export is forwarded
};

struct SyntheticImport {
    std::string dll;
    std::vector<std::string> names;
};

struct SyntheticImage {
    std::vector<uint8_t> bytes;
    // RVA of the first IAT slot of the first import descriptor's first name.
    uint32_t first_iat_rva = 0;
};

void PutU16(std::vector<uint8_t>* file, size_t at, uint16_t value) {
    std::memcpy(file->data() + at, &value, sizeof(value));
}

void PutU32(std::vector<uint8_t>* file, size_t at, uint32_t value) {
    std::memcpy(file->data() + at, &value, sizeof(value));
}

void PutU64(std::vector<uint8_t>* file, size_t at, uint64_t value) {
    std::memcpy(file->data() + at, &value, sizeof(value));
}

size_t RawOf(uint32_t rva) {
    return kHeadersSize + (rva - kSectionRva);
}

uint32_t AppendString(std::vector<uint8_t>* file, uint32_t* cursor, const std::string& text) {
    const uint32_t rva = *cursor;
    const size_t at = RawOf(rva);
    std::memcpy(file->data() + at, text.c_str(), text.size() + 1);
    *cursor += static_cast<uint32_t>(text.size() + 1);
    SX_REQUIRE(*cursor <= kSectionRva + kSectionRawSize);
    return rva;
}

SyntheticImage MakeSyntheticImage(const std::vector<uint8_t>& code,
                                  const std::vector<SyntheticExport>& exports,
                                  const std::vector<SyntheticImport>& imports,
                                  const char* module_name) {
    SyntheticImage image;
    image.bytes.assign(kHeadersSize + kSectionRawSize, 0);
    std::vector<uint8_t>& file = image.bytes;

    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(file.data());
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = 0x80;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(file.data() + dos->e_lfanew);
    nt->Signature = IMAGE_NT_SIGNATURE;
    nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt->FileHeader.NumberOfSections = 1;
    nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
    nt->FileHeader.Characteristics =
        IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_LARGE_ADDRESS_AWARE | IMAGE_FILE_DLL;
    auto& oh = nt->OptionalHeader;
    oh.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    oh.ImageBase = 0x140000000ull;
    oh.SectionAlignment = 0x1000;
    oh.FileAlignment = 0x200;
    oh.SizeOfImage = kSectionRva + kSectionRawSize;
    oh.SizeOfHeaders = kHeadersSize;
    oh.Subsystem = IMAGE_SUBSYSTEM_WINDOWS_CUI;
    oh.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    auto* section = IMAGE_FIRST_SECTION(nt);
    std::memcpy(section->Name, ".text", 6);
    section->Misc.VirtualSize = kSectionRawSize;
    section->VirtualAddress = kSectionRva;
    section->SizeOfRawData = kSectionRawSize;
    section->PointerToRawData = kHeadersSize;
    section->Characteristics =
        IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;

    SX_REQUIRE(code.size() <= kExportDirRva - kCodeRva);
    std::memcpy(file.data() + RawOf(kCodeRva), code.data(), code.size());

    if (!exports.empty()) {
        const uint32_t count = static_cast<uint32_t>(exports.size());
        uint32_t name_cursor = kExportNameStringsRva;
        uint32_t forwarder_cursor = kExportForwarderStringsRva;
        for (uint32_t i = 0; i < count; ++i) {
            PutU32(&file, RawOf(kExportNamesRva + i * 4),
                   AppendString(&file, &name_cursor, exports[i].name));
            PutU16(&file, RawOf(kExportOrdinalsRva + i * 2), static_cast<uint16_t>(i));
            const uint32_t func_rva =
                exports[i].forwarder.empty()
                    ? exports[i].rva
                    : AppendString(&file, &forwarder_cursor, exports[i].forwarder);
            PutU32(&file, RawOf(kExportFunctionsRva + i * 4), func_rva);
        }
        const uint32_t dll_name = AppendString(&file, &name_cursor, module_name);
        uint32_t dir_end = name_cursor > forwarder_cursor ? name_cursor : forwarder_cursor;
        if (dir_end < kExportForwarderStringsRva) {
            dir_end = kExportForwarderStringsRva;
        }
        auto* exp = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(file.data() + RawOf(kExportDirRva));
        exp->Base = 1;
        exp->NumberOfFunctions = count;
        exp->NumberOfNames = count;
        exp->AddressOfFunctions = kExportFunctionsRva;
        exp->AddressOfNames = kExportNamesRva;
        exp->AddressOfNameOrdinals = kExportOrdinalsRva;
        exp->Name = dll_name;
        oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress = kExportDirRva;
        oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size = dir_end - kExportDirRva;
    }

    if (!imports.empty()) {
        uint32_t lookup_cursor = kImportLookupRva;
        uint32_t iat_cursor = kImportAddressRva;
        uint32_t hint_cursor = kImportHintNameRva;
        uint32_t dll_cursor = kImportDllNameRva;
        for (size_t d = 0; d < imports.size(); ++d) {
            const size_t desc_at = RawOf(kImportDirRva + static_cast<uint32_t>(d) * 20u);
            auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(file.data() + desc_at);
            desc->OriginalFirstThunk = lookup_cursor;
            desc->FirstThunk = iat_cursor;
            desc->Name = AppendString(&file, &dll_cursor, imports[d].dll);
            if (image.first_iat_rva == 0 && !imports[d].names.empty()) {
                image.first_iat_rva = iat_cursor;
            }
            for (const std::string& symbol : imports[d].names) {
                const uint32_t hint_rva = hint_cursor;
                PutU16(&file, RawOf(hint_cursor), 0);
                std::memcpy(file.data() + RawOf(hint_cursor) + 2, symbol.c_str(), symbol.size() + 1);
                hint_cursor += static_cast<uint32_t>(2 + symbol.size() + 1);
                PutU64(&file, RawOf(lookup_cursor), hint_rva);
                PutU64(&file, RawOf(iat_cursor), hint_rva);
                lookup_cursor += 8;
                iat_cursor += 8;
            }
            // One terminating zero slot per descriptor in both tables.
            lookup_cursor += 8;
            iat_cursor += 8;
        }
        oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress = kImportDirRva;
        oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].Size =
            static_cast<uint32_t>((imports.size() + 1) * 20u);
    }
    return image;
}

// "mov rax, qword ptr [rip + disp32] ; ret" loads the given absolute RVA
// RIP-relative, so a package DLL can hand out the pointer its own IAT holds.
std::vector<uint8_t> MakeLoadRvaFunction(uint32_t function_rva, uint32_t slot_rva) {
    std::vector<uint8_t> code = {0x48, 0x8B, 0x05, 0x00, 0x00, 0x00, 0x00, 0xC3};
    const int64_t disp =
        static_cast<int64_t>(slot_rva) - static_cast<int64_t>(function_rva + 7u);
    const int32_t disp32 = static_cast<int32_t>(disp);
    std::memcpy(code.data() + 3, &disp32, 4);
    return code;
}

std::filesystem::path WriteImage(const std::filesystem::path& dir, const std::string& name,
                                 const SyntheticImage& image) {
    const std::filesystem::path path = dir / name;
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(image.bytes.data()),
              static_cast<std::streamsize>(image.bytes.size()));
    out.close();
    SX_REQUIRE(std::filesystem::exists(path));
    return path;
}

void TestForwardedExportRejected() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "blackwall_pe_mapper_forwarder";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(!ec);

    std::vector<uint8_t> code = {0xC3};  // ret
    const std::vector<SyntheticExport> exports = {
        {"GoodExport", kCodeRva, ""},
        {"ForwardedExport", 0, "d.dll.DEntry"},
    };
    const auto path = WriteImage(dir, "forwarder.dll",
                                 MakeSyntheticImage(code, exports, {}, "forwarder.dll"));

    blackwall::DllRedirectionTable redirects;
    blackwall::HleSymbolRegistry hle;
    PeMapOptions options;
    options.force_relocate = true;
    MappedPeImage image;
    const blackwall::Status st = image.MapFile(path.string(), redirects, hle, options);
    if (!st.ok()) {
        std::fprintf(stderr, "[test_pe_mapper_contracts] map failed: %s\n", st.message.c_str());
    }
    SX_REQUIRE(st.ok());

    // A plain export still resolves to its code.
    SX_REQUIRE(image.GetExportAddress("GoodExport") ==
               reinterpret_cast<void*>(image.MappedBase() + kCodeRva));
    SX_REQUIRE(image.GetExportAddress(static_cast<uint16_t>(1)) ==
               reinterpret_cast<void*>(image.MappedBase() + kCodeRva));

    // A forwarded export names a string inside the export directory, not code:
    // both the named and the ordinal lookup refuse it.
    SX_REQUIRE(image.GetExportAddress("ForwardedExport") == nullptr);
    SX_REQUIRE(image.GetExportAddress(static_cast<uint16_t>(2)) == nullptr);
    SX_REQUIRE(image.GetExportAddress("NoSuchExport") == nullptr);

    image.Unmap();
    std::filesystem::remove_all(dir, ec);
}

void TestDiamondTitleDllMapsOnce() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "blackwall_pe_mapper_diamond";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    ec.clear();
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(!ec);

    // d.dll exports DEntry at its code RVA.
    WriteImage(dir, "d.dll",
               MakeSyntheticImage({0xC3}, {{"DEntry", kCodeRva, ""}}, {}, "d.dll"));

    // b.dll and c.dll each import d.dll!DEntry and export a one-instruction
    // function that returns the pointer their own IAT holds for it.
    const uint32_t iat_rva = kImportAddressRva;
    const std::vector<uint8_t> load_from_iat = MakeLoadRvaFunction(kCodeRva, iat_rva);
    WriteImage(dir, "b.dll",
               MakeSyntheticImage(load_from_iat, {{"BGetDEntry", kCodeRva, ""}},
                                  {{"d.dll", {"DEntry"}}}, "b.dll"));
    WriteImage(dir, "c.dll",
               MakeSyntheticImage(load_from_iat, {{"CGetDEntry", kCodeRva, ""}},
                                  {{"d.dll", {"DEntry"}}}, "c.dll"));

    // a.dll is the root: it imports one export from each of b.dll and c.dll.
    const auto root_path =
        WriteImage(dir, "a.dll",
                   MakeSyntheticImage({}, {},
                                      {{"b.dll", {"BGetDEntry"}}, {"c.dll", {"CGetDEntry"}}},
                                      "a.dll"));

    blackwall::DllRedirectionTable redirects;
    blackwall::HleSymbolRegistry hle;
    PeMapOptions options;
    options.force_relocate = true;
    options.import_routing = true;
    options.auto_stub_missing = false;
    options.title_module_directory = dir.string();

    const size_t modules_before = blackwall::guest::RegisteredModuleCount();
    MappedPeImage image;
    const blackwall::Status st = image.MapFile(root_path.string(), redirects, hle, options);
    if (!st.ok()) {
        std::fprintf(stderr, "[test_pe_mapper_contracts] diamond map failed: %s\n",
                     st.message.c_str());
    }
    SX_REQUIRE(st.ok());

    uint64_t b_get = 0;
    uint64_t c_get = 0;
    for (const auto& resolution : image.Resolutions()) {
        if (resolution.symbol_name == "BGetDEntry") {
            SX_REQUIRE(resolution.kind == blackwall::ImportResolutionKind::TitleDll);
            b_get = resolution.resolved_address;
        } else if (resolution.symbol_name == "CGetDEntry") {
            SX_REQUIRE(resolution.kind == blackwall::ImportResolutionKind::TitleDll);
            c_get = resolution.resolved_address;
        }
    }
    SX_REQUIRE(b_get != 0 && c_get != 0);

    // Each package DLL returns the DEntry pointer its own IAT holds. A shared
    // graph maps d.dll once, so both importers hold the same D address; two
    // separate graphs would map d.dll twice at two distinct VAs.
    using PtrFn = uint64_t (*)();
    const uint64_t d_from_b = reinterpret_cast<PtrFn>(b_get)();
    const uint64_t d_from_c = reinterpret_cast<PtrFn>(c_get)();
    SX_REQUIRE(d_from_b != 0);
    SX_REQUIRE(d_from_b == d_from_c);

    // The load registered exactly four guest modules: the root, b.dll, c.dll
    // and one d.dll. A second d.dll mapping would make it five.
    SX_REQUIRE(blackwall::guest::RegisteredModuleCount() == modules_before + 4);
    SX_REQUIRE(image.TitleModulesMapped() == 2);

    image.Unmap();
    SX_REQUIRE(blackwall::guest::RegisteredModuleCount() == modules_before);
    std::filesystem::remove_all(dir, ec);
}

#endif  // _WIN32

}  // namespace

int main() {
#if defined(_WIN32)
    TestForwardedExportRejected();
    TestDiamondTitleDllMapsOnce();
    std::printf("[test_pe_mapper_contracts] all checks passed\n");
#else
    std::printf("[test_pe_mapper_contracts] PASSED (Windows-only contract)\n");
#endif
    return 0;
}
