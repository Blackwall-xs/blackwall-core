#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::rdna2 {

enum class HwStage : uint8_t {
    Ls = 0,
    Hs = 1,
    Es = 2,
    Gs = 3,
    Vs = 4,
    Ps = 5,
    Ms = 6,
    Cs = 7,
};

struct RootLayoutEntry {
    uint32_t root_type = 0;
    uint32_t table_offset = 0;  // in dwords
    uint32_t user_sgprs = 0;
    uint32_t base_register = 0;
    uint8_t first_user_data_dword = 0;
    uint8_t root_slot = 0;
};

struct UsedResourceEntry {
    uint8_t resource_type = 0;
    uint8_t root_type = 0;
    uint32_t table_offset = 0;  // in dwords
    uint32_t lower_bound = 0;
    uint32_t stride = 0;
    uint8_t descriptor_dwords = 0;
    uint8_t first_user_data_dword = 0;
    uint8_t root_slot = 0;
};

struct NativeProgram {
    HwStage stage = HwStage::Cs;
    bool wave64 = true;
    uint16_t vgprs = 0;
    uint16_t sgprs = 0;
    uint32_t lds_bytes = 0;
    std::array<uint32_t, 3> threads = {1, 1, 1};
    std::vector<uint8_t> code;
    std::vector<RootLayoutEntry> layout;
    std::vector<UsedResourceEntry> used;
};

// Standard single-stream RFC 1950 (zlib) inflate for XBCH blobs.
Status InflateZlib(
    const uint8_t* src,
    size_t src_size,
    size_t expected_size,
    std::vector<uint8_t>& out);

// Extracts all native GFX10/RDNA2 programs from an Xbox DXIL part (XDAT -> XBCH/FSSM)
// or an ACCC/FSPX compute part.
Status ExtractNativePrograms(
    const uint8_t* part,
    size_t size,
    std::vector<NativeProgram>& out_programs);

}  // namespace blackwall::rdna2
