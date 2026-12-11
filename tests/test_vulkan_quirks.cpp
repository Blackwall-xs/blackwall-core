// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// The extension quirk table (issue #206, scope item 4).
//
// Pure table logic: no device, no loader, no Vulkan. The tests pin the lookup
// semantics (vendor match, inclusive bounds, open-ended upper bound) and the
// two vendor version encodings the table entries are written against.

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <string_view>

#include "blackwall/gpu/vulkan_quirks.h"

namespace {

using blackwall::gpu::DecodeAmdDriverVersion;
using blackwall::gpu::DecodeNvidiaDriverVersion;
using blackwall::gpu::EncodeAmdDriverVersion;
using blackwall::gpu::EncodeNvidiaDriverVersion;
using blackwall::gpu::ExtensionBanned;
using blackwall::gpu::FindExtensionBan;
using blackwall::gpu::kDriverVersionAny;
using blackwall::gpu::kVendorAmd;
using blackwall::gpu::kVendorAny;
using blackwall::gpu::kVendorIntel;
using blackwall::gpu::kVendorNvidia;

void TestVendorMatch() {
    // The NVIDIA row bans the extension on that vendor only below 530; the
    // AMD row (driver triage 2026-12-11) bans it at every version.
    SX_REQUIRE(ExtensionBanned("VK_EXT_graphics_pipeline_library", kVendorNvidia, 0u));
    SX_REQUIRE(ExtensionBanned("VK_EXT_graphics_pipeline_library", kVendorAmd, 0u));
    SX_REQUIRE(ExtensionBanned("VK_EXT_graphics_pipeline_library", kVendorAmd,
                               kDriverVersionAny));
    SX_REQUIRE(!ExtensionBanned("VK_EXT_graphics_pipeline_library", kVendorIntel, 0u));

    // The AMD row for extended dynamic state 3 does not reach NVIDIA.
    const uint32_t in_range = EncodeAmdDriverVersion(24u, 1u, 0u);
    SX_REQUIRE(ExtensionBanned("VK_EXT_extended_dynamic_state3", kVendorAmd, in_range));
    SX_REQUIRE(!ExtensionBanned("VK_EXT_extended_dynamic_state3", kVendorNvidia, in_range));

    // An extension with no row at all is never banned.
    SX_REQUIRE(!ExtensionBanned("VK_KHR_swapchain", kVendorNvidia, 0u));
    SX_REQUIRE(FindExtensionBan("VK_KHR_swapchain", kVendorAmd, kDriverVersionAny) == nullptr);
}

void TestBounds() {
    const uint32_t last_banned = EncodeNvidiaDriverVersion(529u, 0u);
    const uint32_t first_allowed = EncodeNvidiaDriverVersion(530u, 0u);
    SX_REQUIRE(ExtensionBanned("VK_EXT_graphics_pipeline_library", kVendorNvidia, last_banned));
    SX_REQUIRE(!ExtensionBanned("VK_EXT_graphics_pipeline_library", kVendorNvidia, first_allowed));

    // The upper bound itself is inclusive: the largest value below 530.0 is
    // still banned.
    const uint32_t range_top = EncodeNvidiaDriverVersion(529u, 255u, 63u, 63u);
    SX_REQUIRE(ExtensionBanned("VK_EXT_graphics_pipeline_library", kVendorNvidia, range_top));

    // A bounded-below row bans only inside its range: below it, inside it and
    // above it.
    const uint32_t before = EncodeAmdDriverVersion(23u, 255u, 63u, 63u);
    const uint32_t inside = EncodeAmdDriverVersion(24u, 1u, 0u);
    const uint32_t after = EncodeAmdDriverVersion(24u, 3u, 0u);
    SX_REQUIRE(!ExtensionBanned("VK_EXT_extended_dynamic_state3", kVendorAmd, before));
    SX_REQUIRE(ExtensionBanned("VK_EXT_extended_dynamic_state3", kVendorAmd, inside));
    SX_REQUIRE(!ExtensionBanned("VK_EXT_extended_dynamic_state3", kVendorAmd, after));

    // The AMD graphics-pipeline-library row is open-ended, and its reason
    // names the observed failure.
    const blackwall::gpu::ExtensionBan* amd_gpl =
        FindExtensionBan("VK_EXT_graphics_pipeline_library", kVendorAmd, 0x800161u);
    SX_REQUIRE(amd_gpl != nullptr);
    SX_REQUIRE(amd_gpl->driver_min == 0u);
    SX_REQUIRE(amd_gpl->driver_max == kDriverVersionAny);
    SX_REQUIRE(amd_gpl->reason != nullptr);

    // The reason travels with the entry, so a triage note reaches the log.
    const blackwall::gpu::ExtensionBan* ban =
        FindExtensionBan("VK_EXT_extended_dynamic_state3", kVendorAmd, inside);
    SX_REQUIRE(ban != nullptr);
    SX_REQUIRE(ban->reason != nullptr && ban->reason[0] != '\0');
}

void TestAnyVendor() {
    // The kVendorAny row bans on every vendor, at every driver version.
    SX_REQUIRE(ExtensionBanned("VK_EXT_descriptor_heap", kVendorIntel, 0u));
    SX_REQUIRE(ExtensionBanned("VK_EXT_descriptor_heap", kVendorAmd, kDriverVersionAny));
    SX_REQUIRE(ExtensionBanned("VK_EXT_descriptor_heap", 0x5140u, 0x12345678u));
    SX_REQUIRE(FindExtensionBan("VK_EXT_descriptor_heap", kVendorNvidia, 0u) != nullptr);
}

void TestNvidiaEncoding() {
    const uint32_t raw = EncodeNvidiaDriverVersion(537u, 13u, 4u, 7u);
    const blackwall::gpu::DecodedDriverVersion v = DecodeNvidiaDriverVersion(raw);
    SX_REQUIRE(v.major == 537u);
    SX_REQUIRE(v.minor == 13u);
    SX_REQUIRE(v.patch == 4u);
    SX_REQUIRE(v.revision == 7u);

    // Round-trip through the encoder the table rows use.
    SX_REQUIRE(DecodeNvidiaDriverVersion(EncodeNvidiaDriverVersion(530u, 0u)).major == 530u);
}

void TestAmdEncoding() {
    const uint32_t raw = EncodeAmdDriverVersion(23u, 10u, 1u, 4u);
    const blackwall::gpu::DecodedDriverVersion v = DecodeAmdDriverVersion(raw);
    SX_REQUIRE(v.major == 23u);
    SX_REQUIRE(v.minor == 10u);
    SX_REQUIRE(v.patch == 1u);
    SX_REQUIRE(v.revision == 4u);

    SX_REQUIRE(DecodeAmdDriverVersion(EncodeAmdDriverVersion(24u, 3u, 0u)).major == 24u);
}

}  // namespace

int main() {
    TestVendorMatch();
    TestBounds();
    TestAnyVendor();
    TestNvidiaEncoding();
    TestAmdEncoding();
    std::puts("test_vulkan_quirks: all checks passed");
    return 0;
}
