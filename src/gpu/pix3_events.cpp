// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/pix3_events.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace blackwall::gpu::pix3 {
namespace {

// ---------------------------------------------------------------------------
// Wire constants, this runner's names for the fields the PIX3 event encoding
// defines. Every blob is a sequence of 64-bit words; the strings inside it are
// cut at their terminator and padded back up to their copy-chunk size.
// ---------------------------------------------------------------------------

// V2 event header: size in qwords (bits 0..6), event type (bits 7..11), the
// event's metadata byte (bits 12..19) and its timestamp (bits 20..63). A
// legacy event header states no size, which is what tells the two apart.
constexpr uint64_t kHeaderSizeMask = 0x7F;
constexpr uint64_t kHeaderTypeShift = 7;
constexpr uint64_t kHeaderTypeMask = 0x1F;
constexpr uint64_t kHeaderMetaShift = 12;
constexpr uint64_t kHeaderMetaMask = 0xFF;
constexpr uint64_t kHeaderTimestampShift = 20;

constexpr uint64_t kLegacyTypeShift = 10;
constexpr uint64_t kLegacyTypeMask = 0x3FF;

// Metadata byte: bit 0 names a context event, bit 1 says the event's own
// string is ANSI, and the top nibble either carries an indexed colour (1..7)
// or, all four bits set, says a full colour word follows the header.
constexpr uint32_t kMetaOnContext = 0x1;
constexpr uint32_t kMetaStringIsAnsi = 0x2;
constexpr uint32_t kMetaHasColor = 0xF0;

// String copy chunk: alignment (bits 60..63), chunk size in bytes (bits
// 55..59, 8 or 16), the ANSI flag (bit 54) and the shortcut flag (bit 53,
// written and ignored) over the string bytes themselves.
constexpr uint64_t kStringAlignShift = 60;
constexpr uint64_t kStringChunkShift = 55;
constexpr uint64_t kStringChunkMask = 0x1F;
constexpr uint64_t kStringAnsiShift = 54;

// The legacy event types the console's PIX runtime writes for the calls the
// runner sees. The console forms always carry the colour word after the
// header, context or not.
constexpr uint32_t kLegacyBeginVarArgs = 0x001;
constexpr uint32_t kLegacyBeginNoArgs = 0x002;
constexpr uint32_t kLegacyMarkerVarArgs = 0x007;
constexpr uint32_t kLegacyMarkerNoArgs = 0x008;
constexpr uint32_t kLegacyBeginVarArgsContext = 0x011;
constexpr uint32_t kLegacyBeginNoArgsContext = 0x012;
constexpr uint32_t kLegacyMarkerVarArgsContext = 0x017;
constexpr uint32_t kLegacyMarkerNoArgsContext = 0x018;

constexpr size_t kMaxStringBytes = 512;
constexpr size_t kMaxRenderedBytes = 1024;
constexpr size_t kMaxFormatArguments = 32;

// The qword reader. A blob that ends inside a field is a truncated event: the
// reader answers zero instead of running past the buffer, and the caller
// marks the event truncated.
class QwordReader {
public:
    QwordReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

    bool AtEnd() const { return offset_ >= size_; }
    const uint8_t* data() const { return data_; }
    size_t Remaining() const { return size_ - offset_; }
    size_t offset() const { return offset_; }
    void Seek(size_t offset) {
        offset_ = offset > size_ ? size_ : offset;
        if (wanted_offset_ > offset_) truncated_ = true;
    }
    bool truncated() const { return truncated_; }

    uint64_t Read() {
        wanted_offset_ = offset_ + sizeof(uint64_t);
        if (Remaining() < sizeof(uint64_t)) {
            truncated_ = true;
            offset_ = size_;
            return 0;
        }
        uint64_t value = 0;
        std::memcpy(&value, data_ + offset_, sizeof(value));
        offset_ += sizeof(value);
        return value;
    }

private:
    const uint8_t* data_;
    size_t size_;
    size_t offset_ = 0;
    size_t wanted_offset_ = 0;
    bool truncated_ = false;
};

// UTF-16LE to UTF-8, for the wide strings the wire format carries. A broken
// surrogate pair decodes as U+FFFD rather than stopping the decode.
void AppendUtf16AsUtf8(std::string* out, const uint8_t* data, size_t bytes) {
    size_t i = 0;
    bool have_high = false;
    uint32_t high = 0;
    while (i + 1 < bytes) {
        const uint32_t unit = static_cast<uint32_t>(data[i]) |
                              (static_cast<uint32_t>(data[i + 1]) << 8);
        i += 2;
        if (unit == 0) break;  // the terminator ends the string
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            high = unit - 0xD800;
            have_high = true;
            continue;
        }
        uint32_t code = unit;
        if (unit >= 0xDC00 && unit <= 0xDFFF && have_high) {
            code = 0x10000 + (high << 10) + (unit - 0xDC00);
        } else if (have_high) {
            code = 0xFFFD;
        }
        have_high = false;
        if (code < 0x80) {
            out->push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            out->push_back(static_cast<char>(0xC0 | (code >> 6)));
            out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else if (code < 0x10000) {
            out->push_back(static_cast<char>(0xE0 | (code >> 12)));
            out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
            out->push_back(static_cast<char>(0xF0 | (code >> 18)));
            out->push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
    }
    if (have_high) out->push_back(static_cast<char>(0xEF));
}

// One decoded string, as the UTF-8 form the runner reads and the bytes the
// string occupied on the wire (chunk word included), so a caller that walks a
// blob can step past it.
struct DecodedString {
    std::string utf8;
    size_t padded_bytes = 0;
    bool truncated = false;
};

// Reads one string. With `skip_info_word` (a V2 event's inline string) the
// bytes begin at once and the chunk is 8; otherwise a copy-chunk word states
// the alignment, the chunk size and the ANSI flag first. A null argument (the
// zero info word) is an empty string, not a refusal.
bool ReadString(QwordReader* reader, bool ansi, size_t chunk_size, size_t alignment,
                bool skip_info_word, DecodedString* out) {
    const size_t before_string = reader->offset();
    if (!skip_info_word) {
        const uint64_t info = reader->Read();
        if (info == 0) {
            out->padded_bytes = sizeof(uint64_t);
            return true;
        }
        const uint64_t align = (info >> kStringAlignShift) & 0xF;
        const uint64_t chunk = (info >> kStringChunkShift) & kStringChunkMask;
        const bool chunk_ansi = ((info >> kStringAnsiShift) & 1) != 0;
        if ((chunk != 8 && chunk != 16) || align >= chunk) return false;
        chunk_size = static_cast<size_t>(chunk);
        alignment = static_cast<size_t>(align);
        ansi = chunk_ansi;
    }
    if (alignment != 0) {
        if (reader->Remaining() < alignment) {
            out->truncated = true;
            reader->Seek(reader->offset() + reader->Remaining());
            return true;
        }
        reader->Seek(reader->offset() + alignment);
    }
    const size_t elem = ansi ? 1 : 2;
    size_t chars = 0;
    bool terminated = false;
    while (reader->Remaining() >= elem) {
        uint16_t unit = 0;
        if (ansi) {
            unit = reader->data()[reader->offset()];
        } else {
            std::memcpy(&unit, reader->data() + reader->offset(), sizeof(unit));
        }
        reader->Seek(reader->offset() + elem);
        if (unit == 0) {
            terminated = true;
            break;
        }
        ++chars;
    }
    if (!terminated) out->truncated = true;
    size_t used = chars * elem + (terminated ? elem : 0);
    if (used % chunk_size != 0) used += chunk_size - (used % chunk_size);

    const size_t data_start = before_string + (skip_info_word ? 0 : sizeof(uint64_t)) + alignment;
    const size_t string_bytes = chars * elem;
    std::string decoded;
    if (ansi) {
        decoded.assign(reinterpret_cast<const char*>(reader->data()) + data_start, string_bytes);
    } else {
        AppendUtf16AsUtf8(&decoded, reader->data() + data_start, string_bytes);
    }
    out->utf8 = std::move(decoded);
    reader->Seek(data_start + used);
    out->padded_bytes = reader->offset() - before_string;
    return true;
}

bool HasConversionSpecifier(const std::string& format) {
    for (size_t i = 0; i < format.size(); ++i) {
        if (format[i] == '%') {
            if (i + 1 < format.size() && format[i + 1] == '%') {
                ++i;
                continue;
            }
            return true;
        }
    }
    return false;
}

// The end of the specifier that starts at `start` (at '%'), one past its
// conversion character, or `start` when the '%' is literal text (a trailing
// '%' or one no conversion follows). Walking to the conversion character is
// what keeps a separating space - 'Draw %u x %u' - from being read as part of
// the specifier ahead of it.
size_t SpecifierEnd(const std::string& format, size_t start) {
    size_t i = start + 1;
    if (i < format.size() && format[i] == '%') return i + 1;  // an escaped '%'
    while (i < format.size() && std::strchr("-+ 0#", format[i]) != nullptr) ++i;
    if (i < format.size() && format[i] == '*') {
        ++i;
    } else {
        while (i < format.size() && format[i] >= '0' && format[i] <= '9') ++i;
    }
    if (i < format.size() && format[i] == '.') {
        ++i;
        if (i < format.size() && format[i] == '*') {
            ++i;
        } else {
            while (i < format.size() && format[i] >= '0' && format[i] <= '9') ++i;
        }
    }
    while (i < format.size()) {
        const char c = format[i];
        if (c == 'h' || c == 'w' || c == 'I' || c == 'l') {
            ++i;
            continue;
        }
        break;
    }
    if (i >= format.size()) return start;  // a trailing '%' renders as text
    if (std::strchr("diuxXopcsSfegan", format[i]) == nullptr) return start;
    return i + 1;
}

// ---------------------------------------------------------------------------
// Formatted events. The format string is walked once to pair every conversion
// with the argument word the wire carries after the string; string conversions
// materialise their chunk into a bounded arena, and the render is this
// runner's own bounded printf over the conversions a pass name actually uses.
// A %n conversion is refused outright: nothing in a pass name writes memory.
// ---------------------------------------------------------------------------

enum class SpecClass {
    NonString,
    StringNarrow,
    StringWide,
    StringWithSize,
    Refused,
};

SpecClass ClassifyConversion(const std::string& specifier, bool* star) {
    *star = false;
    size_t i = 1;  // past '%'
    while (i < specifier.size() && std::strchr("-+ 0#", specifier[i]) != nullptr) ++i;
    if (i < specifier.size() && specifier[i] == '*') {
        *star = true;
        ++i;
    } else {
        while (i < specifier.size() && specifier[i] >= '0' && specifier[i] <= '9') ++i;
    }
    if (i < specifier.size() && specifier[i] == '.') {
        ++i;
        if (i < specifier.size() && specifier[i] == '*') {
            *star = true;
            ++i;
        } else {
            while (i < specifier.size() && specifier[i] >= '0' && specifier[i] <= '9') ++i;
        }
    }
    bool long_modifier = false;
    while (i < specifier.size()) {
        const char c = specifier[i];
        if (c == 'h' || c == 'w' || c == 'I') {
            ++i;
            continue;
        }
        if (c == 'l') {
            long_modifier = true;
            ++i;
            continue;
        }
        break;
    }
    if (i >= specifier.size()) return SpecClass::NonString;  // a trailing '%' renders as text
    const char conversion = specifier[i];
    if (conversion == 'n') return SpecClass::Refused;
    if (conversion == 's') return long_modifier ? SpecClass::StringWide : SpecClass::StringNarrow;
    if (conversion == 'S') return SpecClass::StringWide;
    if ((specifier.find('*') != std::string::npos) &&
        (conversion == 'd' || conversion == 'i' || conversion == 'u' || conversion == 'x' ||
         conversion == 'X' || conversion == 'o' || conversion == 'f' || conversion == 'e' ||
         conversion == 'g' || conversion == 'c')) {
        return SpecClass::StringWithSize;  // a star width or precision on a value
    }
    return SpecClass::NonString;
}

struct FormatArena {
    std::string narrow;
    std::string wide;  // UTF-16LE bytes

    const char* StoreNarrow(const std::string& text) {
        if (narrow.size() + text.size() + 1 > 8 * kMaxStringBytes) return "(argument lost)";
        const size_t at = narrow.size();
        narrow.append(text);
        narrow.push_back('\0');
        return narrow.data() + at;
    }
    const wchar_t* StoreWide(const std::string& utf8) {
        // Back through UTF-16LE so a wide %S argument reads what was sent.
        std::string bytes;
        bytes.reserve(utf8.size() * 2);
        for (size_t i = 0; i < utf8.size();) {
            const unsigned char c = static_cast<unsigned char>(utf8[i]);
            uint32_t code = 0xFFFD;
            size_t advance = 1;
            if (c < 0x80) {
                code = c;
            } else if ((c & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
                code = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
                advance = 2;
            } else if ((c & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
                code = ((c & 0x0Fu) << 12) |
                       ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6) |
                       (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
                advance = 3;
            } else if ((c & 0xF8) == 0xF0 && i + 3 < utf8.size()) {
                code = ((c & 0x07u) << 18) |
                       ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 12) |
                       ((static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu) << 6) |
                       (static_cast<unsigned char>(utf8[i + 3]) & 0x3Fu);
                advance = 4;
            }
            i += advance;
            const auto emit = [&bytes](uint32_t unit) {
                bytes.push_back(static_cast<char>(unit & 0xFF));
                bytes.push_back(static_cast<char>((unit >> 8) & 0xFF));
            };
            if (code >= 0x10000) {
                const uint32_t v = code - 0x10000;
                emit(0xD800 + (v >> 10));
                emit(0xDC00 + (v & 0x3FF));
            } else {
                emit(code);
            }
        }
        if (wide.size() + bytes.size() + 2 > 8 * kMaxStringBytes) return L"(argument lost)";
        const size_t at = wide.size();
        wide.append(bytes);
        wide.resize(wide.size() + 2);  // the L'\0'
        return reinterpret_cast<const wchar_t*>(wide.data() + at);
    }
};

struct CollectedArgument {
    enum class Type { Unsigned, Double, Narrow, Wide } type = Type::Unsigned;
    uint64_t unsigned_value = 0;
    double double_value = 0.0;
    const char* narrow_value = nullptr;
    const wchar_t* wide_value = nullptr;
};

// Walks the format string, pairing each conversion with the argument word the
// wire carries after the string, and leaves the reader past the arguments.
bool CollectFormatArguments(QwordReader* reader, const std::string& format_utf8,
                            FormatArena* arena, std::vector<CollectedArgument>* arguments,
                            bool* truncated) {
    size_t i = 0;
    while (i < format_utf8.size()) {
        if (format_utf8[i] != '%') {
            ++i;
            continue;
        }
        const size_t end = SpecifierEnd(format_utf8, i);
        if (end == i) {
            ++i;  // a literal '%'
            continue;
        }
        const std::string spec = format_utf8.substr(i, end - i);
        i = end;
        if (spec == "%%") continue;
        bool star = false;
        const SpecClass klass = ClassifyConversion(spec, &star);
        if (klass == SpecClass::Refused) return false;
        if (star) {
            // The star's width or precision is the argument ahead of the value.
            CollectedArgument width;
            width.unsigned_value = reader->Read();
            arguments->push_back(width);
            if (reader->truncated()) *truncated = true;
        }
        if (klass == SpecClass::StringNarrow || klass == SpecClass::StringWide) {
            DecodedString string_arg;
            if (!ReadString(reader, klass == SpecClass::StringNarrow, 8, 0, false, &string_arg)) {
                return false;
            }
            CollectedArgument slot;
            if (klass == SpecClass::StringWide) {
                slot.type = CollectedArgument::Type::Wide;
                slot.wide_value = arena->StoreWide(string_arg.utf8);
            } else {
                slot.type = CollectedArgument::Type::Narrow;
                slot.narrow_value = arena->StoreNarrow(string_arg.utf8);
            }
            arguments->push_back(slot);
        } else {
            const char conversion = spec.back();
            CollectedArgument slot;
            if (conversion == 'f' || conversion == 'e' || conversion == 'g' ||
                conversion == 'a') {
                // A float argument was stored as its double form on the wire.
                const uint64_t raw = reader->Read();
                std::memcpy(&slot.double_value, &raw, sizeof(double));
                slot.type = CollectedArgument::Type::Double;
            } else {
                slot.unsigned_value = reader->Read();
                slot.type = CollectedArgument::Type::Unsigned;
            }
            arguments->push_back(slot);
            if (reader->truncated()) *truncated = true;
        }
        i = end;
    }
    return true;
}

void AppendUnsigned(std::string* out, const std::string& flags, uint64_t value, char conversion) {
    char buffer[64] = {};
    std::string spec = "%";
    spec += flags;
    spec += 'l';
    spec += 'l';
    spec += conversion;
    if (conversion == 'd' || conversion == 'i') {
        std::snprintf(buffer, sizeof(buffer), spec.c_str(),
                      static_cast<long long>(static_cast<int64_t>(value)));
    } else if (conversion == 'c') {
        const char c = static_cast<char>(value & 0xFF);
        out->push_back(c);
        return;
    } else {
        std::snprintf(buffer, sizeof(buffer), spec.c_str(),
                      static_cast<unsigned long long>(value));
    }
    out->append(buffer);
}

void AppendFloat(std::string* out, const std::string& flags, double value, char conversion) {
    char buffer[64] = {};
    std::string spec = "%";
    spec += flags;
    spec += conversion;
    std::snprintf(buffer, sizeof(buffer), spec.c_str(), value);
    out->append(buffer);
}

void AppendPointer(std::string* out, uint64_t value) {
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%llX", static_cast<unsigned long long>(value));
    out->append(buffer);
}

void AppendString(std::string* out, const std::string& flags, bool wide, const char* narrow,
                  const wchar_t* as_wide) {
    std::string text;
    if (wide) {
        size_t units = 0;
        while (as_wide != nullptr && units <= kMaxStringBytes && as_wide[units] != L'\0') ++units;
        AppendUtf16AsUtf8(&text, reinterpret_cast<const uint8_t*>(as_wide), units * 2);
    } else {
        text = narrow != nullptr ? narrow : "(null)";
    }
    // Width and precision, the parts of the specifier a pass name plausibly
    // uses: precision cuts, width pads, '-' left-aligns.
    size_t precision = std::string::npos;
    size_t width = 0;
    bool left = false;
    for (const char c : flags) {
        if (c == '-') left = true;
    }
    {
        std::string digits;
        for (const char c : flags) {
            if (c >= '0' && c <= '9') digits.push_back(c);
            if (c == '.') digits.clear();
        }
        if (!digits.empty()) width = static_cast<size_t>(std::strtoul(digits.c_str(), nullptr, 10));
    }
    {
        const size_t dot = flags.find('.');
        if (dot != std::string::npos) {
            std::string digits;
            for (size_t i = dot + 1; i < flags.size() && flags[i] >= '0' && flags[i] <= '9'; ++i) {
                digits.push_back(flags[i]);
            }
            if (!digits.empty()) {
                precision = static_cast<size_t>(std::strtoul(digits.c_str(), nullptr, 10));
            }
        }
    }
    if (precision != std::string::npos && text.size() > precision) text.resize(precision);
    if (text.size() < width) {
        const std::string padding(width - text.size(), ' ');
        out->append(left ? text + padding : padding + text);
    } else {
        out->append(text);
    }
}

// Renders the format with the collected arguments. The flags between '%' and
// the conversion are carried through so the render answers what the title
// asked to see.
std::string RenderFormatted(const std::string& format_utf8,
                            const std::vector<CollectedArgument>& arguments, bool* ok) {
    std::string out;
    size_t next_argument = 0;
    const auto take = [&arguments, &next_argument, ok]() -> const CollectedArgument& {
        if (next_argument >= arguments.size()) {
            *ok = false;
            static const CollectedArgument zero{};
            return zero;
        }
        return arguments[next_argument++];
    };
    size_t i = 0;
    while (i < format_utf8.size()) {
        if (format_utf8[i] != '%') {
            out.push_back(format_utf8[i]);
            ++i;
            continue;
        }
        const size_t end = SpecifierEnd(format_utf8, i);
        if (end == i) {
            out.push_back('%');  // a literal '%'
            ++i;
            continue;
        }
        const std::string spec = format_utf8.substr(i, end - i);
        i = end;
        if (spec == "%%") {
            out.push_back('%');
            continue;
        }
        std::string flags;
        bool star = false;
        const SpecClass klass = ClassifyConversion(spec, &star);
        if (klass == SpecClass::Refused) {
            *ok = false;
            return out;
        }
        for (size_t f = 1; f + 1 < spec.size(); ++f) {
            const char c = spec[f];
            if (std::strchr("-+ 0#", c) != nullptr || (c >= '0' && c <= '9') || c == '.') {
                flags.push_back(c);
            }
        }
        const char conversion = spec.back();
        if (star) {
            (void)take();  // the width or precision star's own argument
        }
        switch (klass) {
            case SpecClass::StringNarrow:
            case SpecClass::StringWide: {
                const CollectedArgument& slot = take();
                AppendString(&out, flags, klass == SpecClass::StringWide,
                             slot.narrow_value != nullptr ? slot.narrow_value : "(missing)",
                             slot.wide_value);
                break;
            }
            case SpecClass::StringWithSize:
            case SpecClass::NonString: {
                const CollectedArgument& slot = take();
                if (slot.type == CollectedArgument::Type::Double) {
                    AppendFloat(&out, flags, slot.double_value, conversion);
                } else if (conversion == 'p') {
                    AppendPointer(&out, slot.unsigned_value);
                } else {
                    AppendUnsigned(&out, flags, slot.unsigned_value, conversion);
                }
                break;
            }
            case SpecClass::Refused:
                break;  // handled above
        }
    }
    return out;
}

}  // namespace

bool Decode(uint32_t metadata, const void* data, size_t size, EventKind call, DecodedEvent* out) {
    if (out == nullptr) return false;
    *out = DecodedEvent{};
    if (data == nullptr || size == 0) return false;
    const uint8_t* bytes = static_cast<const uint8_t*>(data);

    if (metadata == 0 || metadata == 1) {
        DecodedEvent result;
        result.format = metadata == 0 ? BlobFormat::UnicodeString : BlobFormat::AnsiString;
        result.kind = call;
        if (metadata == 0) {
            AppendUtf16AsUtf8(&result.name, bytes, size);
            if (size % 2 != 0) result.truncated = true;
            bool terminated = false;
            for (size_t i = 0; i + 1 < size; i += 2) {
                uint16_t unit = 0;
                std::memcpy(&unit, bytes + i, sizeof(unit));
                if (unit == 0) {
                    terminated = true;
                    break;
                }
            }
            if (!terminated) {
                // No terminator: the payload ran out before the string ended.
                result.truncated = true;
            }
            const size_t cut = result.name.find('\0');
            if (cut != std::string::npos) result.name.resize(cut);
        } else {
            const size_t len = strnlen(reinterpret_cast<const char*>(bytes), size);
            if (len == size) result.truncated = true;
            result.name.assign(reinterpret_cast<const char*>(bytes), len);
        }
        if (result.name.size() > kMaxStringBytes) result.name.resize(kMaxStringBytes);
        *out = std::move(result);
        return true;
    }
    if (metadata != 2) {
        // A metadata this runner does not name is refused, never guessed at.
        return false;
    }

    // The blob decodes into a local and lands in *out on success only, so a
    // refused event leaves *out at the zeroed event the contract promises.
    DecodedEvent result;
    QwordReader reader(bytes, size);
    const uint64_t header = reader.Read();
    const uint64_t size_field = (header >> 0) & kHeaderSizeMask;

    bool ansi = false;
    bool formatted = false;
    uint32_t meta_byte = 0;
    size_t event_end = size;  // the byte the event's own arguments stop at

    if (size_field != 0) {
        const uint64_t type = (header >> kHeaderTypeShift) & kHeaderTypeMask;
        if (type > 2) return false;
        result.format = BlobFormat::EventBlobV2;
        result.kind = type == 1 ? EventKind::Begin : (type == 2 ? EventKind::Marker : EventKind::End);
        meta_byte = static_cast<uint32_t>((header >> kHeaderMetaShift) & kHeaderMetaMask);
        result.timestamp = header >> kHeaderTimestampShift;
        ansi = (meta_byte & kMetaStringIsAnsi) != 0;
        const size_t declared_bytes = static_cast<size_t>(size_field) * sizeof(uint64_t);
        event_end = declared_bytes < size ? declared_bytes : size;
        if (declared_bytes > size) result.truncated = true;
    } else {
        const uint64_t type = (header >> kLegacyTypeShift) & kLegacyTypeMask;
        switch (type) {
            case kLegacyBeginVarArgs:
            case kLegacyBeginVarArgsContext:
                result.kind = EventKind::Begin;
                formatted = true;
                break;
            case kLegacyBeginNoArgs:
            case kLegacyBeginNoArgsContext:
                result.kind = EventKind::Begin;
                break;
            case kLegacyMarkerVarArgs:
            case kLegacyMarkerVarArgsContext:
                result.kind = EventKind::Marker;
                formatted = true;
                break;
            case kLegacyMarkerNoArgs:
            case kLegacyMarkerNoArgsContext:
                result.kind = EventKind::Marker;
                break;
            default:
                return false;  // not an event this decoder can name
        }
        result.format = BlobFormat::EventBlobLegacy;
        result.timestamp = header >> kHeaderTimestampShift;
        // The colour word is unconditional in the legacy form.
        result.color = static_cast<uint32_t>(reader.Read());
        result.has_color = true;
    }

    if ((meta_byte & kMetaHasColor) == kMetaHasColor) {
        result.color = static_cast<uint32_t>(reader.Read());
        result.has_color = true;
    } else if ((meta_byte & kMetaHasColor) != 0 && size_field != 0) {
        // An indexed colour: three bits of the metadata byte name it.
        result.color = (meta_byte >> 4) & 0x7;
        result.has_color = true;
    }
    if ((meta_byte & kMetaOnContext) != 0 && size_field != 0) {
        // A V2 context event carries the context word after the colour.
        (void)reader.Read();
    }

    DecodedString string_part;
    if (size_field != 0) {
        if (!ReadString(&reader, ansi, 8, 0, true, &string_part)) return false;
    } else {
        if (!ReadString(&reader, false, 8, 0, false, &string_part)) return false;
    }
    result.name = std::move(string_part.utf8);
    if (string_part.truncated) result.truncated = true;

    // The arguments a formatted event carries after its string: a legacy
    // VarArgs event runs to the end of the blob, a V2 event to the length its
    // own header declared.
    const bool has_arguments =
        size_field != 0 ? (reader.offset() < event_end || HasConversionSpecifier(result.name))
                        : formatted;
    if (has_arguments && HasConversionSpecifier(result.name)) {
        FormatArena arena;
        std::vector<CollectedArgument> arguments;
        if (!CollectFormatArguments(&reader, result.name, &arena, &arguments, &result.truncated)) {
            return false;
        }
        bool rendered = true;
        std::string rendered_text = RenderFormatted(result.name, arguments, &rendered);
        if (!rendered) return false;
        result.name = std::move(rendered_text);
        result.formatted = true;
    }
    if (result.name.size() > kMaxStringBytes) result.name.resize(kMaxStringBytes);
    *out = std::move(result);
    return true;
}

const char* EventKindName(EventKind kind) {
    switch (kind) {
        case EventKind::Begin: return "begin";
        case EventKind::End: return "end";
        case EventKind::Marker: return "marker";
    }
    return "unknown";
}

const char* BlobFormatName(BlobFormat format) {
    switch (format) {
        case BlobFormat::Unknown: return "unknown";
        case BlobFormat::UnicodeString: return "unicode-string";
        case BlobFormat::AnsiString: return "ansi-string";
        case BlobFormat::EventBlobV2: return "event-blob-v2";
        case BlobFormat::EventBlobLegacy: return "event-blob-legacy";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// The breadcrumb journal: a fixed ring of the pass names the runner decoded,
// oldest first, so a crash report names the passes the GPU was in when it
// died. Bounded by design.
// ---------------------------------------------------------------------------

namespace {

constexpr size_t kBreadcrumbRingSize = 64;

struct Breadcrumb {
    std::string queue_tag;
    std::string name;
};

std::mutex g_breadcrumb_mutex;
std::array<Breadcrumb, kBreadcrumbRingSize> g_breadcrumb_ring;
size_t g_breadcrumb_next = 0;
size_t g_breadcrumb_total = 0;

}  // namespace

void AppendPassBreadcrumb(const char* queue_tag, const std::string& name) {
    if (name.empty()) return;
    std::lock_guard<std::mutex> lock(g_breadcrumb_mutex);
    g_breadcrumb_ring[g_breadcrumb_next] = Breadcrumb{
        queue_tag != nullptr ? queue_tag : "", name};
    g_breadcrumb_next = (g_breadcrumb_next + 1) % kBreadcrumbRingSize;
    ++g_breadcrumb_total;
}

size_t PassBreadcrumbCount() {
    std::lock_guard<std::mutex> lock(g_breadcrumb_mutex);
    return g_breadcrumb_total < kBreadcrumbRingSize ? g_breadcrumb_total : kBreadcrumbRingSize;
}

std::string FormatPassBreadcrumbs() {
    std::lock_guard<std::mutex> lock(g_breadcrumb_mutex);
    if (g_breadcrumb_total == 0) return {};
    std::string out;
    const size_t count =
        g_breadcrumb_total < kBreadcrumbRingSize ? g_breadcrumb_total : kBreadcrumbRingSize;
    const size_t first =
        g_breadcrumb_total <= kBreadcrumbRingSize
            ? 0
            : g_breadcrumb_next;  // the oldest entry overwrote at `next`
    for (size_t i = 0; i < count; ++i) {
        const Breadcrumb& entry = g_breadcrumb_ring[(first + i) % kBreadcrumbRingSize];
        out += entry.queue_tag;
        out += " ";
        out += entry.name;
        if (i + 1 < count) out += "\n";
    }
    return out;
}

void ClearPassBreadcrumbsForTest() {
    std::lock_guard<std::mutex> lock(g_breadcrumb_mutex);
    g_breadcrumb_ring.fill(Breadcrumb{});
    g_breadcrumb_next = 0;
    g_breadcrumb_total = 0;
}

// ---------------------------------------------------------------------------
// The stage switches, read once per process the way the DRED switch is.
// ---------------------------------------------------------------------------

namespace {

bool SwitchFromEnvironment(const char* value) {
    return value != nullptr && std::strcmp(value, "1") == 0;
}

}  // namespace

bool EventsEnabledFromEnvironment(const char* value) { return SwitchFromEnvironment(value); }
bool EventsEnabled() {
    // Read once per process, the way the DRED switch is: a marker call must
    // not pay an environment scan per pass name.
    static const bool enabled = SwitchFromEnvironment(std::getenv("BLACKWALL_PIX3_EVENTS"));
    return enabled;
}
bool TimingEnabledFromEnvironment(const char* value) { return SwitchFromEnvironment(value); }
bool TimingEnabled() {
    static const bool enabled = SwitchFromEnvironment(std::getenv("BLACKWALL_PIX3_TIMING"));
    return enabled;
}

}  // namespace blackwall::gpu::pix3
