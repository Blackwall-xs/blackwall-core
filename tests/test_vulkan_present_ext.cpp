// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #1006: the device-free decisions behind HDR10/PQ swapchain
// negotiation, mastering-display metadata selection and present wait/timing
// pacing. The same planning helpers the Vulkan backend feeds from its surface
// and device probes are checked here with no loader, no display and no GPU, so
// the portable Linux host target and the Windows CPU target cover the HDR10
// selection, the clean SDR fallback and the present timing telemetry rules.

#include "sx_check.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "blackwall/gpu/vulkan_backend.h"

namespace {

using blackwall::VulkanPresentTelemetry;
using blackwall::gpu::vk::ApplyPresentTimingSample;
using blackwall::gpu::vk::ApplyPresentWaitResult;
using blackwall::gpu::vk::DecideSwapchainSyncAction;
using blackwall::gpu::vk::DefaultHdr10Metadata;
using blackwall::gpu::vk::EnvSwitchExactOneValue;
using blackwall::gpu::vk::HdrMasteringMetadata;
using blackwall::gpu::vk::HdrSwapchainCaps;
using blackwall::gpu::vk::HdrSwapchainPlan;
using blackwall::gpu::vk::IsHdr10PresentFormat;
using blackwall::gpu::vk::kColorSpaceHdr10St2084;
using blackwall::gpu::vk::kColorSpaceSrgbNonlinear;
using blackwall::gpu::vk::kFormatR10G10B10A2Unorm;
using blackwall::gpu::vk::kFormatR16G16B16A16Float;
using blackwall::gpu::vk::kFormatR8G8B8A8Unorm;
using blackwall::gpu::vk::kFormatUndefinedSurface;
using blackwall::gpu::vk::PlanHdrSwapchain;
using blackwall::gpu::vk::PlanPresentTiming;
using blackwall::gpu::vk::PresentTimingCaps;
using blackwall::gpu::vk::PresentTimingPlan;
using blackwall::gpu::vk::PresentWaitOutcome;
using blackwall::gpu::vk::SwapchainSyncAction;
using blackwall::gpu::vk::SwapchainSurfaceFormat;

void TestHdrSurfaceNegotiationAndFallback() {
    const uint32_t kRgba8 = kFormatR8G8B8A8Unorm;
    const uint32_t kRgb10 = kFormatR10G10B10A2Unorm;
    const uint32_t kRgba16f = kFormatR16G16B16A16Float;

    SX_REQUIRE(IsHdr10PresentFormat(kRgb10));
    SX_REQUIRE(IsHdr10PresentFormat(kRgba16f));
    SX_REQUIRE(!IsHdr10PresentFormat(kRgba8));
    SX_REQUIRE(kColorSpaceSrgbNonlinear == 0u);
    SX_REQUIRE(kColorSpaceHdr10St2084 == 1000104008u);

    const SwapchainSurfaceFormat srgb_only[] = {
        {kRgba8, kColorSpaceSrgbNonlinear},
    };

    // No HDR10 request: the preferred format in sRGB, no metadata.
    HdrSwapchainCaps caps;
    caps.preferred_format = kRgba8;
    caps.swapchain_colorspace_extension = true;
    caps.hdr_metadata_extension = true;
    const HdrSwapchainPlan off = PlanHdrSwapchain(caps, srgb_only, 1);
    SX_REQUIRE(!off.hdr10);
    SX_REQUIRE(off.format == kRgba8);
    SX_REQUIRE(off.color_space == kColorSpaceSrgbNonlinear);
    SX_REQUIRE(!off.apply_hdr_metadata);

    const SwapchainSurfaceFormat hdr_offered[] = {
        {kRgba8, kColorSpaceSrgbNonlinear},
        {kRgb10, kColorSpaceHdr10St2084},
        {kRgb10, kColorSpaceSrgbNonlinear},
    };

    // HDR10 requested with both extensions and a 10-bit ST2084 surface format:
    // the HDR10 format and color space win, with mastering metadata applied.
    caps.hdr10_requested = true;
    const HdrSwapchainPlan hdr = PlanHdrSwapchain(caps, hdr_offered, 3);
    SX_REQUIRE(hdr.hdr10);
    SX_REQUIRE(hdr.format == kRgb10);
    SX_REQUIRE(hdr.color_space == kColorSpaceHdr10St2084);
    SX_REQUIRE(hdr.apply_hdr_metadata);

    // The requested format wins when it is itself an HDR10 format.
    HdrSwapchainCaps float_caps = caps;
    float_caps.preferred_format = kRgba16f;
    const SwapchainSurfaceFormat float_offered[] = {
        {kRgb10, kColorSpaceHdr10St2084},
        {kRgba16f, kColorSpaceHdr10St2084},
    };
    const HdrSwapchainPlan float_plan = PlanHdrSwapchain(float_caps, float_offered, 2);
    SX_REQUIRE(float_plan.hdr10);
    SX_REQUIRE(float_plan.format == kRgba16f);
    SX_REQUIRE(float_plan.color_space == kColorSpaceHdr10St2084);

    // A preferred 8-bit format does not block the HDR10 10-bit negotiation.
    HdrSwapchainCaps rgb8_preferred = caps;
    rgb8_preferred.preferred_format = kRgba8;
    const HdrSwapchainPlan rgb8_plan = PlanHdrSwapchain(rgb8_preferred, float_offered, 2);
    SX_REQUIRE(rgb8_plan.hdr10);
    SX_REQUIRE(rgb8_plan.format == kRgb10);
    SX_REQUIRE(rgb8_plan.color_space == kColorSpaceHdr10St2084);

    // Missing either extension is a clean sRGB fallback.
    HdrSwapchainCaps no_colorspace = caps;
    no_colorspace.swapchain_colorspace_extension = false;
    const HdrSwapchainPlan no_colorspace_plan = PlanHdrSwapchain(no_colorspace, hdr_offered, 3);
    SX_REQUIRE(!no_colorspace_plan.hdr10);
    SX_REQUIRE(no_colorspace_plan.format == kRgba8);
    SX_REQUIRE(no_colorspace_plan.color_space == kColorSpaceSrgbNonlinear);
    SX_REQUIRE(!no_colorspace_plan.apply_hdr_metadata);

    HdrSwapchainCaps no_metadata = caps;
    no_metadata.hdr_metadata_extension = false;
    const HdrSwapchainPlan no_metadata_plan = PlanHdrSwapchain(no_metadata, hdr_offered, 3);
    SX_REQUIRE(!no_metadata_plan.hdr10);
    SX_REQUIRE(no_metadata_plan.color_space == kColorSpaceSrgbNonlinear);
    SX_REQUIRE(!no_metadata_plan.apply_hdr_metadata);

    // A surface without any 10-bit ST2084 format is a clean sRGB fallback.
    const HdrSwapchainPlan no_surface_hdr = PlanHdrSwapchain(caps, srgb_only, 1);
    SX_REQUIRE(!no_surface_hdr.hdr10);
    SX_REQUIRE(no_surface_hdr.format == kRgba8);
    SX_REQUIRE(no_surface_hdr.color_space == kColorSpaceSrgbNonlinear);

    // A surface that only lists an 8-bit format with ST2084 is not accepted as
    // HDR10; the plan keeps the preferred sRGB format.
    const SwapchainSurfaceFormat bad_hdr[] = {
        {kRgba8, kColorSpaceHdr10St2084},
    };
    const HdrSwapchainPlan bad_hdr_plan = PlanHdrSwapchain(caps, bad_hdr, 1);
    SX_REQUIRE(!bad_hdr_plan.hdr10);
    SX_REQUIRE(bad_hdr_plan.format == kRgba8);
    SX_REQUIRE(bad_hdr_plan.color_space == kColorSpaceSrgbNonlinear);

    // An undefined surface format accepts the preferred format in sRGB.
    const SwapchainSurfaceFormat wildcard[] = {
        {kFormatUndefinedSurface, kColorSpaceSrgbNonlinear},
    };
    HdrSwapchainCaps wildcard_caps;
    wildcard_caps.preferred_format = kRgba8;
    const HdrSwapchainPlan wildcard_plan = PlanHdrSwapchain(wildcard_caps, wildcard, 1);
    SX_REQUIRE(!wildcard_plan.hdr10);
    SX_REQUIRE(wildcard_plan.format == kRgba8);
    SX_REQUIRE(wildcard_plan.color_space == kColorSpaceSrgbNonlinear);

    // No surface format list keeps the requested format in sRGB.
    const HdrSwapchainPlan empty_plan = PlanHdrSwapchain(wildcard_caps, nullptr, 0);
    SX_REQUIRE(!empty_plan.hdr10);
    SX_REQUIRE(empty_plan.format == kRgba8);
    SX_REQUIRE(empty_plan.color_space == kColorSpaceSrgbNonlinear);
}

void TestHdr10MasteringMetadata() {
    const HdrMasteringMetadata metadata = DefaultHdr10Metadata();
    // BT.2020 primaries with a D65 white point.
    SX_REQUIRE(metadata.red.x > 0.707f && metadata.red.x < 0.709f);
    SX_REQUIRE(metadata.red.y > 0.291f && metadata.red.y < 0.293f);
    SX_REQUIRE(metadata.green.x > 0.169f && metadata.green.x < 0.171f);
    SX_REQUIRE(metadata.green.y > 0.796f && metadata.green.y < 0.798f);
    SX_REQUIRE(metadata.blue.x > 0.130f && metadata.blue.x < 0.132f);
    SX_REQUIRE(metadata.blue.y > 0.045f && metadata.blue.y < 0.047f);
    SX_REQUIRE(metadata.white.x > 0.3126f && metadata.white.x < 0.3128f);
    SX_REQUIRE(metadata.white.y > 0.3289f && metadata.white.y < 0.3291f);
    SX_REQUIRE(metadata.max_luminance == 1000.0f);
    SX_REQUIRE(metadata.min_luminance > 0.0f && metadata.min_luminance < 0.02f);
    SX_REQUIRE(metadata.max_content_light_level == 1000.0f);
    SX_REQUIRE(metadata.max_frame_average_light_level == 400.0f);
}

PresentTimingCaps AllPresentTimingCaps() {
    PresentTimingCaps caps;
    caps.timing_switch_enabled = true;
    caps.present_id_extension = true;
    caps.present_id_feature = true;
    caps.present_wait_extension = true;
    caps.present_wait_feature = true;
    caps.present_id2_extension = true;
    caps.present_id2_feature = true;
    caps.surface_capabilities2_extension = true;
    caps.calibrated_timestamps_extension = true;
    caps.present_timing_extension = true;
    caps.present_timing_feature = true;
    caps.present_at_absolute_time_feature = true;
    caps.present_at_relative_time_feature = true;
    return caps;
}

void TestPresentTimingPlanAndFallback() {
    // Nothing advertised: both paths off and no telemetry.
    PresentTimingCaps absent;
    const PresentTimingPlan none = PlanPresentTiming(absent);
    SX_REQUIRE(!none.supports_present_wait);
    SX_REQUIRE(!none.supports_present_timing);
    SX_REQUIRE(!none.enable_present_wait);
    SX_REQUIRE(!none.enable_present_timing);
    SX_REQUIRE(!none.record_telemetry);

    // Everything advertised but the switch off: capability is reported and
    // nothing is enabled, so the default FIFO present path is unchanged.
    PresentTimingCaps capped = AllPresentTimingCaps();
    capped.timing_switch_enabled = false;
    const PresentTimingPlan off = PlanPresentTiming(capped);
    SX_REQUIRE(off.supports_present_wait);
    SX_REQUIRE(off.supports_present_timing);
    SX_REQUIRE(!off.enable_present_id);
    SX_REQUIRE(!off.enable_present_wait);
    SX_REQUIRE(!off.enable_present_id2);
    SX_REQUIRE(!off.enable_present_timing);
    SX_REQUIRE(!off.absolute_time_pacing);
    SX_REQUIRE(!off.relative_time_pacing);
    SX_REQUIRE(!off.record_telemetry);

    // Everything advertised with the switch on: present wait and timing are
    // enabled with absolute and relative pacing and telemetry recording.
    const PresentTimingPlan on = PlanPresentTiming(AllPresentTimingCaps());
    SX_REQUIRE(on.supports_present_wait);
    SX_REQUIRE(on.supports_present_timing);
    SX_REQUIRE(on.enable_present_id);
    SX_REQUIRE(on.enable_present_wait);
    SX_REQUIRE(on.enable_present_id2);
    SX_REQUIRE(on.enable_present_timing);
    SX_REQUIRE(on.absolute_time_pacing);
    SX_REQUIRE(on.relative_time_pacing);
    SX_REQUIRE(on.record_telemetry);

    // Present wait requires VK_KHR_present_id and its feature.
    PresentTimingCaps no_present_id = AllPresentTimingCaps();
    no_present_id.present_id_feature = false;
    const PresentTimingPlan no_id_plan = PlanPresentTiming(no_present_id);
    SX_REQUIRE(!no_id_plan.supports_present_wait);
    SX_REQUIRE(!no_id_plan.enable_present_wait);
    SX_REQUIRE(!no_id_plan.enable_present_id);

    PresentTimingCaps no_wait_ext = AllPresentTimingCaps();
    no_wait_ext.present_wait_extension = false;
    const PresentTimingPlan no_wait_plan = PlanPresentTiming(no_wait_ext);
    SX_REQUIRE(!no_wait_plan.supports_present_wait);
    SX_REQUIRE(no_wait_plan.supports_present_timing);
    SX_REQUIRE(no_wait_plan.enable_present_timing);

    // Present timing requires VK_KHR_present_id2, calibrated timestamps and
    // the surface capabilities 2 instance extension, while present wait stays
    // available through its own extensions.
    PresentTimingCaps no_id2 = AllPresentTimingCaps();
    no_id2.present_id2_extension = false;
    const PresentTimingPlan no_id2_plan = PlanPresentTiming(no_id2);
    SX_REQUIRE(!no_id2_plan.supports_present_timing);
    SX_REQUIRE(!no_id2_plan.enable_present_timing);
    SX_REQUIRE(no_id2_plan.enable_present_wait);
    SX_REQUIRE(no_id2_plan.record_telemetry);

    PresentTimingCaps no_id2_feature = AllPresentTimingCaps();
    no_id2_feature.present_id2_feature = false;
    SX_REQUIRE(!PlanPresentTiming(no_id2_feature).supports_present_timing);

    PresentTimingCaps no_calibrated = AllPresentTimingCaps();
    no_calibrated.calibrated_timestamps_extension = false;
    SX_REQUIRE(!PlanPresentTiming(no_calibrated).supports_present_timing);

    PresentTimingCaps no_surface_caps2 = AllPresentTimingCaps();
    no_surface_caps2.surface_capabilities2_extension = false;
    SX_REQUIRE(!PlanPresentTiming(no_surface_caps2).supports_present_timing);

    PresentTimingCaps no_timing_feature = AllPresentTimingCaps();
    no_timing_feature.present_timing_feature = false;
    SX_REQUIRE(!PlanPresentTiming(no_timing_feature).supports_present_timing);

    PresentTimingCaps no_timing_ext = AllPresentTimingCaps();
    no_timing_ext.present_timing_extension = false;
    const PresentTimingPlan wait_only = PlanPresentTiming(no_timing_ext);
    SX_REQUIRE(wait_only.supports_present_wait);
    SX_REQUIRE(wait_only.enable_present_wait);
    SX_REQUIRE(!wait_only.supports_present_timing);
    SX_REQUIRE(!wait_only.enable_present_timing);
    SX_REQUIRE(wait_only.record_telemetry);

    // Present timing without absolute or relative time support records the
    // stage telemetry and leaves the target time zero.
    PresentTimingCaps query_only = AllPresentTimingCaps();
    query_only.present_at_absolute_time_feature = false;
    query_only.present_at_relative_time_feature = false;
    const PresentTimingPlan query_only_plan = PlanPresentTiming(query_only);
    SX_REQUIRE(query_only_plan.enable_present_timing);
    SX_REQUIRE(!query_only_plan.absolute_time_pacing);
    SX_REQUIRE(!query_only_plan.relative_time_pacing);
    SX_REQUIRE(query_only_plan.record_telemetry);
}

void TestPresentTelemetryHelpers() {
    VulkanPresentTelemetry telemetry;
    ApplyPresentWaitResult(telemetry, PresentWaitOutcome::Completed, 1500u);
    SX_REQUIRE(telemetry.present_wait_calls == 1u);
    SX_REQUIRE(telemetry.present_wait_completions == 1u);
    SX_REQUIRE(telemetry.present_wait_timeouts == 0u);
    SX_REQUIRE(telemetry.present_wait_failures == 0u);
    SX_REQUIRE(telemetry.present_wait_total_ns == 1500u);
    SX_REQUIRE(telemetry.present_wait_last_ns == 1500u);

    ApplyPresentWaitResult(telemetry, PresentWaitOutcome::TimedOut, 2000u);
    SX_REQUIRE(telemetry.present_wait_calls == 2u);
    SX_REQUIRE(telemetry.present_wait_completions == 1u);
    SX_REQUIRE(telemetry.present_wait_timeouts == 1u);
    SX_REQUIRE(telemetry.present_wait_total_ns == 3500u);
    SX_REQUIRE(telemetry.present_wait_last_ns == 2000u);

    ApplyPresentWaitResult(telemetry, PresentWaitOutcome::Failed, 500u);
    SX_REQUIRE(telemetry.present_wait_calls == 3u);
    SX_REQUIRE(telemetry.present_wait_completions == 1u);
    SX_REQUIRE(telemetry.present_wait_timeouts == 1u);
    SX_REQUIRE(telemetry.present_wait_failures == 1u);
    SX_REQUIRE(telemetry.present_wait_total_ns == 4000u);
    SX_REQUIRE(telemetry.present_wait_last_ns == 500u);

    ApplyPresentTimingSample(telemetry, 7u, 1000000000u);
    SX_REQUIRE(telemetry.present_timing_records == 1u);
    SX_REQUIRE(telemetry.last_present_id == 7u);
    SX_REQUIRE(telemetry.last_present_time_ns == 1000000000u);

    // A zero id or zero timestamp leaves that field alone, and the record
    // still counts.
    ApplyPresentTimingSample(telemetry, 0u, 0u);
    SX_REQUIRE(telemetry.present_timing_records == 2u);
    SX_REQUIRE(telemetry.last_present_id == 7u);
    SX_REQUIRE(telemetry.last_present_time_ns == 1000000000u);

    ApplyPresentTimingSample(telemetry, 8u, 2000000000u);
    SX_REQUIRE(telemetry.present_timing_records == 3u);
    SX_REQUIRE(telemetry.last_present_id == 8u);
    SX_REQUIRE(telemetry.last_present_time_ns == 2000000000u);
}

const char* ReadSwitchEnv(const char* name, char** owned) {
#if defined(_WIN32)
    *owned = nullptr;
    size_t length = 0;
    if (_dupenv_s(owned, &length, name) != 0) return nullptr;
    return *owned;
#else
    (void)owned;
    return std::getenv(name);
#endif
}

void FreeSwitchEnv(char* owned) {
#if defined(_WIN32)
    std::free(owned);
#else
    (void)owned;
#endif
}

// Issue #1061: the present timing switch arms only on the exact value "1";
// "false", "off", "no" and other non-"1" values leave it disabled.
void TestPresentTimingSwitchExactOne() {
    SX_REQUIRE(EnvSwitchExactOneValue("1"));
    SX_REQUIRE(!EnvSwitchExactOneValue(nullptr));
    SX_REQUIRE(!EnvSwitchExactOneValue(""));
    SX_REQUIRE(!EnvSwitchExactOneValue("0"));
    SX_REQUIRE(!EnvSwitchExactOneValue("false"));
    SX_REQUIRE(!EnvSwitchExactOneValue("off"));
    SX_REQUIRE(!EnvSwitchExactOneValue("no"));
    SX_REQUIRE(!EnvSwitchExactOneValue("true"));
    SX_REQUIRE(!EnvSwitchExactOneValue("on"));
    SX_REQUIRE(!EnvSwitchExactOneValue("1 "));
    SX_REQUIRE(!EnvSwitchExactOneValue(" 1"));
    SX_REQUIRE(!EnvSwitchExactOneValue("01"));
    SX_REQUIRE(!EnvSwitchExactOneValue("10"));

    auto set_switch = [](const char* value) {
#if defined(_WIN32)
        _putenv_s("BLACKWALL_VULKAN_PRESENT_TIMING", value);
#else
        setenv("BLACKWALL_VULKAN_PRESENT_TIMING", value, 1);
#endif
    };
    const char* const disabled_values[] = {"false", "off", "no",
                                           "0",     "true", "on", ""};
    for (const char* value : disabled_values) {
        set_switch(value);
        char* owned = nullptr;
        const char* env = ReadSwitchEnv("BLACKWALL_VULKAN_PRESENT_TIMING", &owned);
        SX_REQUIRE(!EnvSwitchExactOneValue(env));
        PresentTimingCaps caps = AllPresentTimingCaps();
        caps.timing_switch_enabled = EnvSwitchExactOneValue(env);
        const PresentTimingPlan plan = PlanPresentTiming(caps);
        SX_REQUIRE(!plan.enable_present_wait);
        SX_REQUIRE(!plan.enable_present_timing);
        SX_REQUIRE(!plan.record_telemetry);
        FreeSwitchEnv(owned);
    }
    set_switch("1");
    {
        char* owned = nullptr;
        const char* armed = ReadSwitchEnv("BLACKWALL_VULKAN_PRESENT_TIMING", &owned);
        SX_REQUIRE(EnvSwitchExactOneValue(armed));
        PresentTimingCaps armed_caps = AllPresentTimingCaps();
        armed_caps.timing_switch_enabled = EnvSwitchExactOneValue(armed);
        const PresentTimingPlan armed_plan = PlanPresentTiming(armed_caps);
        SX_REQUIRE(armed_plan.enable_present_wait);
        SX_REQUIRE(armed_plan.enable_present_timing);
        SX_REQUIRE(armed_plan.record_telemetry);
        FreeSwitchEnv(owned);
    }
    set_switch("");
    {
        char* owned = nullptr;
        const char* env = ReadSwitchEnv("BLACKWALL_VULKAN_PRESENT_TIMING", &owned);
        SX_REQUIRE(!EnvSwitchExactOneValue(env));
        FreeSwitchEnv(owned);
    }

    // Issue #1061: only a completed fence wait hands the render semaphore to
    // the swapchain; a timed-out wait retires the sync objects instead of
    // destroying them while the command buffer may still be in flight.
    SX_REQUIRE(DecideSwapchainSyncAction(true, true) == SwapchainSyncAction::AdoptRendered);
    SX_REQUIRE(DecideSwapchainSyncAction(true, false) == SwapchainSyncAction::RetireDeferred);
    SX_REQUIRE(DecideSwapchainSyncAction(false, false) == SwapchainSyncAction::DestroyNow);
}

}  // namespace

int main() {
    TestHdrSurfaceNegotiationAndFallback();
    TestHdr10MasteringMetadata();
    TestPresentTimingPlanAndFallback();
    TestPresentTelemetryHelpers();
    TestPresentTimingSwitchExactOne();
    std::puts("test_vulkan_present_ext: all checks passed");
    return 0;
}
