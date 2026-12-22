// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1018: LiftOptionsDigest covers the DXR/FSSM metadata a lift declares,
// and the lift cache keeps its report table tied to the resident modules.
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "blackwall/gpu/lift_cache.h"
#include "blackwall/gpu/rdna2_lifter.h"

using namespace blackwall;
using blackwall::gpu::MakeTranslatorIdentity;
using blackwall::gpu::NextLiftDeviceToken;
using blackwall::rdna2::kLiftPassAbiVersion;
using blackwall::rdna2::LiftCache;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftOptionsDigest;
using blackwall::rdna2::MakeLiftKey;
using blackwall::rdna2::NativeProgram;

namespace {

void PushU32(std::vector<uint8_t>& bytes, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        bytes.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFFu));
    }
}

NativeProgram SimpleProgram(uint32_t vgprs) {
    NativeProgram program{};
    program.stage = blackwall::rdna2::HwStage::Cs;
    program.wave64 = false;
    program.threads = {32u, 1u, 1u};
    program.vgprs = static_cast<uint8_t>(vgprs & 0xFFu);
    program.sgprs = 16;
    PushU32(program.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 128u);
    PushU32(program.code, (0x17Fu << 23) | (1u << 16));
    return program;
}

uint64_t DigestOf(const NativeProgram& program) {
    LiftOptions options{};
    return LiftOptionsDigest(program, options, kLiftPassAbiVersion);
}

std::filesystem::path FreshDir(const char* name) {
    static int invocation = 0;
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        (std::string(name) + "-" + std::to_string(invocation++));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(!ec);
    return dir;
}

void TestDigestMetadata() {
    const NativeProgram base = SimpleProgram(16u);
    const uint64_t base_digest = DigestOf(base);

    auto differs = [&](NativeProgram changed) {
        return DigestOf(changed) != base_digest;
    };

    {
        NativeProgram p = base;
        p.as_payload_bytes = 16;
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        p.as_payload_sgpr = 2;
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        p.as_dispatch[0] = 2;
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        p.mesh_prim_param_base += 1;
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        p.hs_patch_constants_from_control_points = true;
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        p.dxr_export_kind = blackwall::rdna2::DxrExportKind::kCallable;
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        p.dxr_export_name = "other_export";
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        p.dxr_payload_bytes = 32;
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        p.dxr_attribute_bytes = 16;
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        p.dxr_ray_flags = 1;
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        p.layout_declared = true;
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        blackwall::rdna2::RootLayoutEntry row{};
        p.layout.push_back(row);
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        blackwall::rdna2::UsedResourceEntry row{};
        p.used.push_back(row);
        SX_REQUIRE(differs(p));
    }
    {
        NativeProgram p = base;
        blackwall::rdna2::CacheInputElement input{};
        input.name = "POSITION";
        p.inputs.push_back(input);
        NativeProgram same = p;
        const uint64_t with_input = DigestOf(p);
        SX_REQUIRE(with_input != base_digest);
        same.inputs[0].name = "COLOR";
        SX_REQUIRE(DigestOf(same) != with_input);
        same = p;
        same.inputs[0].index += 1;
        SX_REQUIRE(DigestOf(same) != with_input);
        same = p;
        same.inputs[0].format += 1;
        SX_REQUIRE(DigestOf(same) != with_input);
        same = p;
        same.inputs[0].offset += 4;
        SX_REQUIRE(DigestOf(same) != with_input);
    }

    // Every field of the layout and used rows moves the digest too.
    blackwall::rdna2::RootLayoutEntry layout_base{};
    layout_base.root_type = 1;
    layout_base.table_offset = 2;
    layout_base.user_sgprs = 3;
    layout_base.base_register = 4;
    layout_base.first_user_data_dword = 5;
    layout_base.root_slot = 6;
    layout_base.register_space = 7;
    auto with_layout = [&](blackwall::rdna2::RootLayoutEntry row) {
        NativeProgram p = base;
        p.layout.push_back(row);
        return p;
    };
    const uint64_t layout_digest = DigestOf(with_layout(layout_base));
    {
        auto row = layout_base; row.root_type += 1;
        SX_REQUIRE(DigestOf(with_layout(row)) != layout_digest);
        row = layout_base; row.table_offset += 1;
        SX_REQUIRE(DigestOf(with_layout(row)) != layout_digest);
        row = layout_base; row.user_sgprs += 1;
        SX_REQUIRE(DigestOf(with_layout(row)) != layout_digest);
        row = layout_base; row.base_register += 1;
        SX_REQUIRE(DigestOf(with_layout(row)) != layout_digest);
        row = layout_base; row.first_user_data_dword += 1;
        SX_REQUIRE(DigestOf(with_layout(row)) != layout_digest);
        row = layout_base; row.root_slot += 1;
        SX_REQUIRE(DigestOf(with_layout(row)) != layout_digest);
        row = layout_base; row.register_space += 1;
        SX_REQUIRE(DigestOf(with_layout(row)) != layout_digest);
    }

    blackwall::rdna2::UsedResourceEntry used_base{};
    used_base.resource_type = 1;
    used_base.root_type = 2;
    used_base.table_offset = 3;
    used_base.lower_bound = 4;
    used_base.stride = 8;
    used_base.descriptor_dwords = 5;
    used_base.first_user_data_dword = 6;
    used_base.root_slot = 7;
    used_base.value_type = 8;
    used_base.components = 9;
    used_base.register_space = 10;
    auto with_used = [&](blackwall::rdna2::UsedResourceEntry row) {
        NativeProgram p = base;
        p.used.push_back(row);
        return p;
    };
    const uint64_t used_digest = DigestOf(with_used(used_base));
    {
        auto row = used_base; row.resource_type += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
        row = used_base; row.root_type += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
        row = used_base; row.table_offset += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
        row = used_base; row.lower_bound += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
        row = used_base; row.stride += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
        row = used_base; row.descriptor_dwords += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
        row = used_base; row.first_user_data_dword += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
        row = used_base; row.root_slot += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
        row = used_base; row.value_type += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
        row = used_base; row.components += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
        row = used_base; row.register_space += 1;
        SX_REQUIRE(DigestOf(with_used(row)) != used_digest);
    }

    // Equal metadata still gives the same digest and key.
    NativeProgram same = base;
    SX_REQUIRE(DigestOf(same) == base_digest);
    LiftOptions options{};
    SX_REQUIRE(MakeLiftKey(base, options, 0).options_digest == base_digest);
}

void TestMemoryReportsFollowMemoryEntries() {
    const LiftOptions options{};
    const NativeProgram p1 = SimpleProgram(16u);
    const NativeProgram p2 = SimpleProgram(24u);

    const std::filesystem::path dir = FreshDir("blackwall_i1018_reports");
    {
        LiftCache writer(dir.string());
        std::vector<uint8_t> bytes;
        SX_REQUIRE(writer.Lift(p1, options, bytes).ok());
        SX_REQUIRE(writer.Lift(p2, options, bytes).ok());
        SX_REQUIRE(writer.MemoryEntries() == 2u);
        SX_REQUIRE(writer.MemoryReportEntries() == 2u);
    }

    // A disk reload under a cap that cannot hold the entry keeps neither the
    // module nor a report entry behind.
    {
        LiftCache cache(dir.string());
        cache.SetMemoryCapBytes(1u);
        std::vector<uint8_t> bytes;
        blackwall::rdna2::LiftReport report{};
        SX_REQUIRE(cache.Lookup(MakeLiftKey(p1, options, 0), bytes, &report));
        SX_REQUIRE(!bytes.empty());
        SX_REQUIRE(cache.MemoryEntries() == 0u);
        SX_REQUIRE(cache.MemoryReportEntries() == 0u);
    }
    // Warm-up under the same cap loads nothing resident and leaves no reports.
    {
        LiftCache cache(dir.string());
        cache.SetMemoryCapBytes(1u);
        const uint32_t loaded = cache.WarmUpFromDisk();
        SX_REQUIRE(loaded == 2u);
        SX_REQUIRE(cache.MemoryEntries() == 0u);
        SX_REQUIRE(cache.MemoryReportEntries() == 0u);
    }
    // Clear, translator reload and device teardown all clear the report table
    // with the modules it describes.
    {
        LiftCache cache;
        std::vector<uint8_t> bytes;
        SX_REQUIRE(cache.Lift(p1, options, bytes).ok());
        SX_REQUIRE(cache.MemoryEntries() == 1u);
        SX_REQUIRE(cache.MemoryReportEntries() == 1u);
        cache.Clear();
        SX_REQUIRE(cache.MemoryEntries() == 0u);
        SX_REQUIRE(cache.MemoryReportEntries() == 0u);

        SX_REQUIRE(cache.Lift(p1, options, bytes).ok());
        SX_REQUIRE(cache.MemoryReportEntries() == 1u);
        cache.ReloadTranslator(MakeTranslatorIdentity("blackwall.rdna2.dxil.lifter", 99u));
        SX_REQUIRE(cache.MemoryEntries() == 0u);
        SX_REQUIRE(cache.MemoryReportEntries() == 0u);

        SX_REQUIRE(cache.BindDevice(NextLiftDeviceToken()));
        SX_REQUIRE(cache.Lift(p1, options, bytes).ok());
        SX_REQUIRE(cache.MemoryReportEntries() == 1u);
        cache.RetireForDeviceTeardown();
        SX_REQUIRE(cache.MemoryEntries() == 0u);
        SX_REQUIRE(cache.MemoryReportEntries() == 0u);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

}  // namespace

int main() {
    TestDigestMetadata();
    TestMemoryReportsFollowMemoryEntries();
    std::printf("[test_lift_cache] digest metadata and report cleanup passed\n");
    return 0;
}
