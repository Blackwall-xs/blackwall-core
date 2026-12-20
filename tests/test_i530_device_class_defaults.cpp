// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #530 - device-class-gated translator defaults carried into the
// translation cache key.
//
// What is checked here:
//  * the conservative RDNA 2 generation class: every window boundary of the
//    AMD classifier's PCI-sourced IDs, the AMD parts outside the window and
//    every other vendor, with the tag each class carries;
//  * the three switches: BLACKWALL_RDNA2_CLASS forces either side of the class,
//    BLACKWALL_HOST_WAVE pins the maximum wave lane count, BLACKWALL_PIXEL_LANE
//    forces either pixel lane form, and unset, empty, `auto` and garbage keep
//    the derived answer;
//  * the derived defaults: the host wave emulation on a 32-lane host, the
//    AMD-safe first-lane pixel form, and the unresolved process deriving the
//    choices the tree had before this stage;
//  * the lift key moving for every gated choice (host wave, pixel lane, LDS
//    wave fences, class tag) and for the effective loop counter cap and the two
//    loop switch states;
//  * the format 3 cache key: an entry of the previous format is refused,
//    counted and deleted, and the next lift rebuilds it in the current format;
//  * the wave cascade through the lift cache: a 32-lane host default lifts a
//    64-lane program that the emulation cannot place on its own wave instead
//    of refusing it.

#include "sx_check.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#include "blackwall/gpu/device_class.h"
#include "blackwall/gpu/rdna2_lifter.h"

using blackwall::gpu::AdapterVendorClass;
using blackwall::gpu::ConservativeRdna2Class;
using blackwall::gpu::DeriveHostLiftDefaults;
using blackwall::gpu::HostDeviceClassTag;
using blackwall::gpu::HostDeviceFacts;
using blackwall::gpu::HostDeviceInputs;
using blackwall::gpu::HostLiftDefaults;
using blackwall::gpu::kDeviceClassAmdBit;
using blackwall::gpu::kDeviceClassRdna2Bit;
using blackwall::gpu::ParsePixelLaneSource;
using blackwall::gpu::ParseRdna2ClassSource;
using blackwall::gpu::ParseWaveLaneSource;
using blackwall::gpu::PixelLaneForm;
using blackwall::gpu::PixelLaneSource;
using blackwall::gpu::Rdna2ClassSource;
using blackwall::gpu::ResolveHostDeviceFacts;
using blackwall::gpu::WaveLaneSource;
using blackwall::rdna2::HwStage;
using blackwall::rdna2::kLiftPassAbiVersion;
using blackwall::rdna2::LiftCache;
using blackwall::rdna2::LiftCacheChecksum;
using blackwall::rdna2::LiftCacheEntryHeader;
using blackwall::rdna2::LiftKey;
using blackwall::rdna2::LiftOptions;
using blackwall::rdna2::LiftOptionsDigest;
using blackwall::rdna2::MakeLiftKey;
using blackwall::rdna2::NativeProgram;

namespace {

constexpr uint32_t kAmdVendor = 0x1002;
constexpr uint32_t kNvidiaVendor = 0x10DE;
constexpr uint32_t kIntelVendor = 0x8086;
constexpr uint32_t kMicrosoftVendor = 0x1414;

HostDeviceFacts Facts(uint32_t vendor_id, uint32_t device_id, uint32_t wave_lanes,
                      const char* rdna2 = nullptr, const char* wave = nullptr,
                      const char* pixel = nullptr) {
    HostDeviceInputs inputs;
    inputs.vendor_id = vendor_id;
    inputs.device_id = device_id;
    inputs.max_wave_lanes = wave_lanes;
    return ResolveHostDeviceFacts(inputs, rdna2, wave, pixel);
}

void SetEnv(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value == nullptr ? "" : value);
#else
    if (value == nullptr) {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

void PushU32(std::vector<uint8_t>& bytes, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        bytes.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFFu));
    }
}

// A console program of the shape the lifter has always lifted: a move of an
// inline zero and an end. A 64-lane compute program of it runs whole 64-lane
// waves per group, so the 32-lane host-wave emulation can place it.
NativeProgram SimpleProgram(HwStage stage, bool wave64) {
    NativeProgram program{};
    program.stage = stage;
    program.wave64 = wave64;
    program.threads = wave64 ? std::array<uint32_t, 3>{64u, 1u, 1u}
                             : std::array<uint32_t, 3>{32u, 1u, 1u};
    program.vgprs = 16;
    program.sgprs = 16;
    PushU32(program.code, (0x3Fu << 25) | (0u << 17) | (1u << 9) | 128u);
    PushU32(program.code, (0x17Fu << 23) | (1u << 16));
    return program;
}

LiftOptions OptionsFromFacts(const HostDeviceFacts& facts) {
    const HostLiftDefaults defaults = DeriveHostLiftDefaults(facts);
    LiftOptions options{};
    options.host_wave_size = defaults.host_wave_size;
    options.pixel_heap_index = static_cast<LiftOptions::PixelHeapIndex>(defaults.pixel_lane);
    options.host_device_class_tag = defaults.device_class_tag;
    return options;
}

// ---------------------------------------------------------------------------

void Classification() {
    // Every RDNA 2 window the AMD classifier keeps, at its first and last ID.
    for (uint32_t id : {0x73A0u, 0x73BFu, 0x73C0u, 0x73DFu, 0x73E0u, 0x73EFu, 0x73F1u,
                        0x73FFu}) {
        SX_REQUIRE(ConservativeRdna2Class(kAmdVendor, id));
        const HostDeviceFacts facts = Facts(kAmdVendor, id, 64u);
        SX_REQUIRE(facts.vendor == AdapterVendorClass::kAmd);
        SX_REQUIRE(facts.rdna2);
        SX_REQUIRE(facts.rdna2_source == Rdna2ClassSource::kRange);
        SX_REQUIRE(HostDeviceClassTag(facts) == (kDeviceClassAmdBit | kDeviceClassRdna2Bit));
    }

    // One step outside a window, the Navi 33 ID that sits between two RDNA 2
    // windows, the older and newer generations and an AMD ID no window names
    // are not RDNA 2: the class is never guessed.
    for (uint32_t id : {0x739Fu, 0x7400u, 0x73F0u, 0x7310u, 0x7340u, 0x7440u, 0x7480u,
                        0x7550u, 0x7590u, 0x9999u, 0x0000u}) {
        SX_REQUIRE(!ConservativeRdna2Class(kAmdVendor, id));
        const HostDeviceFacts facts = Facts(kAmdVendor, id, 64u);
        SX_REQUIRE(facts.vendor == AdapterVendorClass::kAmd);
        SX_REQUIRE(!facts.rdna2);
        SX_REQUIRE(HostDeviceClassTag(facts) == kDeviceClassAmdBit);
    }

    // Other vendors, the software adapter and an adapter that names no vendor
    // are not RDNA 2 and carry no class bit.
    struct OtherVendor {
        uint32_t vendor_id;
        uint32_t device_id;
        AdapterVendorClass cls;
    };
    for (const OtherVendor& other : {OtherVendor{kNvidiaVendor, 0x2684u, AdapterVendorClass::kNvidia},
                                     OtherVendor{kIntelVendor, 0x56A0u, AdapterVendorClass::kIntel},
                                     OtherVendor{kMicrosoftVendor, 0x008Cu, AdapterVendorClass::kOther},
                                     OtherVendor{kAmdVendor + 1u, 0x73DFu, AdapterVendorClass::kOther},
                                     OtherVendor{0u, 0x73DFu, AdapterVendorClass::kUnknown}}) {
        SX_REQUIRE(!ConservativeRdna2Class(other.vendor_id, other.device_id));
        const HostDeviceFacts facts = Facts(other.vendor_id, other.device_id, 32u);
        SX_REQUIRE(facts.vendor == other.cls);
        SX_REQUIRE(!facts.rdna2);
        SX_REQUIRE(HostDeviceClassTag(facts) == 0u);
    }
}

void Overrides() {
    // RDNA 2 class: the on words force it on for any adapter, the off words
    // force it off even for an RDNA 2 ID.
    const HostDeviceFacts rdna2_id = Facts(kAmdVendor, 0x73DFu, 64u);
    const HostDeviceFacts nvidia = Facts(kNvidiaVendor, 0x2684u, 32u);
    for (const char* value : {"on", "ON", "On", "1", "true", "TRUE", "yes", "Yes"}) {
        SX_REQUIRE(ParseRdna2ClassSource(value) == Rdna2ClassSource::kForcedOn);
        const HostDeviceFacts forced = Facts(kNvidiaVendor, 0x2684u, 32u, value);
        SX_REQUIRE(forced.rdna2);
        SX_REQUIRE(forced.rdna2_source == Rdna2ClassSource::kForcedOn);
        SX_REQUIRE(HostDeviceClassTag(forced) == kDeviceClassRdna2Bit);
        const HostDeviceFacts unknown = Facts(0u, 0u, 0u, value);
        SX_REQUIRE(unknown.rdna2);
        SX_REQUIRE(HostDeviceClassTag(unknown) == kDeviceClassRdna2Bit);
    }
    for (const char* value : {"off", "OFF", "0", "false", "FALSE", "no", "No"}) {
        SX_REQUIRE(ParseRdna2ClassSource(value) == Rdna2ClassSource::kForcedOff);
        const HostDeviceFacts forced = Facts(kAmdVendor, 0x73DFu, 64u, value);
        SX_REQUIRE(!forced.rdna2);
        SX_REQUIRE(forced.rdna2_source == Rdna2ClassSource::kForcedOff);
        SX_REQUIRE(HostDeviceClassTag(forced) == kDeviceClassAmdBit);
    }
    for (const char* value : {static_cast<const char*>(nullptr), "", "auto", "AUTO", "garbage",
                              "2"}) {
        SX_REQUIRE(ParseRdna2ClassSource(value) == Rdna2ClassSource::kRange);
        SX_REQUIRE(Facts(kAmdVendor, 0x73DFu, 64u, value).rdna2 == rdna2_id.rdna2);
        SX_REQUIRE(Facts(kNvidiaVendor, 0x2684u, 32u, value).rdna2 == nvidia.rdna2);
    }

    // Maximum wave lanes: `32` and `64` pin it, everything else keeps the
    // probe's answer.
    SX_REQUIRE(ParseWaveLaneSource("32") == WaveLaneSource::kForced32);
    SX_REQUIRE(ParseWaveLaneSource("64") == WaveLaneSource::kForced64);
    for (const char* value : {static_cast<const char*>(nullptr), "", "auto", "3", "33", "64x"}) {
        SX_REQUIRE(ParseWaveLaneSource(value) == WaveLaneSource::kProbe);
        SX_REQUIRE(Facts(kAmdVendor, 0x73DFu, 64u, nullptr, value).max_wave_lanes == 64u);
    }
    {
        const HostDeviceFacts pinned32 = Facts(kAmdVendor, 0x73DFu, 64u, nullptr, "32");
        SX_REQUIRE(pinned32.max_wave_lanes == 32u);
        SX_REQUIRE(pinned32.wave_source == WaveLaneSource::kForced32);
        const HostDeviceFacts pinned64 = Facts(kNvidiaVendor, 0x2684u, 32u, nullptr, "64");
        SX_REQUIRE(pinned64.max_wave_lanes == 64u);
        SX_REQUIRE(pinned64.wave_source == WaveLaneSource::kForced64);
        SX_REQUIRE(Facts(kNvidiaVendor, 0x2684u, 0u, nullptr, "32").max_wave_lanes == 32u);
        SX_REQUIRE(Facts(kNvidiaVendor, 0x2684u, 32u, nullptr, "64").max_wave_lanes == 64u);
    }

    // Pixel lane form.
    SX_REQUIRE(ParsePixelLaneSource("per-lane") == PixelLaneSource::kForcedPerLane);
    SX_REQUIRE(ParsePixelLaneSource("PER-LANE") == PixelLaneSource::kForcedPerLane);
    SX_REQUIRE(ParsePixelLaneSource("first-lane") == PixelLaneSource::kForcedFirstLane);
    SX_REQUIRE(ParsePixelLaneSource("First-Lane") == PixelLaneSource::kForcedFirstLane);
    for (const char* value : {static_cast<const char*>(nullptr), "", "auto", "garbage", "1"}) {
        SX_REQUIRE(ParsePixelLaneSource(value) == PixelLaneSource::kDeviceClass);
    }

    // The variable names are the ones the docs state.
    SX_REQUIRE(std::strcmp(blackwall::gpu::kRdna2ClassEnvVar, "BLACKWALL_RDNA2_CLASS") == 0);
    SX_REQUIRE(std::strcmp(blackwall::gpu::kHostWaveEnvVar, "BLACKWALL_HOST_WAVE") == 0);
    SX_REQUIRE(std::strcmp(blackwall::gpu::kPixelLaneEnvVar, "BLACKWALL_PIXEL_LANE") == 0);

    // The environment reader resolves the same switches.
    SetEnv("BLACKWALL_RDNA2_CLASS", "on");
    SetEnv("BLACKWALL_HOST_WAVE", "32");
    SetEnv("BLACKWALL_PIXEL_LANE", "per-lane");
    {
        const HostDeviceFacts from_env =
            blackwall::gpu::HostDeviceFactsFromEnvironment(HostDeviceInputs{kNvidiaVendor, 0x2684u, 64u});
        SX_REQUIRE(from_env.rdna2);
        SX_REQUIRE(from_env.max_wave_lanes == 32u);
        SX_REQUIRE(from_env.pixel_lane_source == PixelLaneSource::kForcedPerLane);
        const HostLiftDefaults defaults = DeriveHostLiftDefaults(from_env);
        SX_REQUIRE(defaults.host_wave_size == 32u);
        SX_REQUIRE(defaults.pixel_lane == PixelLaneForm::kPerLane);
    }
    SetEnv("BLACKWALL_RDNA2_CLASS", nullptr);
    SetEnv("BLACKWALL_HOST_WAVE", nullptr);
    SetEnv("BLACKWALL_PIXEL_LANE", nullptr);
    {
        const HostDeviceFacts from_env =
            blackwall::gpu::HostDeviceFactsFromEnvironment(HostDeviceInputs{kAmdVendor, 0x73DFu, 64u});
        SX_REQUIRE(from_env.rdna2);
        SX_REQUIRE(from_env.max_wave_lanes == 64u);
        SX_REQUIRE(from_env.pixel_lane_source == PixelLaneSource::kDeviceClass);
    }
}

void DerivedDefaults() {
    // The host wave default: 32 lanes of maximum wave is the only class that
    // asks for the emulation; a 64-lane host, a narrower software range and an
    // unprobed host keep the program's own wave.
    for (uint32_t lanes : {0u, 4u, 16u, 64u, 128u}) {
        SX_REQUIRE(DeriveHostLiftDefaults(Facts(kAmdVendor, 0x73DFu, lanes)).host_wave_size == 0u);
    }
    SX_REQUIRE(DeriveHostLiftDefaults(Facts(kNvidiaVendor, 0x2684u, 32u)).host_wave_size == 32u);
    SX_REQUIRE(DeriveHostLiftDefaults(Facts(kIntelVendor, 0x56A0u, 32u)).host_wave_size == 32u);
    // The override forces either side: 32 asks for the emulation on a 64-lane
    // host, 64 keeps the program's own wave on a 32-lane one.
    SX_REQUIRE(DeriveHostLiftDefaults(Facts(kAmdVendor, 0x73DFu, 64u, nullptr, "32"))
                   .host_wave_size == 32u);
    SX_REQUIRE(DeriveHostLiftDefaults(Facts(kNvidiaVendor, 0x2684u, 32u, nullptr, "64"))
                   .host_wave_size == 0u);

    // The pixel lane: the AMD-safe first-lane form is the device class default
    // on every vendor (the tree defaulted to it since F25, so other vendors do
    // not change); the switch forces either side.
    for (const HostDeviceFacts& facts :
         {Facts(kAmdVendor, 0x73DFu, 64u), Facts(kAmdVendor, 0x7310u, 64u),
          Facts(kNvidiaVendor, 0x2684u, 32u), Facts(kIntelVendor, 0x56A0u, 32u),
          Facts(0u, 0u, 0u)}) {
        SX_REQUIRE(DeriveHostLiftDefaults(facts).pixel_lane == PixelLaneForm::kFirstLane);
    }
    for (uint32_t vendor : {kAmdVendor, kNvidiaVendor, kMicrosoftVendor, 0u}) {
        SX_REQUIRE(DeriveHostLiftDefaults(Facts(vendor, 0x73DFu, 64u, nullptr, nullptr, "per-lane"))
                       .pixel_lane == PixelLaneForm::kPerLane);
        SX_REQUIRE(DeriveHostLiftDefaults(Facts(vendor, 0x73DFu, 64u, nullptr, nullptr, "first-lane"))
                       .pixel_lane == PixelLaneForm::kFirstLane);
    }

    // The class tag: AMD bit and RDNA 2 bit, whatever the wave lanes say.
    SX_REQUIRE(HostDeviceClassTag(Facts(kAmdVendor, 0x73DFu, 64u)) == 3u);
    SX_REQUIRE(HostDeviceClassTag(Facts(kAmdVendor, 0x7440u, 64u)) == 1u);
    SX_REQUIRE(HostDeviceClassTag(Facts(kNvidiaVendor, 0x2684u, 32u, "on")) == 2u);
    SX_REQUIRE(HostDeviceClassTag(Facts(kAmdVendor, 0x73DFu, 64u, "off")) == 1u);

    // Before any device exists the process facts are unresolved and derive the
    // choices the tree passed before this stage.
    SX_REQUIRE(!blackwall::gpu::HostDeviceFactsResolved());
    const HostDeviceFacts unresolved = blackwall::gpu::ActiveHostDeviceFacts();
    SX_REQUIRE(unresolved.vendor == AdapterVendorClass::kUnknown);
    SX_REQUIRE(!unresolved.rdna2);
    SX_REQUIRE(unresolved.max_wave_lanes == 0u);
    const HostLiftDefaults unresolved_defaults = DeriveHostLiftDefaults(unresolved);
    SX_REQUIRE(unresolved_defaults.host_wave_size == 0u);
    SX_REQUIRE(unresolved_defaults.pixel_lane == PixelLaneForm::kFirstLane);
    SX_REQUIRE(unresolved_defaults.device_class_tag == 0u);

    // The log line names the class and the choices it derives.
    const std::string line = blackwall::gpu::FormatHostDeviceFactsLine(Facts(kAmdVendor, 0x73DFu, 64u));
    SX_REQUIRE(line.find("vendor=amd") != std::string::npos);
    SX_REQUIRE(line.find("rdna2=yes(range)") != std::string::npos);
    SX_REQUIRE(line.find("max_wave_lanes=64(probe)") != std::string::npos);
    SX_REQUIRE(line.find("host_wave=0") != std::string::npos);
    SX_REQUIRE(line.find("pixel_lane=first-lane(device-class)") != std::string::npos);
    const std::string wave32_line =
        blackwall::gpu::FormatHostDeviceFactsLine(Facts(kNvidiaVendor, 0x2684u, 32u));
    SX_REQUIRE(wave32_line.find("host_wave=32") != std::string::npos);
}

void CacheKeySensitivity() {
    const NativeProgram program = SimpleProgram(HwStage::Cs, /*wave64=*/true);
    const LiftOptions base{};
    const uint64_t base_key = MakeLiftKey(program, base, 0).combined;
    SX_REQUIRE(MakeLiftKey(program, base, 0).combined == base_key);

    // Every gated choice moves the key on its own.
    {
        LiftOptions flipped = base;
        flipped.host_wave_size = 32;  // the host wave default, forced on
        SX_REQUIRE(MakeLiftKey(program, flipped, 0).combined != base_key);
    }
    {
        LiftOptions flipped = base;
        flipped.pixel_heap_index = LiftOptions::PixelHeapIndex::kPerLane;  // the pixel lane form
        SX_REQUIRE(MakeLiftKey(program, flipped, 0).combined != base_key);
    }
    {
        LiftOptions flipped = base;
        flipped.lds_wave_fences = true;  // the existing adapter-derived fence choice
        SX_REQUIRE(MakeLiftKey(program, flipped, 0).combined != base_key);
    }
    for (uint32_t tag : {1u, 2u, 3u}) {
        LiftOptions flipped = base;
        flipped.host_device_class_tag = tag;  // the device class itself
        const uint64_t tag_key = MakeLiftKey(program, flipped, 0).combined;
        SX_REQUIRE(tag_key != base_key);
        if (tag > 1u) {
            LiftOptions previous = base;
            previous.host_device_class_tag = tag - 1u;
            SX_REQUIRE(tag_key != MakeLiftKey(program, previous, 0).combined);
        }
    }

    // The derived choices, not just hand-set options: the same program under
    // an RDNA 2 64-lane host, an RDNA 2 32-lane host and a 32-lane other
    // vendor host answers three different keys.
    const LiftKey amd64 = MakeLiftKey(program, OptionsFromFacts(Facts(kAmdVendor, 0x73DFu, 64u)), 0);
    const LiftKey amd32 =
        MakeLiftKey(program, OptionsFromFacts(Facts(kAmdVendor, 0x73DFu, 64u, nullptr, "32")), 0);
    const LiftKey nvidia32 =
        MakeLiftKey(program, OptionsFromFacts(Facts(kNvidiaVendor, 0x2684u, 32u)), 0);
    const LiftKey amd64_rdna_off =
        MakeLiftKey(program, OptionsFromFacts(Facts(kAmdVendor, 0x73DFu, 64u, "off")), 0);
    SX_REQUIRE(amd64.combined != amd32.combined);
    SX_REQUIRE(amd64.combined != nvidia32.combined);
    SX_REQUIRE(amd64.combined != amd64_rdna_off.combined);
    const LiftKey nvidia_per_lane = MakeLiftKey(
        program, OptionsFromFacts(Facts(kNvidiaVendor, 0x2684u, 32u, nullptr, nullptr, "per-lane")), 0);
    SX_REQUIRE(nvidia_per_lane.combined != nvidia32.combined);

    // A program the host wave default does not apply to keeps the same key:
    // on a 32-lane host a wave32 program is not emulated, only a 64-lane one.
    const NativeProgram wave32 = SimpleProgram(HwStage::Cs, /*wave64=*/false);
    const LiftKey wave32_nvidia32 =
        MakeLiftKey(wave32, OptionsFromFacts(Facts(kNvidiaVendor, 0x2684u, 32u)), 0);
    const LiftKey wave32_amd64 =
        MakeLiftKey(wave32, OptionsFromFacts(Facts(kAmdVendor, 0x73DFu, 64u)), 0);
    // The options differ (host wave 32 vs 0 is folded even for a wave32
    // program, and so is the class tag), so the keys differ: the fold is a
    // property of the option set, not of the program shape.
    SX_REQUIRE(wave32_nvidia32.combined != wave32_amd64.combined);

    // The effective loop counter cap and the two loop switch states are folded
    // as well (issue #527), so a run under another cap or switch never reuses
    // an entry made under this one.
    SetEnv("BLACKWALL_LOOP_COUNTER_CAP", "2048");
    const uint64_t capped_key = MakeLiftKey(program, base, 0).combined;
    SetEnv("BLACKWALL_LOOP_COUNTER_CAP", nullptr);
    SX_REQUIRE(capped_key != base_key);
    SetEnv("BLACKWALL_LOOP_REPORT", "1");
    const uint64_t report_key = MakeLiftKey(program, base, 0).combined;
    SetEnv("BLACKWALL_LOOP_REPORT", nullptr);
    SX_REQUIRE(report_key != base_key);
    SetEnv("BLACKWALL_LOOP_SHAPE", "1");
    const uint64_t shape_key = MakeLiftKey(program, base, 0).combined;
    SetEnv("BLACKWALL_LOOP_SHAPE", nullptr);
    SX_REQUIRE(shape_key != base_key);
    SX_REQUIRE(MakeLiftKey(program, base, 0).combined == base_key);
    SX_REQUIRE(LiftOptionsDigest(program, base, kLiftPassAbiVersion) ==
               MakeLiftKey(program, base, 0).options_digest);
}

void ReadHeader(const std::filesystem::path& path, LiftCacheEntryHeader* header,
                std::vector<uint8_t>* payload) {
    std::ifstream in(path, std::ios::binary);
    SX_REQUIRE(static_cast<bool>(in));
    in.read(reinterpret_cast<char*>(header), sizeof(*header));
    SX_REQUIRE(in.gcount() == static_cast<std::streamsize>(sizeof(*header)));
    if (payload != nullptr) {
        const uint64_t bytes = header->payload_bytes;
        payload->resize(static_cast<size_t>(bytes));
        if (bytes != 0) {
            in.read(reinterpret_cast<char*>(payload->data()), static_cast<std::streamsize>(bytes));
            SX_REQUIRE(in.gcount() == static_cast<std::streamsize>(bytes));
        }
    }
}

void WriteRawEntry(const std::filesystem::path& path, LiftCacheEntryHeader header,
                   const std::vector<uint8_t>& payload) {
    header.payload_bytes = payload.size();
    header.payload_checksum = LiftCacheChecksum(payload.data(), payload.size());
    header.header_checksum = 0;
    header.header_checksum = LiftCacheChecksum(&header, sizeof(header));
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    SX_REQUIRE(static_cast<bool>(out));
    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    if (!payload.empty()) {
        out.write(reinterpret_cast<const char*>(payload.data()),
                  static_cast<std::streamsize>(payload.size()));
    }
    out.flush();
    SX_REQUIRE(static_cast<bool>(out));
}

void CacheKeyVersionInvalidation() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "blackwall_i530_lift_cache";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(!ec);

    const NativeProgram program = SimpleProgram(HwStage::Cs, /*wave64=*/true);
    const HostDeviceFacts facts = Facts(kAmdVendor, 0x73DFu, 64u);
    const LiftOptions options = OptionsFromFacts(facts);
    SX_REQUIRE(options.host_device_class_tag == 3u);
    const LiftKey key = MakeLiftKey(program, options, 0);

    // A fresh lift writes one entry in the current format.
    {
        LiftCache cache(dir.string());
        std::vector<uint8_t> module;
        SX_REQUIRE(cache.Lift(program, options, module).ok());
        SX_REQUIRE(!module.empty());
        SX_REQUIRE(cache.Stats().writes == 1);
        LiftCacheEntryHeader header{};
        std::vector<uint8_t> payload;
        ReadHeader(cache.EntryPath(key), &header, &payload);
        SX_REQUIRE(header.format_version == LiftCache::kFormatVersion);
        SX_REQUIRE(header.key == key.combined);
        SX_REQUIRE(payload == module);
    }
    const std::filesystem::path entry_path = LiftCache(dir.string()).EntryPath(key);
    SX_REQUIRE(std::filesystem::exists(entry_path));

    // An entry of the previous format at this key is refused, counted and
    // deleted rather than served, and the next lift rebuilds it in the current
    // format.
    {
        LiftCacheEntryHeader header{};
        std::vector<uint8_t> payload;
        ReadHeader(entry_path, &header, &payload);
        header.format_version = LiftCache::kFormatVersion - 1u;
        WriteRawEntry(entry_path, header, payload);

        LiftCache reader(dir.string());
        std::vector<uint8_t> out;
        SX_REQUIRE(!reader.Lookup(key, out));
        SX_REQUIRE(reader.Stats().corrupt_rejections == 1);
        SX_REQUIRE(reader.Stats().hits == 0);
        SX_REQUIRE(!std::filesystem::exists(entry_path));

        SX_REQUIRE(reader.Lift(program, options, out).ok());
        SX_REQUIRE(reader.Stats().misses == 1);
        LiftCacheEntryHeader rebuilt{};
        ReadHeader(entry_path, &rebuilt, nullptr);
        SX_REQUIRE(rebuilt.format_version == LiftCache::kFormatVersion);
    }

    // The same through the warm-up sweep: an old-format file under a file name
    // of its own is refused and deleted, and the current-format entry beside
    // it is kept.
    {
        LiftCacheEntryHeader current{};
        std::vector<uint8_t> payload;
        ReadHeader(entry_path, &current, &payload);
        LiftCacheEntryHeader old = current;
        old.format_version = LiftCache::kFormatVersion - 1u;
        old.key = 0x0123456789ABCDEFull;
        WriteRawEntry(dir / "0123456789abcdef.dxilcache", old, payload);

        LiftCache warming(dir.string());
        const uint32_t loaded = warming.WarmUpFromDisk();
        SX_REQUIRE(loaded == 1u);
        SX_REQUIRE(warming.Stats().corrupt_rejections == 1);
        SX_REQUIRE(!std::filesystem::exists(dir / "0123456789abcdef.dxilcache"));
        SX_REQUIRE(std::filesystem::exists(entry_path));
    }
    std::filesystem::remove_all(dir, ec);
}

void WaveCascadeThroughTheCache() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "blackwall_i530_wave_cache";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(!ec);

    // A 64-lane compute program of whole 64-lane waves that uses the wave
    // lane index: the 32-lane host default lifts it with the emulation, and the
    // module differs from the one the program's own wave produces. Issue #565:
    // a wave-free program declares no wave width at all, so its native and
    // emulated modules are now the same bytes (checked below).
    NativeProgram wave64_cs = SimpleProgram(HwStage::Cs, /*wave64=*/true);
    {
        // `v_mbcnt_lo_u32_b32 v0, exec, 0` ahead of the end: the lowering
        // emits dx.op.waveGetLaneIndex, so the module declares its wave width.
        NativeProgram lane = SimpleProgram(HwStage::Cs, /*wave64=*/true);
        lane.code.clear();
        PushU32(lane.code, (0x35u << 26) | (0x365u << 16) | 0u);
        PushU32(lane.code, (128u << 9) | 126u);
        PushU32(lane.code, (0x17Fu << 23) | (1u << 16));
        wave64_cs = lane;
    }
    LiftOptions native{};
    LiftOptions emulated{};
    emulated.host_wave_size = 32;
    SX_REQUIRE(MakeLiftKey(wave64_cs, native, 0).combined !=
               MakeLiftKey(wave64_cs, emulated, 0).combined);

    LiftCache cache(dir.string());
    std::vector<uint8_t> native_module;
    SX_REQUIRE(cache.Lift(wave64_cs, native, native_module).ok());
    std::vector<uint8_t> emulated_module;
    SX_REQUIRE(cache.Lift(wave64_cs, emulated, emulated_module).ok());
    SX_REQUIRE(!native_module.empty());
    SX_REQUIRE(!emulated_module.empty());
    SX_REQUIRE(native_module != emulated_module);
    SX_REQUIRE(cache.MemoryEntries() == 2u);
    SX_REQUIRE(cache.Stats().misses == 2);
    SX_REQUIRE(cache.Stats().hits == 0);

    // A second lift of the emulated options answers from memory under its own
    // key: the cache never mixes the two answers.
    std::vector<uint8_t> again;
    SX_REQUIRE(cache.Lift(wave64_cs, emulated, again).ok());
    SX_REQUIRE(again == emulated_module);
    SX_REQUIRE(cache.Stats().hits == 1);

    // Issue #565: a wave-free 64-lane program declares no wave width, so the
    // emulated and native lifts emit the same module under their two keys.
    {
        const NativeProgram wave_free = SimpleProgram(HwStage::Cs, /*wave64=*/true);
        std::vector<uint8_t> native_free;
        std::vector<uint8_t> emulated_free;
        SX_REQUIRE(cache.Lift(wave_free, native, native_free).ok());
        SX_REQUIRE(cache.Lift(wave_free, emulated, emulated_free).ok());
        SX_REQUIRE(!native_free.empty());
        SX_REQUIRE(native_free == emulated_free);
    }

    // A 64-lane program whose stage the emulation cannot place (a vertex
    // program has no group-wide thread index) is not refused: the cascade
    // falls back to the program's own wave.
    const NativeProgram wave64_vs = SimpleProgram(HwStage::Vs, /*wave64=*/true);
    std::vector<uint8_t> vs_module;
    const blackwall::Status st = cache.Lift(wave64_vs, emulated, vs_module);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(!vs_module.empty());
    std::vector<uint8_t> vs_native;
    SX_REQUIRE(cache.Lift(wave64_vs, native, vs_native).ok());
    SX_REQUIRE(vs_module == vs_native);

    std::filesystem::remove_all(dir, ec);
}

}  // namespace

int main() {
    Classification();
    Overrides();
    DerivedDefaults();
    CacheKeySensitivity();
    CacheKeyVersionInvalidation();
    WaveCascadeThroughTheCache();
    std::cout << "[test_i530_device_class_defaults] all checks passed\n";
    return 0;
}
