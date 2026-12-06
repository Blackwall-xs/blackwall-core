// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall {

struct PeSectionInfo {
    std::string name;
    uint32_t virtual_address = 0;
    uint32_t virtual_size = 0;
    uint32_t raw_data_offset = 0;
    uint32_t raw_data_size = 0;
    uint32_t characteristics = 0;
};

struct PeImportSymbol {
    bool by_ordinal = false;
    uint16_t ordinal = 0;
    std::string name;
};

struct PeImportModule {
    std::string dll_name;
    std::string redirected_target;
    bool is_scarlett_hle = false;
    std::vector<PeImportSymbol> symbols;
};

struct PeImageInfo {
    std::string file_path;
    bool is_pe64 = false;
    uint16_t machine = 0;
    uint16_t subsystem = 0;
    uint64_t image_base = 0;
    uint32_t entry_point_rva = 0;
    uint32_t size_of_image = 0;
    std::vector<PeSectionInfo> sections;
    std::vector<PeImportModule> imports;
};

class DllRedirectionTable {
public:
    DllRedirectionTable();

    void RegisterRedirect(const std::string& guest_dll, const std::string& host_dll, bool is_hle);
    bool Resolve(const std::string& guest_dll, std::string& out_host_dll, bool& out_is_hle) const;

    // Visits every registered (guest_dll, host_dll, is_hle) entry. Guest names
    // are lower-case as stored in the table.
    void ForEachRedirect(
        const std::function<void(const std::string&, const std::string&, bool)>& visit) const;

private:
    struct Entry {
        std::string host_dll;
        bool is_hle = false;
    };
    std::unordered_map<std::string, Entry> entries_;
};

// Converts one field of an IMAGE_DELAYLOAD_DESCRIPTOR to an RVA. Modern
// descriptors (Attributes bit 0 set) already hold RVAs; older ones hold virtual
// addresses relative to the preferred image base. Zero fields stay zero.
uint32_t DelayLoadFieldToRva(uint32_t attributes, uint32_t field,
                              uint64_t preferred_image_base) noexcept;

Status InspectPeFile(const std::string& pe_path,
                     const DllRedirectionTable& redirects,
                     PeImageInfo& out_info);

}  // namespace blackwall
