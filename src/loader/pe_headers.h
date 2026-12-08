// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The PE/COFF headers the loader's fidelity stage reads out of a mapped image.
//
// They are spelled out here rather than taken from <windows.h> so the decisions
// built on them (the TLS redirect and the crash symbolizer's export lookup) are
// the same on every host: the layout is fixed by the PE/COFF specification and
// nothing in it changes between platforms.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace blackwall {
namespace pe {

#pragma pack(push, 1)
struct DosHeader {
    uint16_t e_magic;
    uint16_t e_cblp;
    uint16_t e_cp;
    uint16_t e_crlc;
    uint16_t e_cparhdr;
    uint16_t e_minalloc;
    uint16_t e_maxalloc;
    uint16_t e_ss;
    uint16_t e_sp;
    uint16_t e_csum;
    uint16_t e_ip;
    uint16_t e_cs;
    uint16_t e_lfarlc;
    uint16_t e_ovno;
    uint16_t e_res[4];
    uint16_t e_oemid;
    uint16_t e_oeminfo;
    uint16_t e_res2[10];
    int32_t e_lfanew;
};

struct FileHeader {
    uint16_t machine;
    uint16_t number_of_sections;
    uint32_t time_date_stamp;
    uint32_t pointer_to_symbol_table;
    uint32_t number_of_symbols;
    uint16_t size_of_optional_header;
    uint16_t characteristics;
};

struct DataDirectory {
    uint32_t virtual_address;
    uint32_t size;
};

struct OptionalHeader64 {
    uint16_t magic;
    uint8_t major_linker_version;
    uint8_t minor_linker_version;
    uint32_t size_of_code;
    uint32_t size_of_initialized_data;
    uint32_t size_of_uninitialized_data;
    uint32_t address_of_entry_point;
    uint32_t base_of_code;
    uint64_t image_base;
    uint32_t section_alignment;
    uint32_t file_alignment;
    uint16_t major_operating_system_version;
    uint16_t minor_operating_system_version;
    uint16_t major_image_version;
    uint16_t minor_image_version;
    uint16_t major_subsystem_version;
    uint16_t minor_subsystem_version;
    uint32_t win32_version_value;
    uint32_t size_of_image;
    uint32_t size_of_headers;
    uint32_t check_sum;
    uint16_t subsystem;
    uint16_t dll_characteristics;
    uint64_t size_of_stack_reserve;
    uint64_t size_of_stack_commit;
    uint64_t size_of_heap_reserve;
    uint64_t size_of_heap_commit;
    uint32_t loader_flags;
    uint32_t number_of_rva_and_sizes;
    DataDirectory data_directory[16];
};

struct TlsDirectory64 {
    uint64_t start_address_of_raw_data;
    uint64_t end_address_of_raw_data;
    uint64_t address_of_index;
    uint64_t address_of_call_backs;
    uint32_t size_of_zero_fill;
    uint32_t characteristics;
};

struct ExportDirectory {
    uint32_t characteristics;
    uint32_t time_date_stamp;
    uint16_t major_version;
    uint16_t minor_version;
    uint32_t name;
    uint32_t base;
    uint32_t number_of_functions;
    uint32_t number_of_names;
    uint32_t address_of_functions;
    uint32_t address_of_names;
    uint32_t address_of_name_ordinals;
};
#pragma pack(pop)

static_assert(offsetof(OptionalHeader64, data_directory) == 112, "IMAGE_OPTIONAL_HEADER64 layout");
static_assert(offsetof(TlsDirectory64, size_of_zero_fill) == 32, "IMAGE_TLS_DIRECTORY64 layout");

inline constexpr uint16_t kDosSignature = 0x5A4D;  // "MZ"
inline constexpr uint16_t kNtSignature = 0x4550;   // "PE"
inline constexpr uint16_t kPe32PlusMagic = 0x20B;

inline constexpr size_t kExportDirectoryIndex = 0;
inline constexpr size_t kTlsDirectoryIndex = 9;

// True when [address, address + bytes) lies inside [base, base + size). Every
// term is widened to 64 bits, so a crafted end address cannot wrap the sum.
inline bool RangeInImage(uint64_t address, uint64_t bytes, const uint8_t* base, uint32_t size) {
    const auto image = reinterpret_cast<uint64_t>(base);
    if (address < image) {
        return false;
    }
    const uint64_t offset = address - image;
    return offset <= size && bytes <= static_cast<uint64_t>(size) - offset;
}

// The optional header of the image at [base, base + size), or null when the
// image is smaller than its headers claim or is not a PE32+ image.
inline const OptionalHeader64* OptionalHeaderOf(const uint8_t* base, uint32_t size) {
    if (base == nullptr || size < sizeof(DosHeader)) {
        return nullptr;
    }
    DosHeader dos{};
    std::memcpy(&dos, base, sizeof(dos));
    if (dos.e_magic != kDosSignature || dos.e_lfanew < 0) {
        return nullptr;
    }
    const auto nt_offset = static_cast<uint64_t>(dos.e_lfanew);
    if (nt_offset + 4 + sizeof(FileHeader) + sizeof(OptionalHeader64) > size) {
        return nullptr;
    }
    uint32_t signature = 0;
    std::memcpy(&signature, base + nt_offset, sizeof(signature));
    if (signature != kNtSignature) {
        return nullptr;
    }
    FileHeader file{};
    std::memcpy(&file, base + nt_offset + 4, sizeof(file));
    if (file.size_of_optional_header < sizeof(OptionalHeader64)) {
        return nullptr;
    }
    const auto* optional =
        reinterpret_cast<const OptionalHeader64*>(base + nt_offset + 4 + sizeof(file));
    if (optional->magic != kPe32PlusMagic) {
        return nullptr;
    }
    return optional;
}

// One data directory of the image, or null when the image does not carry it.
inline const DataDirectory* DataDirectoryOf(const uint8_t* base, uint32_t size, size_t index) {
    const OptionalHeader64* optional = OptionalHeaderOf(base, size);
    if (optional == nullptr || optional->number_of_rva_and_sizes <= index) {
        return nullptr;
    }
    const DataDirectory& entry = optional->data_directory[index];
    if (entry.virtual_address == 0) {
        return nullptr;
    }
    return &entry;
}

}  // namespace pe
}  // namespace blackwall
