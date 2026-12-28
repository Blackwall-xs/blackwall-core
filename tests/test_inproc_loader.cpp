// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include "sx_check.h"
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/loader/pe_loader.h"
#include "blackwall/loader/pe_mapper.h"
#include "blackwall/runtime/emulator.h"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

uint64_t FakeOrdinalHleHandler(uint64_t a, uint64_t b) {
    return (a * 1000ull) + b + 7ull;
}

}  // namespace

int main() {
    const std::filesystem::path probe_dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "packages" / "iat_probe";
    const std::filesystem::path probe_dll = probe_dir / "iat_probe.dll";
    SX_REQUIRE(std::filesystem::exists(probe_dll));

    // 1. Verify API-set resolution helper.
    SX_REQUIRE(blackwall::ResolveApiSetDll("api-ms-win-crt-runtime-l1-1-0.dll") == "ucrtbase.dll");
    SX_REQUIRE(blackwall::ResolveApiSetDll("api-ms-win-core-processthreads-l1-1-0.dll") ==
           "kernel32.dll");
    SX_REQUIRE(blackwall::ResolveApiSetDll("api-ms-win-core-com-l1-1-0.dll") == "combase.dll");

    // 2. Verify static PE inspection sees both named and ordinal imports.
    blackwall::DllRedirectionTable redirects;
    blackwall::PeImageInfo info;
    SX_REQUIRE(blackwall::InspectPeFile(probe_dll.string(), redirects, info).ok());
    SX_REQUIRE(info.is_pe64);

    bool saw_ord7 = false;
    bool saw_ord42 = false;
    bool saw_overlay_named = false;
    bool saw_xgr = false;
    for (const auto& mod : info.imports) {
        const std::string dll = ToLower(mod.dll_name);
        if (dll == "xordinal_hle.dll") {
            for (const auto& sym : mod.symbols) {
                if (sym.by_ordinal && sym.ordinal == 7) saw_ord7 = true;
            }
        } else if (dll == "xtelemetry_missing.dll") {
            for (const auto& sym : mod.symbols) {
                if (sym.by_ordinal && sym.ordinal == 42) saw_ord42 = true;
            }
        } else if (dll == "xgameoverlay_missing.dll") {
            for (const auto& sym : mod.symbols) {
                if (!sym.by_ordinal && sym.name == "XOverlayShowNotice") saw_overlay_named = true;
            }
        } else if (dll == "xgameruntime.dll") {
            saw_xgr = true;
        }
    }
    SX_REQUIRE(saw_ord7);
    SX_REQUIRE(saw_ord42);
    SX_REQUIRE(saw_overlay_named);
    SX_REQUIRE(saw_xgr);

    // 3. Map in-process with forced relocation, HLE ordinal override, and auto-stub thunks.
    blackwall::HleSymbolRegistry hle_reg;
    hle_reg.RegisterOrdinal("xordinal_hle.dll", 7, reinterpret_cast<void*>(&FakeOrdinalHleHandler));

    blackwall::PeMapOptions opts;
    opts.force_relocate = true;
    opts.auto_stub_missing = true;
    opts.default_stub_return = 0x55AA1234ull;
    opts.shim_directory = BLACKWALL_BINARY_DIR;
    opts.title_module_directory = probe_dir.string();
    opts.import_routing = true;

    blackwall::MappedPeImage mapped;
    auto st = mapped.MapFile(probe_dll.string(), redirects, hle_reg, opts);
    if (!st.ok()) {
        std::cerr << "[test_inproc_loader] MapFile failed: " << st.message << "\n";
        return 1;
    }

    SX_REQUIRE(mapped.IsMapped());
    SX_REQUIRE(mapped.WasRelocated());
    SX_REQUIRE(mapped.RelocationsApplied() > 0);

    // Verify resolution kinds.
    bool resolved_hle_ord = false;
    bool resolved_host_xgr = false;
    bool resolved_stub_named = false;
    bool resolved_stub_ord = false;
    for (const auto& r : mapped.Resolutions()) {
        const std::string dll = ToLower(r.dll_name);
        if (dll == "xordinal_hle.dll" && r.by_ordinal && r.ordinal == 7) {
            SX_REQUIRE(r.kind == blackwall::ImportResolutionKind::HleRegistry);
            resolved_hle_ord = true;
        } else if (dll == "xgameruntime.dll" && r.symbol_name == "XGameRuntimeInitialize") {
            SX_REQUIRE(r.kind == blackwall::ImportResolutionKind::HostDll);
            resolved_host_xgr = true;
        } else if (dll == "xgameoverlay_missing.dll" && r.symbol_name == "XOverlayShowNotice") {
            SX_REQUIRE(r.kind == blackwall::ImportResolutionKind::StubThunk);
            resolved_stub_named = true;
        } else if (dll == "xtelemetry_missing.dll" && r.by_ordinal && r.ordinal == 42) {
            SX_REQUIRE(r.kind == blackwall::ImportResolutionKind::StubThunk);
            resolved_stub_ord = true;
        }
    }
    SX_REQUIRE(resolved_hle_ord);
    SX_REQUIRE(resolved_host_xgr);
    SX_REQUIRE(resolved_stub_named);
    SX_REQUIRE(resolved_stub_ord);

    // 3.5 Import routing table: one bucket per classification rule, with the
    //     switch on. Bucket semantics are unit-tested by test_loader_import_router.
    const auto routing = mapped.RoutingSummary();
    SX_REQUIRE(routing.total() == mapped.Resolutions().size());
    SX_REQUIRE(routing.replacement > 0);
    SX_REQUIRE(routing.windows_dll > 0);
    SX_REQUIRE(routing.logged_stub >= 2);
    SX_REQUIRE(routing.title_dll >= 1);
    SX_REQUIRE(mapped.DelayLoadImportCount() >= 1);
    bool saw_delay_stub = false;
    for (const auto& r : mapped.Resolutions()) {
        if (ToLower(r.dll_name) == "xdelayload_probe.dll") {
            SX_REQUIRE(r.delay_load);
            SX_REQUIRE(r.kind == blackwall::ImportResolutionKind::StubThunk);
            SX_REQUIRE(r.bucket == blackwall::ImportBucket::LoggedStub);
            saw_delay_stub = true;
        }
    }
    SX_REQUIRE(saw_delay_stub);


    // The post-run report records the routing counts and every logged stub.
    // Content is verified by test_loader_import_router; this checks the real load.
    {
        const std::filesystem::path report_path =
            std::filesystem::path(BLACKWALL_BINARY_DIR) / "test_inproc_loader_report.json";
        SX_REQUIRE(blackwall::WriteRunReportJson(report_path.string(), routing,
                                                 mapped.DelayLoadImportCount(),
                                                 mapped.Stubs().SnapshotRecords())
                       .ok());
        SX_REQUIRE(std::filesystem::exists(report_path));
        SX_REQUIRE(std::filesystem::file_size(report_path) > 0);
        std::error_code ec;
        std::filesystem::remove(report_path, ec);
    }

    // 4. Execute relocated global pointer probe.
    using ProbeRelocFn = uint64_t (*)();
    auto probe_reloc = reinterpret_cast<ProbeRelocFn>(mapped.GetExportAddress("ProbeRelocatedGlobal"));
    SX_REQUIRE(probe_reloc != nullptr);
    SX_REQUIRE(probe_reloc() == 0x5CA81E7700001234ull);

    // 4.5 The mapped image is known to the host unwinder: without this a C++
    //     exception thrown in guest code terminates the process.
    {
        // Leaf functions and linker thunks have no unwind entry, so take the
        // address of a function the image's own table describes.
        const auto* image = reinterpret_cast<const uint8_t*>(mapped.MappedBase());
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
            image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        SX_REQUIRE(dir.VirtualAddress != 0 && dir.Size >= sizeof(RUNTIME_FUNCTION));
        const auto* first = reinterpret_cast<const RUNTIME_FUNCTION*>(image + dir.VirtualAddress);
        DWORD64 unwind_base = 0;
        const DWORD64 pc = mapped.MappedBase() + first->BeginAddress;
        SX_REQUIRE(RtlLookupFunctionEntry(pc, &unwind_base, nullptr) != nullptr);
        SX_REQUIRE(unwind_base == mapped.MappedBase());
    }

    // A section table or relocation data that overruns the file or image is rejected.
    {
        std::ifstream in(probe_dll, std::ios::binary);
        const std::vector<char> good((std::istreambuf_iterator<char>(in)),
                                     std::istreambuf_iterator<char>());
        const auto nt_of = [](std::vector<char>& pe) {
            return reinterpret_cast<IMAGE_NT_HEADERS64*>(
                pe.data() + reinterpret_cast<const IMAGE_DOS_HEADER*>(pe.data())->e_lfanew);
        };
        const std::filesystem::path bad_dll =
            std::filesystem::path(BLACKWALL_BINARY_DIR) / "iat_probe_malformed.dll";
        const auto map_bytes = [&](const std::vector<char>& pe) {
            std::ofstream(bad_dll, std::ios::binary)
                .write(pe.data(), static_cast<std::streamsize>(pe.size()));
            blackwall::MappedPeImage bad;
            return bad.MapFile(bad_dll.string(), redirects, hle_reg, opts);
        };

        auto bad_sections = good;
        nt_of(bad_sections)->FileHeader.NumberOfSections = 0xFFFF;
        SX_REQUIRE(map_bytes(bad_sections).message == "Truncated section table");

        auto bad_block = good;
        const auto* nt = nt_of(bad_block);
        const DWORD reloc_rva =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress;
        size_t block_at = 0;
        const auto* sec = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
            if (reloc_rva >= sec->VirtualAddress &&
                reloc_rva - sec->VirtualAddress < sec->SizeOfRawData) {
                block_at = sec->PointerToRawData + (reloc_rva - sec->VirtualAddress);
            }
        }
        SX_REQUIRE(block_at != 0);
        reinterpret_cast<IMAGE_BASE_RELOCATION*>(bad_block.data() + block_at)->SizeOfBlock =
            0xFFFFFFF0;
        SX_REQUIRE(map_bytes(bad_block).message ==
                   "Relocation block exceeds relocation directory");

        auto bad_dir = good;
        nt_of(bad_dir)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress =
            nt->OptionalHeader.SizeOfImage;
        SX_REQUIRE(map_bytes(bad_dir).message == "Relocation directory exceeds PE image size");

        // The import tables are followed and written through, so a directory,
        // descriptor, name or IAT slot that leaves the image must be rejected
        // instead of followed into host memory.
        const auto file_offset_of_rva = [](const IMAGE_NT_HEADERS64* nt, DWORD rva) -> size_t {
            const auto* sec = IMAGE_FIRST_SECTION(nt);
            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
                if (rva >= sec->VirtualAddress &&
                    rva - sec->VirtualAddress < sec->SizeOfRawData) {
                    return sec->PointerToRawData + (rva - sec->VirtualAddress);
                }
            }
            return 0;
        };
        const auto import_descriptor_at = [&](std::vector<char>& pe) -> IMAGE_IMPORT_DESCRIPTOR* {
            auto* pe_nt = nt_of(pe);
            const DWORD imp_rva =
                pe_nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
            const size_t desc_at = file_offset_of_rva(pe_nt, imp_rva);
            return desc_at == 0 ? nullptr
                                : reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(pe.data() + desc_at);
        };

        auto bad_import_dir = good;
        nt_of(bad_import_dir)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT]
            .VirtualAddress = nt->OptionalHeader.SizeOfImage;
        SX_REQUIRE(map_bytes(bad_import_dir).message ==
                   "Import directory exceeds PE image size");

        auto bad_import_name = good;
        IMAGE_IMPORT_DESCRIPTOR* name_desc = import_descriptor_at(bad_import_name);
        SX_REQUIRE(name_desc != nullptr);
        name_desc->Name = nt->OptionalHeader.SizeOfImage + 0x100;
        SX_REQUIRE(map_bytes(bad_import_name).message ==
                   "Import descriptor name is out of bounds");

        auto bad_import_iat = good;
        IMAGE_IMPORT_DESCRIPTOR* iat_desc = import_descriptor_at(bad_import_iat);
        SX_REQUIRE(iat_desc != nullptr);
        iat_desc->FirstThunk = nt->OptionalHeader.SizeOfImage + 0x10000;
        SX_REQUIRE(map_bytes(bad_import_iat).message == "Import thunk table is out of bounds");

        // A name that starts inside the image but has no NUL before
        // SizeOfImage is still read past the committed allocation, so the
        // mapper must reject it instead of scanning into host memory. The
        // added section fills the image tail with a byte that is never zero.
        const auto add_tail_section = [&](std::vector<char>& pe, char fill) -> DWORD {
            auto* pe_nt = nt_of(pe);
            if (pe_nt->FileHeader.NumberOfSections == 0) {
                return 0;
            }
            const auto* last = IMAGE_FIRST_SECTION(pe_nt) + (pe_nt->FileHeader.NumberOfSections - 1);
            // The mapper copies raw bytes at the stated RVA without requiring
            // section alignment, so the new section starts where the last one
            // ends and the rest of the image is filled with `fill`.
            const DWORD tail = last->VirtualAddress + (std::max)(last->Misc.VirtualSize,
                                                                   last->SizeOfRawData);
            if (tail >= pe_nt->OptionalHeader.SizeOfImage) {
                return 0;
            }
            auto* sec = IMAGE_FIRST_SECTION(pe_nt) + pe_nt->FileHeader.NumberOfSections;
            if (reinterpret_cast<const char*>(sec + 1) >
                pe.data() + pe_nt->OptionalHeader.SizeOfHeaders) {
                return 0;
            }
            const DWORD size = pe_nt->OptionalHeader.SizeOfImage - tail;
            IMAGE_SECTION_HEADER added{};
            std::memcpy(added.Name, ".tail", 6);
            added.Misc.VirtualSize = size;
            added.VirtualAddress = tail;
            added.SizeOfRawData = size;
            added.PointerToRawData = static_cast<DWORD>(pe.size());
            added.Characteristics = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
            *sec = added;
            ++pe_nt->FileHeader.NumberOfSections;
            // Appending may reallocate, so the header above is already written.
            pe.insert(pe.end(), size, fill);
            return tail;
        };
        const auto first_named_thunk = [&](std::vector<char>& pe) -> IMAGE_THUNK_DATA64* {
            auto* pe_nt = nt_of(pe);
            IMAGE_IMPORT_DESCRIPTOR* first = import_descriptor_at(pe);
            if (!first) {
                return nullptr;
            }
            const DWORD thunk_rva =
                first->OriginalFirstThunk != 0 ? first->OriginalFirstThunk : first->FirstThunk;
            const size_t thunk_at = file_offset_of_rva(pe_nt, thunk_rva);
            if (thunk_at == 0) {
                return nullptr;
            }
            auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(pe.data() + thunk_at);
            while (thunk->u1.AddressOfData != 0 && IMAGE_SNAP_BY_ORDINAL64(thunk->u1.Ordinal)) {
                ++thunk;
            }
            return thunk->u1.AddressOfData == 0 ? nullptr : thunk;
        };

        // (a) Import descriptor Name with no NUL before SizeOfImage.
        auto bad_descriptor_name_tail = good;
        const DWORD descriptor_tail_rva = add_tail_section(bad_descriptor_name_tail, 'A');
        SX_REQUIRE(descriptor_tail_rva != 0);
        IMAGE_IMPORT_DESCRIPTOR* tail_desc = import_descriptor_at(bad_descriptor_name_tail);
        SX_REQUIRE(tail_desc != nullptr);
        tail_desc->Name = descriptor_tail_rva;
        SX_REQUIRE(map_bytes(bad_descriptor_name_tail).message ==
                   "Import descriptor name is not terminated inside the image");

        // (b) IMAGE_IMPORT_BY_NAME::Name with no NUL before SizeOfImage. The
        //     thunk points at the last four bytes of the image, so Name starts
        //     two bytes before the end and the scan cannot find a NUL.
        auto bad_ibn_name_tail = good;
        const DWORD ibn_tail_rva = add_tail_section(bad_ibn_name_tail, 'A');
        SX_REQUIRE(ibn_tail_rva != 0);
        IMAGE_THUNK_DATA64* named_thunk = first_named_thunk(bad_ibn_name_tail);
        SX_REQUIRE(named_thunk != nullptr);
        named_thunk->u1.AddressOfData = nt->OptionalHeader.SizeOfImage - 4;
        SX_REQUIRE(map_bytes(bad_ibn_name_tail).message ==
                   "Import name is not terminated inside the image");

        // The delay-load descriptor name and its by-name thunk are bounded the
        // same way. ImgDelayDescr is not in windows.h: attributes, name, module
        // handle, IAT, INT, bound IAT, unload table, timestamp.
        struct DelayDescriptor {
            uint32_t attributes;
            uint32_t name;
            uint32_t module_handle;
            uint32_t import_address_table;
            uint32_t import_name_table;
            uint32_t bound_import_address_table;
            uint32_t unload_information_table;
            uint32_t timestamp;
        };
        const auto delay_descriptor_at = [&](std::vector<char>& pe) -> DelayDescriptor* {
            auto* pe_nt = nt_of(pe);
            const DWORD delay_rva =
                pe_nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT]
                    .VirtualAddress;
            const size_t delay_at = file_offset_of_rva(pe_nt, delay_rva);
            return delay_at == 0 ? nullptr
                                 : reinterpret_cast<DelayDescriptor*>(pe.data() + delay_at);
        };

        auto bad_delay_name_tail = good;
        const DWORD delay_tail_rva = add_tail_section(bad_delay_name_tail, 'A');
        SX_REQUIRE(delay_tail_rva != 0);
        DelayDescriptor* delay_desc = delay_descriptor_at(bad_delay_name_tail);
        SX_REQUIRE(delay_desc != nullptr);
        const auto* delay_nt = nt_of(bad_delay_name_tail);
        delay_desc->name = (delay_desc->attributes & 1) != 0
                               ? delay_tail_rva
                               : static_cast<uint32_t>(delay_nt->OptionalHeader.ImageBase +
                                                       delay_tail_rva);
        SX_REQUIRE(map_bytes(bad_delay_name_tail).message ==
                   "Delay-load descriptor name is not terminated inside the image");

        auto bad_delay_ibn_tail = good;
        const DWORD delay_ibn_tail_rva = add_tail_section(bad_delay_ibn_tail, 'A');
        SX_REQUIRE(delay_ibn_tail_rva != 0);
        DelayDescriptor* delay_ibn_desc = delay_descriptor_at(bad_delay_ibn_tail);
        SX_REQUIRE(delay_ibn_desc != nullptr);
        {
            auto* pe_nt = nt_of(bad_delay_ibn_tail);
            const uint32_t int_rva = blackwall::DelayLoadFieldToRva(
                delay_ibn_desc->attributes, delay_ibn_desc->import_name_table,
                pe_nt->OptionalHeader.ImageBase);
            const size_t int_at = file_offset_of_rva(pe_nt, int_rva);
            SX_REQUIRE(int_at != 0);
            auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(bad_delay_ibn_tail.data() + int_at);
            while (thunk->u1.AddressOfData != 0 && IMAGE_SNAP_BY_ORDINAL64(thunk->u1.Ordinal)) {
                ++thunk;
            }
            SX_REQUIRE(thunk->u1.AddressOfData != 0);
            thunk->u1.AddressOfData = pe_nt->OptionalHeader.SizeOfImage - 4;
        }
        SX_REQUIRE(map_bytes(bad_delay_ibn_tail).message ==
                   "Delay-load import name is not terminated inside the image");

        // (c) The directories registered with the host loader and read back by
        //     GetExportAddress are bounded as well.
        auto bad_tls_dir = good;
        nt_of(bad_tls_dir)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress =
            nt->OptionalHeader.SizeOfImage;
        SX_REQUIRE(map_bytes(bad_tls_dir).message == "TLS directory exceeds PE image size");

        auto bad_tls_callbacks = good;
        {
            auto* pe_nt = nt_of(bad_tls_callbacks);
            const size_t tls_at = file_offset_of_rva(
                pe_nt, pe_nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS]
                           .VirtualAddress);
            SX_REQUIRE(tls_at != 0);
            auto* tls = reinterpret_cast<IMAGE_TLS_DIRECTORY64*>(bad_tls_callbacks.data() + tls_at);
            SX_REQUIRE(tls->AddressOfCallBacks != 0);
            tls->AddressOfCallBacks =
                pe_nt->OptionalHeader.ImageBase + pe_nt->OptionalHeader.SizeOfImage;
        }
        SX_REQUIRE(map_bytes(bad_tls_callbacks).message == "TLS callbacks exceed PE image size");

        auto bad_pdata_dir = good;
        nt_of(bad_pdata_dir)
            ->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION]
            .VirtualAddress = nt->OptionalHeader.SizeOfImage;
        SX_REQUIRE(map_bytes(bad_pdata_dir).message == "Exception directory exceeds PE image size");

        auto bad_pdata_size = good;
        nt_of(bad_pdata_size)
            ->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION]
            .Size += 2;
        SX_REQUIRE(map_bytes(bad_pdata_size).message ==
                   "Exception directory is not a whole number of runtime functions");

        auto bad_export_dir = good;
        nt_of(bad_export_dir)
            ->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT]
            .VirtualAddress = nt->OptionalHeader.SizeOfImage;
        SX_REQUIRE(map_bytes(bad_export_dir).message == "Export directory exceeds PE image size");

        const auto export_directory_at = [&](std::vector<char>& pe) -> IMAGE_EXPORT_DIRECTORY* {
            auto* pe_nt = nt_of(pe);
            const size_t exp_at = file_offset_of_rva(
                pe_nt, pe_nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT]
                           .VirtualAddress);
            return exp_at == 0 ? nullptr
                               : reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(pe.data() + exp_at);
        };

        auto bad_export_names = good;
        IMAGE_EXPORT_DIRECTORY* names_exp = export_directory_at(bad_export_names);
        SX_REQUIRE(names_exp != nullptr);
        names_exp->AddressOfNames = nt->OptionalHeader.SizeOfImage;
        SX_REQUIRE(map_bytes(bad_export_names).message == "Export name table is out of bounds");

        auto bad_export_name_tail = good;
        const DWORD export_tail_rva = add_tail_section(bad_export_name_tail, 'A');
        SX_REQUIRE(export_tail_rva != 0);
        {
            auto* pe_nt = nt_of(bad_export_name_tail);
            IMAGE_EXPORT_DIRECTORY* exp = export_directory_at(bad_export_name_tail);
            SX_REQUIRE(exp != nullptr);
            const size_t names_at = file_offset_of_rva(pe_nt, exp->AddressOfNames);
            SX_REQUIRE(names_at != 0);
            reinterpret_cast<DWORD*>(bad_export_name_tail.data() + names_at)[0] = export_tail_rva;
        }
        SX_REQUIRE(map_bytes(bad_export_name_tail).message == "Export name is out of bounds");

        std::filesystem::remove(bad_dll);
    }

    // 4.6 Guest C++ exceptions and guest thread-local storage.
    {
        using ProbeThrowFn = int (*)(int);
        using ProbeTlsFn = int (*)();
        auto probe_throw = reinterpret_cast<ProbeThrowFn>(mapped.GetExportAddress("ProbeThrowCatch"));
        auto probe_tls = reinterpret_cast<ProbeTlsFn>(mapped.GetExportAddress("ProbeThreadLocalCounter"));
        SX_REQUIRE(probe_throw != nullptr && probe_tls != nullptr);
        for (int i = 0; i < 100; ++i) {
            SX_REQUIRE(probe_throw(i) == i + 1);
        }
        SX_REQUIRE(probe_tls() == 42);
        SX_REQUIRE(probe_tls() == 43);
        int on_thread_first = 0;
        int on_thread_second = 0;
        std::thread worker([&] {
            on_thread_first = probe_tls();
            on_thread_second = probe_tls();
        });
        worker.join();
        SX_REQUIRE(on_thread_first == 42 && on_thread_second == 43);
        SX_REQUIRE(probe_tls() == 44);
    }

    // 5. Execute ordinal-imported HLE handler probe.
    using ProbeOrdFn = uint64_t (*)(uint64_t, uint64_t);
    auto probe_ord = reinterpret_cast<ProbeOrdFn>(mapped.GetExportAddress("ProbeOrdinalHle"));
    SX_REQUIRE(probe_ord != nullptr);
    SX_REQUIRE(probe_ord(42, 99) == 42106ull);

    // 6. Execute auto-stubbed named and ordinal imports and verify captured args + return values.
    auto probe_named_stub =
        reinterpret_cast<ProbeRelocFn>(mapped.GetExportAddress("ProbeMissingNamedStub"));
    auto probe_ord_stub =
        reinterpret_cast<ProbeRelocFn>(mapped.GetExportAddress("ProbeMissingOrdinalStub"));
    SX_REQUIRE(probe_named_stub != nullptr);
    SX_REQUIRE(probe_ord_stub != nullptr);

    SX_REQUIRE(probe_named_stub() == 0x55AA1234ull);
    SX_REQUIRE(probe_ord_stub() == 0x55AA1234ull);
    SX_REQUIRE(mapped.Stubs().TotalHitCount() == 2);

    const auto records = mapped.Stubs().SnapshotRecords();
    bool checked_named_args = false;
    bool checked_ord_args = false;
    for (const auto& rec : records) {
        const std::string dll = ToLower(rec.dll_name);
        if (dll == "xgameoverlay_missing.dll" && rec.symbol_name == "XOverlayShowNotice") {
            SX_REQUIRE(rec.hit_count == 1);
            SX_REQUIRE(rec.last_args[0] == 0x1111ull);
            SX_REQUIRE(rec.last_args[1] == 0x2222ull);
            SX_REQUIRE(rec.last_args[2] == 0x3333ull);
            SX_REQUIRE(rec.last_args[3] == 0x4444ull);
            checked_named_args = true;
        } else if (dll == "xtelemetry_missing.dll" && rec.by_ordinal && rec.ordinal == 42) {
            SX_REQUIRE(rec.hit_count == 1);
            SX_REQUIRE(rec.last_args[0] == 0xAAAAull);
            SX_REQUIRE(rec.last_args[1] == 0xBBBBull);
            SX_REQUIRE(rec.last_args[2] == 0xCCCCull);
            SX_REQUIRE(rec.last_args[3] == 0xDDDDull);
            checked_ord_args = true;
        }
    }
    SX_REQUIRE(checked_named_args);
    SX_REQUIRE(checked_ord_args);

    // The side-by-side module resolves from the package directory, not the host.
    bool saw_title_dll = false;
    for (const auto& r : mapped.Resolutions()) {
        if (ToLower(r.dll_name) == "xtitleside.dll") {
            SX_REQUIRE(r.kind == blackwall::ImportResolutionKind::TitleDll);
            SX_REQUIRE(r.bucket == blackwall::ImportBucket::TitleDll);
            saw_title_dll = true;
        }
    }
    SX_REQUIRE(saw_title_dll);
    using TitleSideFn = uint64_t (*)();
    auto title_side =
        reinterpret_cast<TitleSideFn>(mapped.GetExportAddress("ProbeTitleDllImport"));
    SX_REQUIRE(title_side != nullptr);
    SX_REQUIRE(title_side() == 0xB1AC0DEull);

    // 6.5 The delay IAT is patched eagerly, not left to the Windows delay-load
    //     helper: the call goes through the stub thunk and records its arguments.
    using DelayProbeFn = uint64_t (*)();
    auto delay_probe = reinterpret_cast<DelayProbeFn>(mapped.GetExportAddress("ProbeDelayLoadStub"));
    SX_REQUIRE(delay_probe != nullptr);
    SX_REQUIRE(delay_probe() == 0x55AA1234ull);
    bool saw_delay_hit = false;
    for (const auto& rec : mapped.Stubs().SnapshotRecords()) {
        if (ToLower(rec.dll_name) == "xdelayload_probe.dll") {
            SX_REQUIRE(rec.hit_count == 1);
            SX_REQUIRE(rec.last_args[0] == 0x1ull);
            SX_REQUIRE(rec.last_args[3] == 0x4ull);
            saw_delay_hit = true;
        }
    }
    SX_REQUIRE(saw_delay_hit);

    // 7. Verify Emulator::BootPackage with in_process=true runs ScarlettGuestMain cleanly.
    blackwall::EmulatorConfig cfg;
    cfg.in_process = true;
    cfg.force_relocate = true;
    cfg.shim_directory = BLACKWALL_BINARY_DIR;
    blackwall::Emulator emu(cfg);
    auto boot_st = emu.BootPackage(probe_dir.string());
    if (!boot_st.ok()) {
        std::cerr << "[test_inproc_loader] BootPackage(--in-process) failed: "
                  << boot_st.message << "\n";
        return 1;
    }

    // 8. An image with stripped relocations must not load away from its preferred base.
    {
        const std::filesystem::path fixed_dll =
            std::filesystem::path(BLACKWALL_BINARY_DIR) / "test_inproc_loader_fixed.dll";
        std::filesystem::copy_file(probe_dll, fixed_dll,
                                   std::filesystem::copy_options::overwrite_existing);
        {
            std::fstream f(fixed_dll, std::ios::in | std::ios::out | std::ios::binary);
            IMAGE_DOS_HEADER dos{};
            IMAGE_NT_HEADERS64 nt{};
            f.read(reinterpret_cast<char*>(&dos), sizeof(dos));
            f.seekg(dos.e_lfanew);
            f.read(reinterpret_cast<char*>(&nt), sizeof(nt));
            nt.FileHeader.Characteristics |= IMAGE_FILE_RELOCS_STRIPPED;
            nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC] = {};
            f.seekp(dos.e_lfanew);
            f.write(reinterpret_cast<const char*>(&nt), sizeof(nt));
            SX_REQUIRE(f.good());
        }
        blackwall::MappedPeImage fixed;
        SX_REQUIRE(!fixed.MapFile(fixed_dll.string(), redirects, hle_reg, opts).ok());
        SX_REQUIRE(!fixed.IsMapped());
        std::filesystem::remove(fixed_dll);
    }

    // 9. The map lifecycle (blackwall-core#38).
    //
    // The report is "the process dies with 0xC0000409 after a map reported
    // success", triggered by an extra ~1 KB heap block allocated after the
    // mapping and freed at scope exit. A successful map therefore has to be
    // undoable completely: once the image is gone, no host registration may
    // still name it, or the next allocation, thread exit or process exit walks
    // freed memory and the host terminates the process instead of the guest.
    //
    // Each round maps, runs the parts of the image that touch host state
    // (relocations, a C++ exception through the image's unwind table, implicit
    // TLS on this thread and on a new one, a stub call and the delay-load
    // stub), then gives the image back and checks every trace of it is gone.
    // The round count also exceeds the loader's TLS slot table, so a slot the
    // teardown forgot fails the run here instead of after 32 title loads.
    {
        // The report's own trigger, and the same shape the maintainers tried:
        // a heap block allocated after the mapping and freed at scope exit.
        const auto heap_trigger = [] {
            std::vector<uint8_t> block(1024, 0xCD);
            auto* raw = new uint8_t[1024];
            raw[0] = block[0];
            raw[1023] = 0xAB;
            delete[] raw;
            const std::string text(512, 'a');
            SX_REQUIRE(text.size() == 512);
        };

        const blackwall::LoaderResidualState baseline = blackwall::ResidualLoaderState();
        SX_REQUIRE(baseline.guest_modules >= 1);

        constexpr int kRounds = 40;
        for (int round = 0; round < kRounds; ++round) {
            heap_trigger();
            uint64_t image_base = 0;
            uint64_t unwind_probe_pc = 0;
            uint64_t stub_thunk_address = 0;
            {
                blackwall::MappedPeImage image;
                const auto map_st = image.MapFile(probe_dll.string(), redirects, hle_reg, opts);
                if (!map_st.ok()) {
                    std::cerr << "[test_inproc_loader] round " << round
                              << " MapFile failed: " << map_st.message << "\n";
                    return 1;
                }
                image_base = image.MappedBase();
                SX_REQUIRE(image.IsMapped());
                // The image itself, plus every side-by-side package DLL this
                // mapping loaded through the loader (F33: those are mapped and
                // registered as guest modules rather than handed to the host
                // loader), so the count is a floor and the teardown below is
                // what has to return it to the baseline exactly.
                SX_REQUIRE(blackwall::ResidualLoaderState().guest_modules >=
                           baseline.guest_modules + 1);
                SX_REQUIRE(blackwall::ResidualLoaderState().guest_tls_slots ==
                           baseline.guest_tls_slots + 1);

                // An address the image's own unwind table describes, so the
                // lookup below proves the registration, not a stray entry.
                const auto* image_bytes = reinterpret_cast<const uint8_t*>(image_base);
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
                    image_bytes +
                    reinterpret_cast<const IMAGE_DOS_HEADER*>(image_bytes)->e_lfanew);
                const auto& dir =
                    nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
                SX_REQUIRE(dir.VirtualAddress != 0 && dir.Size >= sizeof(RUNTIME_FUNCTION));
                const auto* first =
                    reinterpret_cast<const RUNTIME_FUNCTION*>(image_bytes + dir.VirtualAddress);
                unwind_probe_pc = image_base + first->BeginAddress;
                DWORD64 unwind_base = 0;
                SX_REQUIRE(RtlLookupFunctionEntry(unwind_probe_pc, &unwind_base, nullptr) !=
                           nullptr);
                SX_REQUIRE(unwind_base == image_base);

                // Guest code that touches host state, as in steps 4-6.
                using ProbeRelocFn = uint64_t (*)();
                using ProbeThrowFn = int (*)(int);
                using ProbeTlsFn = int (*)();
                const auto unwind_probe_reloc = reinterpret_cast<ProbeRelocFn>(
                    image.GetExportAddress("ProbeRelocatedGlobal"));
                const auto probe_throw = reinterpret_cast<ProbeThrowFn>(
                    image.GetExportAddress("ProbeThrowCatch"));
                const auto probe_tls = reinterpret_cast<ProbeTlsFn>(
                    image.GetExportAddress("ProbeThreadLocalCounter"));
                const auto probe_named = reinterpret_cast<ProbeRelocFn>(
                    image.GetExportAddress("ProbeMissingNamedStub"));
                const auto probe_delay = reinterpret_cast<ProbeRelocFn>(
                    image.GetExportAddress("ProbeDelayLoadStub"));
                SX_REQUIRE(unwind_probe_reloc && probe_throw && probe_tls && probe_named && probe_delay);
                SX_REQUIRE(unwind_probe_reloc() == 0x5CA81E7700001234ull);
                SX_REQUIRE(probe_throw(round) == round + 1);
                SX_REQUIRE(probe_tls() == 42);
                int on_thread = 0;
                std::thread worker([&] { on_thread = probe_tls(); });
                worker.join();
                SX_REQUIRE(on_thread == 42);
                SX_REQUIRE(probe_named() == 0x55AA1234ull);
                SX_REQUIRE(probe_delay() == 0x55AA1234ull);

                // The generated trampoline this image's IAT points at. It must
                // not stay executable once the image is given back.
                for (const auto& r : image.Resolutions()) {
                    if (r.kind == blackwall::ImportResolutionKind::StubThunk) {
                        stub_thunk_address = r.resolved_address;
                        break;
                    }
                }
                SX_REQUIRE(stub_thunk_address != 0);
                SX_REQUIRE(image.Stubs().StubCount() >= 1);

                image.Unmap();
                SX_REQUIRE(!image.IsMapped());
                // Nor may the records that name the departed image survive it,
                // or the next dispatch reports a hit for an image that is gone.
                SX_REQUIRE(image.Stubs().StubCount() == 0);
                SX_REQUIRE(image.Stubs().TotalHitCount() == 0);
                SX_REQUIRE(image.Resolutions().empty());
            }

            // The 1 KB trigger again, now that the image has been given back.
            heap_trigger();

            // A stub thunk page is host memory the loader made executable on
            // behalf of the image. It has to go back with it: a stale pointer
            // the guest cached before the unmap must fault, not run a
            // trampoline for an image that reported success and is gone.
            MEMORY_BASIC_INFORMATION thunk_mbi{};
            SX_REQUIRE(VirtualQuery(reinterpret_cast<const void*>(stub_thunk_address), &thunk_mbi,
                                    sizeof(thunk_mbi)) != 0);
            SX_REQUIRE(thunk_mbi.State != MEM_COMMIT);

            // Nothing the loader registered for that image may survive it.
            const blackwall::LoaderResidualState after = blackwall::ResidualLoaderState();
            SX_REQUIRE(after.guest_modules == baseline.guest_modules);
            SX_REQUIRE(after.guest_tls_slots == baseline.guest_tls_slots);
            SX_REQUIRE(after.guest_at_exit_entries == baseline.guest_at_exit_entries);

            // ... and neither may the unwind table or the committed pages.
            DWORD64 unwind_base = 0;
            SX_REQUIRE(RtlLookupFunctionEntry(unwind_probe_pc, &unwind_base, nullptr) == nullptr);
            MEMORY_BASIC_INFORMATION mbi{};
            SX_REQUIRE(VirtualQuery(reinterpret_cast<const void*>(image_base), &mbi,
                                    sizeof(mbi)) != 0);
            SX_REQUIRE(mbi.State != MEM_COMMIT);
        }

        // The same object, mapped again. Unmap() runs at the top of MapFile, so
        // the new image must start from an empty stub table instead of
        // inheriting the trampolines and records of the image it replaced.
        {
            blackwall::MappedPeImage image;
            SX_REQUIRE(image.MapFile(probe_dll.string(), redirects, hle_reg, opts).ok());
            const size_t first_stubs = image.Stubs().StubCount();
            SX_REQUIRE(first_stubs >= 1);
            SX_REQUIRE(image.MapFile(probe_dll.string(), redirects, hle_reg, opts).ok());
            SX_REQUIRE(image.Stubs().StubCount() == first_stubs);
            uint32_t highest_stub_id = 0;
            bool saw_stub = false;
            for (const auto& r : image.Resolutions()) {
                if (r.kind == blackwall::ImportResolutionKind::StubThunk) {
                    highest_stub_id = (std::max)(highest_stub_id, r.stub_id);
                    saw_stub = true;
                }
            }
            SX_REQUIRE(saw_stub);
            SX_REQUIRE(static_cast<size_t>(highest_stub_id) + 1 == first_stubs);
            image.Unmap();
            SX_REQUIRE(image.Stubs().StubCount() == 0);
        }
    }

    std::cout << "[test_inproc_loader] PASSED (relocs=" << mapped.RelocationsApplied()
              << ", imports=" << mapped.Resolutions().size()
              << ", stubs=" << mapped.Stubs().StubCount() << ")\n";
    return 0;
}
