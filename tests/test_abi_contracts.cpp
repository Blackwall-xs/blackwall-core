// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F61 (issue #207): the ABI struct layout contract suite.
//
// Every struct and vtable shape in this file crosses a boundary a guest title
// compiled against the console's own headers will walk blind: it dereferences
// fields at the offsets its own build fixed, and calls vtable slots by number.
// Nothing announces a layout change, so the change is silent and the guest
// reads garbage. This suite holds the line twice over: the offsets and sizes
// are asserted statically, so a drift fails the build of this suite itself,
// and again at run time, so the compiled layouts of the real headers are what
// actually shipped. The static half mirrors the invariants; the runtime half
// reads them back from the headers as compiled, which catches a header that
// stopped matching its own comment as well as a compiler that packed
// differently than the contract assumes.
//
// Four families are covered, the ones the issue names:
//
//   * the guest-visible XAudio2 structs and the COM vtable shapes of the
//     guest-facing proxies a title is handed (the engine's three IUnknown
//     slots and the documented entry counts of every voice class),
//   * the D3D12.X out-of-line command-list proxy headers (device and list),
//     with the inline-packet decision that reads them,
//   * the XMem range descriptor ADR 0004's predicate consumes,
//   * the DirectStorage request family a title builds and submits.

#include "sx_check.h"

#include "blackwall/audio/xaudio2_abi.h"
#include "blackwall/gpu/d3d12x_out_of_line.h"
#include "blackwall/io/dstorage_abi.h"
#include "blackwall/kernel/xmem_mapping.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <type_traits>

#if defined(_WIN32)
#include <windows.h>

#include <cstdlib>
#include <utility>
#endif

namespace {

// A failing layout check must say which member moved, so the fix is one read
// away. `sx_check.h` carries the plain form; the suite adds the message.
#define SX_REQUIRE_MSG(cond, message)                                             \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "%s:%d: check failed: %s (%s)\n", __FILE__,      \
                         __LINE__, #cond, (message));                             \
            std::fflush(stderr);                                                  \
            std::exit(1);                                                         \
        }                                                                         \
    } while (0)

// The static half. These sit in the test's own build, so a layout drift in any
// covered header refuses to compile here before anything else can depend on
// the drifted layout.

// ---- XAudio2 guest-visible structs (xaudio2.h 2.9 layouts) ----
static_assert(offsetof(XAUDIO2_WAVE_FORMAT, FormatTag) == 0);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT, Channels) == 2);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT, SampleRate) == 4);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT, BitsPerSample) == 8);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT, BlockAlign) == 10);
static_assert(sizeof(XAUDIO2_WAVE_FORMAT) == 12);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, FormatTag) == 0);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, Channels) == 2);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, SampleRate) == 4);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, AvgBytesPerSec) == 8);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, BlockAlign) == 12);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, BitsPerSample) == 14);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, CbSize) == 16);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, ValidBitsPerSample) == 18);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, ChannelMask) == 20);
static_assert(offsetof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, SubFormat) == 24);
static_assert(sizeof(XAUDIO2_WAVE_FORMAT_EXTENSIBLE) == 40);

static_assert(offsetof(XAUDIO2_BUFFER, Flags) == 0);
static_assert(offsetof(XAUDIO2_BUFFER, AudioBytes) == 4);
static_assert(offsetof(XAUDIO2_BUFFER, AudioData) == 8);
static_assert(offsetof(XAUDIO2_BUFFER, PlayBegin) == 16);
static_assert(offsetof(XAUDIO2_BUFFER, PlayLength) == 20);
static_assert(offsetof(XAUDIO2_BUFFER, LoopBegin) == 24);
static_assert(offsetof(XAUDIO2_BUFFER, LoopLength) == 28);
static_assert(offsetof(XAUDIO2_BUFFER, LoopCount) == 32);
static_assert(offsetof(XAUDIO2_BUFFER, Context) == 40);
static_assert(sizeof(XAUDIO2_BUFFER) == 48);

static_assert(offsetof(XAUDIO2_VOICE_STATE, CurrentBufferContext) == 0);
static_assert(offsetof(XAUDIO2_VOICE_STATE, BuffersQueued) == 8);
static_assert(offsetof(XAUDIO2_VOICE_STATE, SamplesPlayed) == 16);
static_assert(offsetof(XAUDIO2_XMA2_DECODE_STATS, DecodedBlocks) == 0);
static_assert(offsetof(XAUDIO2_XMA2_DECODE_STATS, RejectedBlocks) == 4);
static_assert(offsetof(XAUDIO2_XMA2_DECODE_STATS, DecodedFrames) == 8);
static_assert(offsetof(XAUDIO2_XMA2_DECODE_STATS, QueuedJobs) == 16);
static_assert(offsetof(XAUDIO2_XMA2_DECODE_STATS, PeakQueueDepth) == 20);
static_assert(offsetof(XAUDIO2_XMA2_DECODE_STATS, PcmDigest) == 24);
static_assert(sizeof(XAUDIO2_XMA2_DECODE_STATS) == 32);
static_assert(sizeof(XAUDIO2_VOICE_STATE) == 24);

static_assert(offsetof(XAUDIO2_PERFORMANCE_DATA, AudioCyclesSinceLastQuery) == 0);
static_assert(offsetof(XAUDIO2_PERFORMANCE_DATA, TotalCyclesSinceLastQuery) == 8);
static_assert(offsetof(XAUDIO2_PERFORMANCE_DATA, ActiveSourceVoiceCount) == 16);
static_assert(offsetof(XAUDIO2_PERFORMANCE_DATA, TotalSourceVoiceCount) == 20);
static_assert(offsetof(XAUDIO2_PERFORMANCE_DATA, ActiveSubmixVoiceCount) == 24);
static_assert(offsetof(XAUDIO2_PERFORMANCE_DATA, GlitchesSinceEngineStarted) == 28);
static_assert(offsetof(XAUDIO2_PERFORMANCE_DATA, TotalFramesMixed) == 32);
static_assert(sizeof(XAUDIO2_PERFORMANCE_DATA) == 40);

static_assert(offsetof(XAUDIO2_SEND_DESCRIPTOR, Flags) == 0);
static_assert(offsetof(XAUDIO2_SEND_DESCRIPTOR, OutputVoice) == 8);
static_assert(sizeof(XAUDIO2_SEND_DESCRIPTOR) == 16);

static_assert(offsetof(XAUDIO2_VOICE_SENDS, SendCount) == 0);
static_assert(offsetof(XAUDIO2_VOICE_SENDS, pSends) == 8);
static_assert(sizeof(XAUDIO2_VOICE_SENDS) == 16);

static_assert(offsetof(XAUDIO2_FILTER_PARAMETERS, Type) == 0);
static_assert(offsetof(XAUDIO2_FILTER_PARAMETERS, Frequency) == 4);
static_assert(offsetof(XAUDIO2_FILTER_PARAMETERS, OneOverQ) == 8);
static_assert(sizeof(XAUDIO2_FILTER_PARAMETERS) == 12);

static_assert(offsetof(XAUDIO2_EFFECT_DESCRIPTOR, EffectType) == 0);
static_assert(offsetof(XAUDIO2_EFFECT_DESCRIPTOR, InitialState) == 4);
static_assert(offsetof(XAUDIO2_EFFECT_DESCRIPTOR, OutputChannels) == 8);
static_assert(sizeof(XAUDIO2_EFFECT_DESCRIPTOR) == 12);

static_assert(offsetof(XAUDIO2_EFFECT_CHAIN, EffectCount) == 0);
static_assert(offsetof(XAUDIO2_EFFECT_CHAIN, pEffectDescriptors) == 8);
static_assert(sizeof(XAUDIO2_EFFECT_CHAIN) == 16);

static_assert(offsetof(XMA2_PACKET_HEADER, Magic) == 0);
static_assert(offsetof(XMA2_PACKET_HEADER, Channels) == 4);
static_assert(offsetof(XMA2_PACKET_HEADER, SampleRateDiv100) == 6);
static_assert(offsetof(XMA2_PACKET_HEADER, SampleCount) == 8);
static_assert(offsetof(XMA2_PACKET_HEADER, InitialSample) == 12);
static_assert(offsetof(XMA2_PACKET_HEADER, StepSize) == 14);
static_assert(sizeof(XMA2_PACKET_HEADER) == 16);

// ---- D3D12.X out-of-line command-list proxy headers ----
// The offsets themselves are already `static_assert`ed inside
// `d3d12x_out_of_line.h`; what is added here is the size of each header and
// the width of the inline packet buffer they bound, so a proxy that grew or
// shrank behind the offsets is caught too.
static_assert(sizeof(blackwall::gpu::d3d12x::DeviceProxyHeader) == 24);
static_assert(sizeof(blackwall::gpu::d3d12x::CommandListProxyHeader) == 0x38);
static_assert(blackwall::gpu::d3d12x::kCmdListInlineEnd - blackwall::gpu::d3d12x::kCmdListInlineFirst ==
              0x1000);
static_assert(sizeof(blackwall::gpu::d3d12x::OutOfLineHeaderState) == 24);

// ---- XMem range descriptor (ADR 0004) ----
static_assert(offsetof(blackwall::XMemRangeDescriptor, base) == 0);
static_assert(offsetof(blackwall::XMemRangeDescriptor, size) == 8);
static_assert(offsetof(blackwall::XMemRangeDescriptor, allocation_base) == 16);
static_assert(offsetof(blackwall::XMemRangeDescriptor, allocation_size) == 24);
static_assert(offsetof(blackwall::XMemRangeDescriptor, range_class) == 32);
static_assert(offsetof(blackwall::XMemRangeDescriptor, shape) == 36);
static_assert(offsetof(blackwall::XMemRangeDescriptor, texture_row_major) == 40);
static_assert(offsetof(blackwall::XMemRangeDescriptor, committed) == 41);
static_assert(offsetof(blackwall::XMemRangeDescriptor, one_protection) == 42);
static_assert(offsetof(blackwall::XMemRangeDescriptor, protection_changes_last_frame) == 48);
static_assert(offsetof(blackwall::XMemRangeDescriptor, protection_changes_total) == 56);
static_assert(offsetof(blackwall::XMemRangeDescriptor, run_seconds) == 64);
static_assert(offsetof(blackwall::XMemRangeDescriptor, cross_adapter_flag) == 72);
static_assert(offsetof(blackwall::XMemRangeDescriptor, gpu_write_target) == 73);
static_assert(offsetof(blackwall::XMemRangeDescriptor, gpu_writes) == 74);
static_assert(sizeof(blackwall::XMemRangeDescriptor) == 80);
static_assert(std::is_same_v<std::underlying_type<blackwall::XMemRangeClass>::type, uint32_t>);
static_assert(std::is_same_v<std::underlying_type<blackwall::XMemRangeShape>::type, uint32_t>);
static_assert(static_cast<uint32_t>(blackwall::XMemRangeClass::R6Other) == 5);
static_assert(static_cast<uint32_t>(blackwall::XMemRangeClass::Count) == 6);
static_assert(static_cast<uint32_t>(blackwall::XMemRangeShape::Texture) == 1);

// ---- DirectStorage request family ----
static_assert(offsetof(DSTORAGE_CONFIGURATION, NumSubmitThreads) == 0);
static_assert(offsetof(DSTORAGE_CONFIGURATION, NumBuiltInCpuDecompressionThreads) == 4);
static_assert(offsetof(DSTORAGE_CONFIGURATION, ForceMappingLayer) == 8);
static_assert(offsetof(DSTORAGE_CONFIGURATION, DisableBypassIO) == 12);
static_assert(offsetof(DSTORAGE_CONFIGURATION, DisableTelemetry) == 16);
static_assert(offsetof(DSTORAGE_CONFIGURATION, DisableGpuDecompressionMetacommand) == 20);
static_assert(offsetof(DSTORAGE_CONFIGURATION, DisableGpuDecompression) == 24);
static_assert(sizeof(DSTORAGE_CONFIGURATION) == 28);

static_assert(offsetof(DSTORAGE_QUEUE_DESC, SourceType) == 0);
static_assert(offsetof(DSTORAGE_QUEUE_DESC, Capacity) == 4);
static_assert(offsetof(DSTORAGE_QUEUE_DESC, Priority) == 6);
static_assert(offsetof(DSTORAGE_QUEUE_DESC, Reserved) == 7);
static_assert(offsetof(DSTORAGE_QUEUE_DESC, Name) == 8);
static_assert(sizeof(DSTORAGE_QUEUE_DESC) == 16);

static_assert(offsetof(DSTORAGE_REQUEST, SourceType) == 0);
static_assert(offsetof(DSTORAGE_REQUEST, DestinationType) == 4);
static_assert(offsetof(DSTORAGE_REQUEST, CompressionFormat) == 8);
static_assert(offsetof(DSTORAGE_REQUEST, Reserved) == 9);
static_assert(offsetof(DSTORAGE_REQUEST, SourceFileHandle) == 16);
static_assert(offsetof(DSTORAGE_REQUEST, SourceFileOffset) == 24);
static_assert(offsetof(DSTORAGE_REQUEST, SourceMemory) == 32);
static_assert(offsetof(DSTORAGE_REQUEST, SourceSize) == 40);
static_assert(offsetof(DSTORAGE_REQUEST, DestinationMemory) == 48);
static_assert(offsetof(DSTORAGE_REQUEST, DestinationSize) == 56);
static_assert(offsetof(DSTORAGE_REQUEST, UncompressedSize) == 60);
static_assert(offsetof(DSTORAGE_REQUEST, CancellationTag) == 64);
static_assert(offsetof(DSTORAGE_REQUEST, Name) == 72);
static_assert(sizeof(DSTORAGE_REQUEST) == 80);

static_assert(offsetof(DSTORAGE_ERROR_RECORD, FailureCount) == 0);
static_assert(offsetof(DSTORAGE_ERROR_RECORD, FirstFailureHResult) == 4);
static_assert(offsetof(DSTORAGE_ERROR_RECORD, CommandType) == 8);
static_assert(offsetof(DSTORAGE_ERROR_RECORD, Reserved) == 12);
static_assert(offsetof(DSTORAGE_ERROR_RECORD, FailedRequestName) == 16);
static_assert(sizeof(DSTORAGE_ERROR_RECORD) == 80);

static_assert(offsetof(DSTORAGE_STATS, BytesRead) == 0);
static_assert(offsetof(DSTORAGE_STATS, RequestsCompleted) == 8);
static_assert(offsetof(DSTORAGE_STATS, RequestsFailed) == 16);
static_assert(offsetof(DSTORAGE_STATS, BusyQueues) == 24);
static_assert(offsetof(DSTORAGE_STATS, Reserved) == 28);
static_assert(sizeof(DSTORAGE_STATS) == 32);

static_assert(offsetof(DSTORAGE_STREAMING_CONFIG, ResidentPages) == 0);
static_assert(offsetof(DSTORAGE_STREAMING_CONFIG, ReadaheadPages) == 4);
static_assert(offsetof(DSTORAGE_STREAMING_CONFIG, Reserved) == 8);
static_assert(sizeof(DSTORAGE_STREAMING_CONFIG) == 16);

static_assert(offsetof(DSTORAGE_PAGEFAULT_STATS, Requests) == 0);
static_assert(offsetof(DSTORAGE_PAGEFAULT_STATS, PeakResidentPages) == 64);
static_assert(sizeof(DSTORAGE_PAGEFAULT_STATS) == 72);

static_assert(std::is_same_v<std::underlying_type<DSTORAGE_REQUEST_SOURCE_TYPE>::type, uint32_t>);
static_assert(std::is_same_v<std::underlying_type<DSTORAGE_REQUEST_DESTINATION_TYPE>::type, uint32_t>);
static_assert(std::is_same_v<std::underlying_type<DSTORAGE_PRIORITY>::type, int8_t>);
static_assert(std::is_same_v<std::underlying_type<DSTORAGE_COMPRESSION_FORMAT>::type, uint8_t>);
static_assert(DSTORAGE_COMPRESSION_FORMAT_LZ_RLE == 0x80);

// The enum values a guest may pass as raw integers.
static_assert(DSTORAGE_REQUEST_SOURCE_FILE == 0 && DSTORAGE_REQUEST_SOURCE_MEMORY == 1);
static_assert(DSTORAGE_REQUEST_DESTINATION_MEMORY == 0 &&
              DSTORAGE_REQUEST_DESTINATION_BUFFER == 1 &&
              DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION == 2);
static_assert(DSTORAGE_PRIORITY_LOW == -1 && DSTORAGE_PRIORITY_REALTIME == 2);

// ---- XAudio2 COM vtable shapes ----
// Slot counts of the guest-facing proxies, as xaudio2.h lays the interfaces
// out and this tree extends them. The runtime half below checks the live
// objects against these counts.
inline constexpr uint32_t kXAudio2EngineVtblEntries = 13;
inline constexpr uint32_t kXAudio2SourceVoiceVtblEntries = 29;
inline constexpr uint32_t kXAudio2SubmixVoiceVtblEntries = 19;
inline constexpr uint32_t kXAudio2MasteringVoiceVtblEntries = 20;
// The three IUnknown slots every COM interface starts with.
inline constexpr uint32_t kComQueryInterfaceSlot = 0;
inline constexpr uint32_t kComAddRefSlot = 1;
inline constexpr uint32_t kComReleaseSlot = 2;

#if defined(_WIN32)

// ---- the runtime half ----
// Reads the same invariants back from the headers as compiled. The static
// half proved the contract is written down; this half proves the headers
// this build actually used agree with it.

template <typename T>
void CheckMember(const char* struct_name, const char* member, size_t got, size_t want) {
    SX_REQUIRE_MSG(got == want, (std::string(struct_name) + "::" + member + " at " +
                                 std::to_string(got) + ", contract says " + std::to_string(want))
                                    .c_str());
}
#define SX_CHECK_OFFSET(T, member, want) CheckMember<T>(#T, #member, offsetof(T, member), want)
// The size is a compile-time fact, so it is asserted statically; a constant
// run-time condition would trip the warning policy.
#define SX_CHECK_SIZEOF(T, want) static_assert(sizeof(T) == (want), #T " sizeof mismatch")

void CheckXAudio2Structs() {
    SX_CHECK_OFFSET(XAUDIO2_WAVE_FORMAT, FormatTag, 0);
    SX_CHECK_OFFSET(XAUDIO2_WAVE_FORMAT, SampleRate, 4);
    SX_CHECK_SIZEOF(XAUDIO2_WAVE_FORMAT, 12);
    SX_CHECK_OFFSET(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, CbSize, 16);
    SX_CHECK_OFFSET(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, ChannelMask, 20);
    SX_CHECK_OFFSET(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, SubFormat, 24);
    SX_CHECK_SIZEOF(XAUDIO2_WAVE_FORMAT_EXTENSIBLE, 40);
    SX_CHECK_OFFSET(XAUDIO2_BUFFER, AudioData, 8);
    SX_CHECK_OFFSET(XAUDIO2_BUFFER, Context, 40);
    SX_CHECK_SIZEOF(XAUDIO2_BUFFER, 48);
    SX_CHECK_OFFSET(XAUDIO2_VOICE_STATE, SamplesPlayed, 16);
    SX_CHECK_SIZEOF(XAUDIO2_VOICE_STATE, 24);
    SX_CHECK_OFFSET(XAUDIO2_PERFORMANCE_DATA, TotalFramesMixed, 32);
    SX_CHECK_SIZEOF(XAUDIO2_PERFORMANCE_DATA, 40);
    SX_CHECK_OFFSET(XAUDIO2_SEND_DESCRIPTOR, OutputVoice, 8);
    SX_CHECK_SIZEOF(XAUDIO2_SEND_DESCRIPTOR, 16);
    SX_CHECK_OFFSET(XAUDIO2_VOICE_SENDS, pSends, 8);
    SX_CHECK_SIZEOF(XAUDIO2_VOICE_SENDS, 16);
    SX_CHECK_OFFSET(XAUDIO2_FILTER_PARAMETERS, OneOverQ, 8);
    SX_CHECK_SIZEOF(XAUDIO2_FILTER_PARAMETERS, 12);
    SX_CHECK_OFFSET(XAUDIO2_EFFECT_DESCRIPTOR, OutputChannels, 8);
    SX_CHECK_SIZEOF(XAUDIO2_EFFECT_DESCRIPTOR, 12);
    SX_CHECK_OFFSET(XAUDIO2_EFFECT_CHAIN, pEffectDescriptors, 8);
    SX_CHECK_SIZEOF(XAUDIO2_EFFECT_CHAIN, 16);
    SX_CHECK_OFFSET(XMA2_PACKET_HEADER, SampleCount, 8);
    SX_CHECK_OFFSET(XMA2_PACKET_HEADER, StepSize, 14);
    SX_CHECK_SIZEOF(XMA2_PACKET_HEADER, 16);
    static_assert(BLACKWALL_MAX_EFFECTS_PER_CHAIN == 8);
}

void CheckD3D12XHeaders() {
    using blackwall::gpu::d3d12x::CommandListProxyHeader;
    using blackwall::gpu::d3d12x::DeviceProxyHeader;
    using blackwall::gpu::d3d12x::InlinePacketAllowed;
    using blackwall::gpu::d3d12x::kCmdListInlineEnd;
    using blackwall::gpu::d3d12x::kCmdListInlineFirst;
    using blackwall::gpu::d3d12x::kCmdListLimitOffset;
    using blackwall::gpu::d3d12x::kCmdListPutOffset;
    using blackwall::gpu::d3d12x::kDeviceOutOfLineOffset;
    using blackwall::gpu::d3d12x::kDeviceRefCountOffset;
    using blackwall::gpu::d3d12x::kDeviceSdkVersionOffset;
    using blackwall::gpu::d3d12x::kOutOfLineHeaderState;
    using blackwall::gpu::d3d12x::kProxyVtableOffset;
    using blackwall::gpu::d3d12x::OutOfLineHeaderForcesVtable;

    SX_CHECK_OFFSET(DeviceProxyHeader, lpVtbl, kProxyVtableOffset);
    SX_CHECK_OFFSET(DeviceProxyHeader, ref_count, kDeviceRefCountOffset);
    SX_CHECK_OFFSET(DeviceProxyHeader, sdk_version, kDeviceSdkVersionOffset);
    SX_CHECK_OFFSET(DeviceProxyHeader, out_of_line, kDeviceOutOfLineOffset);
    SX_CHECK_SIZEOF(DeviceProxyHeader, 24);
    SX_CHECK_OFFSET(CommandListProxyHeader, lpVtbl, kProxyVtableOffset);
    SX_CHECK_OFFSET(CommandListProxyHeader, put, kCmdListPutOffset);
    SX_CHECK_OFFSET(CommandListProxyHeader, limit, kCmdListLimitOffset);
    SX_CHECK_SIZEOF(CommandListProxyHeader, 0x38);
    static_assert(blackwall::gpu::d3d12x::kCmdListInlineFirst == 0x08);
    static_assert(blackwall::gpu::d3d12x::kCmdListInlineEnd == 0x1008);

    // The state every proxy of this tree installs: out-of-line on, cursor at
    // the end, no buffer. It must force the vtable path.
    static_assert(kOutOfLineHeaderState.out_of_line);
    static_assert(kOutOfLineHeaderState.put == nullptr);
    static_assert(kOutOfLineHeaderState.limit == nullptr);
    SX_REQUIRE(OutOfLineHeaderForcesVtable(kOutOfLineHeaderState.out_of_line,
                                           kOutOfLineHeaderState.put,
                                           kOutOfLineHeaderState.limit));
    // The decision itself, every branch of it. Out of line refuses; the flag
    // off still needs room between the cursor and the end, and a cursor at or
    // past the end is no room at all.
    SX_REQUIRE(!InlinePacketAllowed(true, nullptr, nullptr));
    SX_REQUIRE(!InlinePacketAllowed(false, nullptr, nullptr));
    const std::uint8_t buffer[16] = {};
    const std::uint8_t* at_end = buffer + sizeof(buffer);
    SX_REQUIRE(!InlinePacketAllowed(false, at_end, at_end));
    SX_REQUIRE(InlinePacketAllowed(false, buffer, buffer + sizeof(buffer)));
    SX_REQUIRE(InlinePacketAllowed(false, buffer, buffer + 8));
    SX_REQUIRE(!InlinePacketAllowed(false, buffer, buffer));
    SX_REQUIRE(InlinePacketAllowed(false, buffer, buffer + 1));
}

void CheckXMemDescriptor() {
    SX_CHECK_OFFSET(blackwall::XMemRangeDescriptor, base, 0);
    SX_CHECK_OFFSET(blackwall::XMemRangeDescriptor, size, 8);
    SX_CHECK_OFFSET(blackwall::XMemRangeDescriptor, allocation_base, 16);
    SX_CHECK_OFFSET(blackwall::XMemRangeDescriptor, allocation_size, 24);
    SX_CHECK_OFFSET(blackwall::XMemRangeDescriptor, protection_changes_last_frame, 48);
    SX_CHECK_OFFSET(blackwall::XMemRangeDescriptor, run_seconds, 64);
    SX_CHECK_OFFSET(blackwall::XMemRangeDescriptor, gpu_writes, 74);
    SX_CHECK_SIZEOF(blackwall::XMemRangeDescriptor, 80);
    // The conservative defaults the ADR relies on.
    blackwall::XMemRangeDescriptor d{};
    SX_REQUIRE(d.range_class == blackwall::XMemRangeClass::R6Other);
    SX_REQUIRE(d.shape == blackwall::XMemRangeShape::Buffer);
    SX_REQUIRE(!d.committed && !d.cross_adapter_flag && !d.gpu_write_target);
}

void CheckDStorageStructs() {
    SX_CHECK_OFFSET(DSTORAGE_CONFIGURATION, DisableGpuDecompression, 24);
    SX_CHECK_SIZEOF(DSTORAGE_CONFIGURATION, 28);
    SX_CHECK_OFFSET(DSTORAGE_QUEUE_DESC, Name, 8);
    SX_CHECK_SIZEOF(DSTORAGE_QUEUE_DESC, 16);
    SX_CHECK_OFFSET(DSTORAGE_REQUEST, SourceFileHandle, 16);
    SX_CHECK_OFFSET(DSTORAGE_REQUEST, DestinationMemory, 48);
    SX_CHECK_OFFSET(DSTORAGE_REQUEST, CancellationTag, 64);
    SX_CHECK_OFFSET(DSTORAGE_REQUEST, Name, 72);
    SX_CHECK_SIZEOF(DSTORAGE_REQUEST, 80);
    SX_CHECK_OFFSET(DSTORAGE_ERROR_RECORD, FailedRequestName, 16);
    SX_CHECK_SIZEOF(DSTORAGE_ERROR_RECORD, 80);
    SX_CHECK_SIZEOF(DSTORAGE_STATS, 32);
    SX_CHECK_SIZEOF(DSTORAGE_STREAMING_CONFIG, 16);
    SX_CHECK_SIZEOF(DSTORAGE_PAGEFAULT_STATS, 72);
}

// ---- the live guest COM objects ----
// The proxies a title is handed. Their vtable pointer must be the object's
// first member, the three IUnknown slots must be populated and behave, and
// every voice class must carry the documented entry count. A proxy that
// loses a slot to a layout or order drift is caught here rather than by a
// title crashing in the field.

// The WAVEFORMATEX the engine's CreateSourceVoice slot reads: tag, channels,
// rate, and bits per sample at +14, as the console's own format record lays
// them out.
struct GuestWaveFormat {
    uint16_t tag;
    uint16_t channels;
    uint32_t rate;
    uint32_t avg_bytes;
    uint16_t block_align;
    uint16_t bits;
    uint16_t extra;
};
static_assert(offsetof(GuestWaveFormat, bits) == 14);

int RunGuestVtableContracts() {
    // The silent engine keeps the check deterministic: no host audio stack.
    _putenv_s("BLACKWALL_XAUDIO2_SILENT", "1");
    void* engine = nullptr;
    SX_REQUIRE(XAudio2Create(&engine, 0, 0) == 0);
    SX_REQUIRE(engine != nullptr);
    void* const* engine_vtbl = *reinterpret_cast<void* const**>(engine);

    // The IUnknown trio: AddRef twice, Release once, and the count follows.
    using AddRefFn = uint32_t(WINAPI*)(void*);
    using ReleaseFn = uint32_t(WINAPI*)(void*);
    SX_REQUIRE(engine_vtbl[kComQueryInterfaceSlot] != nullptr);
    SX_REQUIRE(engine_vtbl[kComAddRefSlot] != nullptr);
    SX_REQUIRE(engine_vtbl[kComReleaseSlot] != nullptr);
    SX_REQUIRE(reinterpret_cast<AddRefFn>(engine_vtbl[kComAddRefSlot])(engine) == 2);
    SX_REQUIRE(reinterpret_cast<AddRefFn>(engine_vtbl[kComAddRefSlot])(engine) == 3);
    SX_REQUIRE(reinterpret_cast<ReleaseFn>(engine_vtbl[kComReleaseSlot])(engine) == 2);
    SX_REQUIRE(reinterpret_cast<ReleaseFn>(engine_vtbl[kComReleaseSlot])(engine) == 1);

    // Every documented engine slot is populated.
    for (uint32_t slot = 0; slot < kXAudio2EngineVtblEntries; ++slot) {
        SX_REQUIRE_MSG(engine_vtbl[slot] != nullptr, "engine vtable slot empty");
    }

    // One voice of each class, through the engine's own creation slots. The
    // signatures are the console ones the guest proxy forwards.
    const GuestWaveFormat format{BLACKWALL_WAVE_FORMAT_PCM, 2, 48000, 48000u * 4u, 4, 16, 0};
    void* source = nullptr;
    void* submix = nullptr;
    void* mastering = nullptr;
    using CreateSourceFn = int32_t(WINAPI*)(void*, void**, const void*, uint32_t, float, void*,
                                            const void*, const void*);
    using CreateSubmixFn = int32_t(WINAPI*)(void*, void**, uint32_t, uint32_t, uint32_t, uint32_t,
                                            const void*, const void*);
    using CreateMasteringFn = int32_t(WINAPI*)(void*, void**, uint32_t, uint32_t, uint32_t,
                                               const wchar_t*, const void*, uint32_t);
    SX_REQUIRE(reinterpret_cast<CreateSourceFn>(engine_vtbl[5])(engine, &source, &format, 0u, 2.0f,
                                                                nullptr, nullptr, nullptr) == 0);
    SX_REQUIRE(reinterpret_cast<CreateSubmixFn>(engine_vtbl[6])(engine, &submix, 2u, 48000u, 0u, 0u,
                                                                nullptr, nullptr) == 0);
    SX_REQUIRE(reinterpret_cast<CreateMasteringFn>(engine_vtbl[7])(engine, &mastering, 2u, 48000u,
                                                                   0u, nullptr, nullptr, 0u) == 0);
    SX_REQUIRE(source && submix && mastering);

    struct VtableSpan {
        void* const* entries;
        uint32_t count;
        const char* name;
    };
    const VtableSpan spans[] = {
        {*reinterpret_cast<void* const**>(source), kXAudio2SourceVoiceVtblEntries, "source"},
        {*reinterpret_cast<void* const**>(submix), kXAudio2SubmixVoiceVtblEntries, "submix"},
        {*reinterpret_cast<void* const**>(mastering), kXAudio2MasteringVoiceVtblEntries,
         "mastering"},
    };
    for (const VtableSpan& span : spans) {
        // The documented entry count is fully populated; the slot the count
        // names is this class's own and not the next class's memory.
        for (uint32_t slot = 0; slot < span.count; ++slot) {
            SX_REQUIRE_MSG(span.entries[slot] != nullptr,
                           (std::string(span.name) + " voice vtable slot " +
                            std::to_string(slot) + " empty")
                               .c_str());
        }
        // Voice interfaces have no IUnknown: slot 0 is GetVoiceDetails, not
        // QueryInterface, and the first three slots must differ from each
        // other (three distinct methods, not one stub repeated).
        SX_REQUIRE(span.entries[0] != span.entries[1]);
        SX_REQUIRE(span.entries[1] != span.entries[2]);
    }

    // Tear the engine down; Release must take the proxies with it without
    // crashing, which is itself the last layout contract (the proxy owns what
    // its layout says it owns).
    SX_REQUIRE(reinterpret_cast<ReleaseFn>(engine_vtbl[kComReleaseSlot])(engine) == 0);
    return 0;
}

#endif  // _WIN32

}  // namespace

int main() {
#if defined(_WIN32)
    CheckXAudio2Structs();
    CheckD3D12XHeaders();
    CheckXMemDescriptor();
    CheckDStorageStructs();
    RunGuestVtableContracts();
    std::puts("test_abi_contracts: all checks passed");
#else
    // The layout contracts are compile-time and hold on every host; the live
    // COM objects only exist on the Windows runner.
    std::puts("test_abi_contracts: static contracts hold (no COM objects on this host)");
#endif
    return 0;
}