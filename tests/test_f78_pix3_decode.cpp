// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Stage F78, issue #224: the PIX3 binary wire-format marker decoder.
//
// What has to hold:
//   * metadata 0 decodes a UTF-16LE payload into UTF-8, cut at its terminator;
//   * metadata 1 decodes an ANSI payload;
//   * metadata 2 decodes a V2 event blob: the header's size, event type,
//     metadata byte and timestamp, the colour word when the metadata asks for
//     one, and the inline string;
//   * a legacy blob (no size field) decodes through the legacy event types,
//     with its unconditional colour word;
//   * a formatted event's conversion arguments render into the name, and a
//     %n conversion is refused outright;
//   * a blob the decoder cannot explain is refused with false, never with an
//     empty name;
//   * a truncated payload decodes what it can and states the truncation;
//   * decoded passes land in the breadcrumb ring in order and the ring stays
//     bounded, which is the runner's own side of the DRED breadcrumb context.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "blackwall/gpu/pix3_events.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                        \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "[f78-pix3-decode] FAILED: %s at %s:%d\n", #cond,         \
                         __FILE__, __LINE__);                                              \
            ++g_failures;                                                                  \
        }                                                                                  \
    } while (0)

void Push16(std::vector<uint8_t>* bytes, uint16_t unit) {
    bytes->push_back(static_cast<uint8_t>(unit & 0xFF));
    bytes->push_back(static_cast<uint8_t>(unit >> 8));
}

void PushWideString(std::vector<uint8_t>* bytes, const wchar_t* text) {
    for (const wchar_t* p = text; *p != L'\0'; ++p) Push16(bytes, static_cast<uint16_t>(*p));
    Push16(bytes, 0);
}

void PushQword(std::vector<uint8_t>* bytes, uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        bytes->push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFF));
    }
}

}  // namespace

int main() {
    using namespace blackwall::gpu::pix3;

    // Metadata 0: a UTF-16LE payload decodes to UTF-8, cut at the terminator.
    {
        std::vector<uint8_t> bytes;
        PushWideString(&bytes, L"ShadowPass");
        DecodedEvent out;
        CHECK(Decode(0, bytes.data(), bytes.size(), EventKind::Begin, &out));
        CHECK(out.format == BlobFormat::UnicodeString);
        CHECK(out.kind == EventKind::Begin);
        CHECK(out.name == "ShadowPass");
        CHECK(!out.truncated);
    }

    // Metadata 0: a payload without its terminator states the truncation.
    {
        std::vector<uint8_t> bytes;
        Push16(&bytes, static_cast<uint16_t>(L'O'));
        Push16(&bytes, static_cast<uint16_t>(L'k'));
        DecodedEvent out;
        CHECK(Decode(0, bytes.data(), bytes.size(), EventKind::Marker, &out));
        CHECK(out.name == "Ok");
        CHECK(out.truncated);
    }

    // Metadata 1: an ANSI payload decodes as-is.
    {
        const char text[] = "ComputeLightTiles";
        DecodedEvent out;
        CHECK(Decode(1, text, sizeof(text) - 1, EventKind::Marker, &out));
        CHECK(out.format == BlobFormat::AnsiString);
        CHECK(out.kind == EventKind::Marker);
        CHECK(out.name == "ComputeLightTiles");
    }

    // Metadata 2: a V2 blob. One qword header, size 2 (header + colour word is
    // not the shape here: the header word itself is inside the size), a begin
    // event with a colour word and a wide inline string. The string rides in
    // 8-byte chunks.
    {
        std::vector<uint8_t> blob;
        // Header: size in qwords (bits 0..6) = 4, type begin (1) at bit 7,
        // metadata byte at bit 12 with the colour nibble 0xF (a full colour
        // word follows), timestamp in the top bits.
        const uint64_t header = (0x0000ABCDull << 20) | (0xF0ull << 12) | (1ull << 7) | 4ull;
        PushQword(&blob, header);
        PushQword(&blob, 0x11223344);  // the colour word
        // The string: 5 wide units ("Pass" plus the terminator) padded to the
        // 8-byte chunk, so the whole event is the 4 qwords the header declared.
        Push16(&blob, static_cast<uint16_t>(L'P'));
        Push16(&blob, static_cast<uint16_t>(L'a'));
        Push16(&blob, static_cast<uint16_t>(L's'));
        Push16(&blob, static_cast<uint16_t>(L's'));
        Push16(&blob, 0);
        Push16(&blob, 0);
        Push16(&blob, 0);
        Push16(&blob, 0);
        DecodedEvent out;
        CHECK(Decode(2, blob.data(), blob.size(), EventKind::Marker, &out));
        CHECK(out.format == BlobFormat::EventBlobV2);
        CHECK(out.kind == EventKind::Begin);
        CHECK(out.name == "Pass");
        CHECK(out.has_color);
        CHECK(out.color == 0x11223344);
        CHECK(out.timestamp == 0xABCD);
        CHECK(!out.truncated);
    }

    // Metadata 2: an ANSI event blob (the metadata byte's ANSI bit) with an
    // indexed colour (nibble 1) in the metadata byte, marker type.
    {
        std::vector<uint8_t> blob;
        const uint64_t header = (1ull << 20) | (0x12ull << 12) | (2ull << 7) | 2ull;
        PushQword(&blob, header);
        const char text[] = "HiZ";
        blob.insert(blob.end(), text, text + 4);  // 3 chars + terminator, 4 bytes
        // The string rides 8-byte chunks: pad to the chunk.
        blob.push_back(0);
        blob.push_back(0);
        blob.push_back(0);
        blob.push_back(0);
        DecodedEvent out;
        CHECK(Decode(2, blob.data(), blob.size(), EventKind::Marker, &out));
        CHECK(out.format == BlobFormat::EventBlobV2);
        CHECK(out.kind == EventKind::Marker);
        CHECK(out.name == "HiZ");
        CHECK(out.has_color);
        CHECK(out.color == 1);  // indexed colour 1, named by the metadata nibble
        CHECK(!out.truncated);
    }

    // Metadata 2: a legacy blob, no size field, the legacy begin-no-args type,
    // its unconditional colour word.
    {
        std::vector<uint8_t> blob;
        const uint64_t header = (2ull << 10) | 0ull;  // legacy begin-no-args type 2, no size
        PushQword(&blob, header);
        PushQword(&blob, 0xFF00FF00);  // colour
        // The legacy string rides a copy-chunk word: chunk 8, no alignment, wide.
        PushQword(&blob, (8ull << 55));
        Push16(&blob, static_cast<uint16_t>(L'L'));
        Push16(&blob, static_cast<uint16_t>(L'1'));
        Push16(&blob, 0);
        Push16(&blob, 0);
        DecodedEvent out;
        CHECK(Decode(2, blob.data(), blob.size(), EventKind::Marker, &out));
        CHECK(out.format == BlobFormat::EventBlobLegacy);
        CHECK(out.kind == EventKind::Begin);
        CHECK(out.name == "L1");
        CHECK(out.has_color);
        CHECK(out.color == 0xFF00FF00);
    }

    // A formatted event: the format string's argument words follow it on the
    // wire, and the render answers what the title asked to see.
    {
        std::vector<uint8_t> blob;
        const uint64_t header = (7ull << 20) | (0x02ull << 12) | (2ull << 7) | 5ull;
        PushQword(&blob, header);
        const char format[] = "Draw %u x %u";
        blob.insert(blob.end(), format, format + sizeof(format));  // with terminator
        while (blob.size() % 8 != 0) blob.push_back(0);            // pad to the chunk
        PushQword(&blob, 4);                                       // first %u
        PushQword(&blob, 16);                                      // second %u
        DecodedEvent out;
        CHECK(Decode(2, blob.data(), blob.size(), EventKind::Marker, &out));
        CHECK(out.name == "Draw 4 x 16");
        CHECK(out.formatted);
    }

    // A %n conversion is refused outright: nothing in a pass name writes.
    {
        std::vector<uint8_t> blob;
        const uint64_t header = (7ull << 20) | (0x02ull << 12) | (2ull << 7) | 2ull;
        PushQword(&blob, header);
        const char format[] = "Evil %n";
        blob.insert(blob.end(), format, format + sizeof(format));
        while (blob.size() % 8 != 0) blob.push_back(0);
        PushQword(&blob, 0);
        DecodedEvent out;
        CHECK(!Decode(2, blob.data(), blob.size(), EventKind::Marker, &out));
        CHECK(out.name.empty());
        CHECK(out.format == BlobFormat::Unknown);
    }

    // A wide-string argument renders from its own chunk on the wire.
    {
        std::vector<uint8_t> blob;
        const uint64_t header = (7ull << 20) | (0x02ull << 12) | (2ull << 7) | 4ull;
        PushQword(&blob, header);
        const char format[] = "View %S";
        blob.insert(blob.end(), format, format + sizeof(format));
        while (blob.size() % 8 != 0) blob.push_back(0);
        // The wide argument: an info word (chunk 8, no alignment), the string,
        // its terminator, padded to the chunk.
        PushQword(&blob, (8ull << 55));
        Push16(&blob, static_cast<uint16_t>(L'W'));
        Push16(&blob, static_cast<uint16_t>(L'a'));
        Push16(&blob, 0);
        Push16(&blob, 0);
        DecodedEvent out;
        CHECK(Decode(2, blob.data(), blob.size(), EventKind::Marker, &out));
        CHECK(out.name == "View Wa");
        CHECK(out.formatted);
    }

    // Refusals: a metadata this decoder does not name, an empty payload, a
    // null buffer, and a V2 blob whose declared size runs past the buffer
    // still decodes (truncated, never a refusal) but an unknown event type is
    // a refusal.
    {
        DecodedEvent out;
        CHECK(!Decode(7, "x", 1, EventKind::Marker, &out));
        CHECK(!Decode(0, nullptr, 10, EventKind::Marker, &out));
        CHECK(!Decode(0, "x", 0, EventKind::Marker, &out));

        std::vector<uint8_t> blob;
        const uint64_t header = (9ull << 20) | (7ull << 7) | 3ull;  // type 9: not named
        PushQword(&blob, header);
        PushQword(&blob, 0);
        PushQword(&blob, 0);
        CHECK(!Decode(2, blob.data(), blob.size(), EventKind::Marker, &out));

        std::vector<uint8_t> cut;
        PushQword(&cut, (2ull << 7) | 3ull);
        cut.push_back(0x55);  // the blob ends inside the next field
        CHECK(Decode(2, cut.data(), cut.size(), EventKind::Marker, &out));
        CHECK(out.truncated);
        CHECK(out.kind == EventKind::Marker);

        // A null out pointer is refused, never a crash.
        CHECK(!Decode(0, "x", 1, EventKind::Marker, nullptr));
    }

    // The breadcrumb ring: decoded passes land in order, the ring stays
    // bounded, and the text block names the queue each pass ran on.
    {
        ClearPassBreadcrumbsForTest();
        CHECK(PassBreadcrumbCount() == 0);
        AppendPassBreadcrumb("direct", "ShadowPass");
        AppendPassBreadcrumb("compute", "LightTiles");
        AppendPassBreadcrumb("copy", "StreamingUpload");
        CHECK(PassBreadcrumbCount() == 3);
        const std::string text = FormatPassBreadcrumbs();
        CHECK(text.find("direct ShadowPass") == 0);
        CHECK(text.find("compute LightTiles") != std::string::npos);
        CHECK(text.find("copy StreamingUpload") != std::string::npos);
        // Bounded: a run that labels far more passes than the ring holds keeps
        // appending without growing, and keeps the newest entries.
        for (int i = 0; i < 200; ++i) AppendPassBreadcrumb("direct", "Churn");
        CHECK(PassBreadcrumbCount() <= 64);
        const std::string churned = FormatPassBreadcrumbs();
        CHECK(churned.find("Churn") != std::string::npos);
        CHECK(churned.find("ShadowPass") == std::string::npos);  // the oldest fell off
        ClearPassBreadcrumbsForTest();
        CHECK(FormatPassBreadcrumbs().empty());
        // An empty name appends nothing.
        AppendPassBreadcrumb("direct", "");
        CHECK(PassBreadcrumbCount() == 0);
    }

    // The stage switches: only "1" turns a stage on, and an absent variable
    // leaves it off.
    {
        CHECK(EventsEnabledFromEnvironment("1"));
        CHECK(!EventsEnabledFromEnvironment("0"));
        CHECK(!EventsEnabledFromEnvironment(""));
        CHECK(!EventsEnabledFromEnvironment(nullptr));
        CHECK(!EventsEnabledFromEnvironment("on"));
        CHECK(TimingEnabledFromEnvironment("1"));
        CHECK(!TimingEnabledFromEnvironment("0"));
        CHECK(!TimingEnabledFromEnvironment(nullptr));
    }

    // The names a report carries.
    {
        CHECK(std::string(EventKindName(EventKind::Begin)) == "begin");
        CHECK(std::string(EventKindName(EventKind::End)) == "end");
        CHECK(std::string(EventKindName(EventKind::Marker)) == "marker");
        CHECK(std::string(BlobFormatName(BlobFormat::EventBlobV2)) == "event-blob-v2");
        CHECK(std::string(BlobFormatName(BlobFormat::EventBlobLegacy)) == "event-blob-legacy");
        CHECK(std::string(BlobFormatName(BlobFormat::UnicodeString)) == "unicode-string");
        CHECK(std::string(BlobFormatName(BlobFormat::AnsiString)) == "ansi-string");
        CHECK(std::string(BlobFormatName(BlobFormat::Unknown)) == "unknown");
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "[f78-pix3-decode] %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[f78-pix3-decode] all checks passed\n");
    return 0;
}
