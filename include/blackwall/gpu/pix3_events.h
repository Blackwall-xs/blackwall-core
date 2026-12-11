// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// Stage F78: the console's PIX3 binary wire-format markers, decoded.
//
// A title labels its render and compute passes with PIX events: BeginEvent,
// EndEvent and SetMarker calls on command lists and command queues. The
// payload a title hands BeginEvent/SetMarker is one of three shapes, named by
// the `Metadata` argument the call carries:
//
//   0 - a UTF-16 string (`Size` bytes of it, cut at the terminator),
//   1 - an ANSI (UTF-8) string,
//   2 - a PIX3 event blob, the binary format the PIX event runtime encodes.
//
// Before this stage the shim dropped the calls on the floor (`CmdListNoop`),
// so every pass name a title wrote was invisible to the runner's own
// forensics. The decoder here turns a payload into the readable pass name and
// the pass kind, whatever shape it arrived in, and refuses - never guesses -
// a blob it cannot parse.
//
// The blob layout this decoder reads is the runner's own reading of the PIX3
// event encoding, written from the format's public description and checked
// against the synthetic blobs the tests build; no PIX runtime source or binary
// is in this tree (docs/PROVENANCE.md). A blob the decoder cannot explain is
// refused with `false`, not shown as an empty name.
//
// Everything here is device-free: the same code runs in a unit test and inside
// the shim's marker handlers. The shim wiring is behind
// `BLACKWALL_PIX3_EVENTS=1` (decoding and the breadcrumb journal) and
// `BLACKWALL_PIX3_TIMING=1` (the per-pass timestamp brackets), both off by
// default.
namespace blackwall::gpu::pix3 {

// The call the payload arrived on. `EndEvent` carries no payload, but the kind
// still decides what a bare string payload means: a legacy string payload
// names the pass of the call it arrived on.
enum class EventKind : uint8_t {
    Begin,
    End,
    Marker,
};

// Which of the three payload shapes the decode answered.
enum class BlobFormat : uint8_t {
    Unknown = 0,
    UnicodeString,
    AnsiString,
    EventBlobV2,
    EventBlobLegacy,
};

struct DecodedEvent {
    BlobFormat format = BlobFormat::Unknown;
    // The pass kind the event itself declares. A bare string payload has no
    // kind of its own, so it takes the kind of the call it arrived on.
    EventKind kind = EventKind::Marker;
    // The pass name, UTF-8, with any format arguments applied.
    std::string name;
    // The event colour. A bare string payload carries none.
    uint32_t color = 0;
    bool has_color = false;
    // The event's own timestamp, in the event runtime's tick unit, from a V2
    // blob header. Legacy blobs and bare strings carry none.
    uint64_t timestamp = 0;
    // The payload was a formatted event (a format string with arguments).
    bool formatted = false;
    // The payload ran out before its own structure said it should: a string
    // without its terminator, or fewer arguments than the format named. What
    // could be decoded is in `name`; the flag is what keeps the truncation
    // from reading as a complete event.
    bool truncated = false;
};

// Decode one BeginEvent/SetMarker payload. `metadata` is the call's own
// `Metadata` argument, `data`/`size` its bytes. Returns false and leaves
// `out` at a refused event (format Unknown, empty name) when the payload
// cannot be explained: a size past the buffer, a header the format does not
// define, a format string this decoder will not render. A refused event is
// never passed downstream as a name.
bool Decode(uint32_t metadata, const void* data, size_t size, EventKind call, DecodedEvent* out);

const char* EventKindName(EventKind kind);
const char* BlobFormatName(BlobFormat format);

// The breadcrumb journal. Every decoded pass is appended to a fixed ring, in
// the order the runner saw it, so a crash report can name the passes the GPU
// was in when it died - the runner's own side of what the DRED breadcrumb
// context holds. Bounded: a run that labels ten thousand passes a frame
// appends past the ring and loses the oldest, never grows.
void AppendPassBreadcrumb(const char* queue_tag, const std::string& name);
size_t PassBreadcrumbCount();
// The ring as the text block a report carries: one line per entry, oldest
// first, `<queue tag> <name>`. Empty string when nothing was decoded.
std::string FormatPassBreadcrumbs();
void ClearPassBreadcrumbsForTest();

// The stage switches, read once per process the way the DRED switch is:
// "1" turns the stage on, anything else (including no variable at all) leaves
// it off. The `FromEnvironment` forms exist so a test can state every answer.
bool EventsEnabledFromEnvironment(const char* value);
bool EventsEnabled();
bool TimingEnabledFromEnvironment(const char* value);
bool TimingEnabled();

}  // namespace blackwall::gpu::pix3
