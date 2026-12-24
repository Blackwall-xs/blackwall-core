// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/save_journal.h"

#include <cstdio>
#include <limits>
#include <system_error>
#include <utility>

#include "blackwall/runtime/save_roots.h"

#if defined(_WIN32)
#  include <io.h>
#endif

namespace blackwall {

namespace {

char HexDigit(uint64_t value) {
    return value < 10 ? static_cast<char>('0' + value)
                      : static_cast<char>('a' + (value - 10));
}

bool HexNibble(char ch, uint64_t* value) {
    if (ch >= '0' && ch <= '9') {
        *value = static_cast<uint64_t>(ch - '0');
        return true;
    }
    if (ch >= 'a' && ch <= 'f') {
        *value = static_cast<uint64_t>(ch - 'a') + 10;
        return true;
    }
    return false;
}

bool ParseHex16Token(const std::string& token, uint64_t* out) {
    if (token.size() != 16) {
        return false;
    }
    uint64_t value = 0;
    for (char ch : token) {
        uint64_t digit = 0;
        if (!HexNibble(ch, &digit)) {
            return false;
        }
        value = (value << 4) | digit;
    }
    *out = value;
    return true;
}

bool ParseDecimalToken(const std::string& token, uint64_t* out) {
    if (token.empty()) {
        return false;
    }
    uint64_t value = 0;
    for (char ch : token) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

std::string Hex16(uint64_t value) {
    std::string out(16, '0');
    for (size_t i = 0; i < 16; ++i) {
        out[15 - i] = HexDigit(value & 0x0Full);
        value >>= 4;
    }
    return out;
}

std::string EncodeName(const std::string& name) {
    std::string out;
    out.reserve(name.size() * 2);
    for (unsigned char ch : name) {
        out.push_back(HexDigit(ch >> 4));
        out.push_back(HexDigit(ch & 0x0Fu));
    }
    return out;
}

// A name in the journal must be exactly a sanitized container file name: no
// directory separator, no metadata marker and not a dots-only name. A planted
// or corrupted journal therefore cannot escape the container directory or
// shadow the shim's own metadata files.
bool DecodeName(const std::string& token, std::string* out) {
    if (token.empty() || (token.size() % 2) != 0) {
        return false;
    }
    std::string decoded;
    decoded.reserve(token.size() / 2);
    for (size_t i = 0; i < token.size(); i += 2) {
        uint64_t hi = 0;
        uint64_t lo = 0;
        if (!HexNibble(token[i], &hi) || !HexNibble(token[i + 1], &lo)) {
            return false;
        }
        decoded.push_back(static_cast<char>((hi << 4) | lo));
    }
    if (decoded.empty() || SanitizeSaveName(decoded) != decoded ||
        IsSaveMetadataName(decoded) ||
        decoded.find_first_not_of('.') == std::string::npos) {
        return false;
    }
    *out = decoded;
    return true;
}

bool ParseHashToken(const std::string& token, bool* present, uint64_t* hash) {
    if (token == "absent") {
        *present = false;
        *hash = 0;
        return true;
    }
    *present = true;
    return ParseHex16Token(token, hash);
}

std::string FormatHash(bool present, uint64_t hash) {
    return present ? Hex16(hash) : std::string("absent");
}

// Splits `line` after `prefix` into exactly three space-separated tokens.
bool SplitThreeTokens(const std::string& line, const char* prefix, std::string* a,
                      std::string* b, std::string* c) {
    const std::string head(prefix);
    if (line.rfind(head, 0) != 0) {
        return false;
    }
    const std::string rest = line.substr(head.size());
    const size_t first = rest.find(' ');
    if (first == std::string::npos) {
        return false;
    }
    const size_t second = rest.find(' ', first + 1);
    if (second == std::string::npos || rest.find(' ', second + 1) != std::string::npos) {
        return false;
    }
    *a = rest.substr(0, first);
    *b = rest.substr(first + 1, second - first - 1);
    *c = rest.substr(second + 1);
    return !a->empty() && !b->empty() && !c->empty();
}

}  // namespace

uint64_t SaveJournalHashUpdate(uint64_t hash, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
        hash ^= static_cast<uint64_t>(bytes[i]);
        hash *= 1099511628211ull;
    }
    return hash;
}

uint64_t SaveJournalHash(const void* data, size_t size) {
    return SaveJournalHashUpdate(kSaveJournalHashBasis, data, size);
}

std::string FormatSaveJournal(const SaveJournal& journal) {
    std::string out = kSaveJournalHeader;
    out += "\nupdate-id ";
    out += Hex16(journal.update_id);
    out += "\ncount ";
    out += std::to_string(journal.blobs.size());
    out += "\n";
    for (const SaveJournalBlob& blob : journal.blobs) {
        out += "blob ";
        out += EncodeName(blob.name);
        out += ' ';
        out += FormatHash(blob.old_present, blob.old_hash);
        out += ' ';
        out += FormatHash(blob.new_present, blob.new_hash);
        out += '\n';
    }
    out += "end\n";
    return out;
}

SaveJournalParseResult ParseSaveJournalText(const std::string& text, SaveJournal* out) {
    SaveJournal parsed;
    bool header_ok = false;
    bool count_known = false;
    bool saw_end = false;
    bool failed = false;
    uint64_t declared_count = 0;
    size_t blob_lines = 0;

    size_t pos = 0;
    size_t line_index = 0;
    while (pos < text.size() && !failed) {
        const size_t newline = text.find('\n', pos);
        const bool terminated = newline != std::string::npos;
        std::string line = terminated ? text.substr(pos, newline - pos) : text.substr(pos);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        pos = terminated ? newline + 1 : text.size();

        if (line_index == 0) {
            if (line != kSaveJournalHeader) {
                failed = true;
            } else {
                header_ok = true;
            }
            ++line_index;
            continue;
        }
        if (saw_end) {
            failed = true;  // a journal ends at its end line
            break;
        }
        if (!count_known && line_index == 1) {
            if (line.rfind("update-id ", 0) != 0 ||
                !ParseHex16Token(line.substr(10), &parsed.update_id)) {
                failed = true;
            }
            ++line_index;
            continue;
        }
        if (!count_known && line_index == 2) {
            if (line.rfind("count ", 0) != 0 ||
                !ParseDecimalToken(line.substr(6), &declared_count)) {
                failed = true;
            } else {
                count_known = true;
            }
            ++line_index;
            continue;
        }
        if (!terminated) {
            // The final line was cut before its newline: a torn write.
            break;
        }
        if (line == "end") {
            if (blob_lines != declared_count) {
                failed = true;
            } else {
                saw_end = true;
            }
            ++line_index;
            continue;
        }
        std::string name_token;
        std::string old_token;
        std::string new_token;
        SaveJournalBlob blob;
        if (blob_lines >= declared_count ||
            !SplitThreeTokens(line, "blob ", &name_token, &old_token, &new_token) ||
            !DecodeName(name_token, &blob.name) ||
            !ParseHashToken(old_token, &blob.old_present, &blob.old_hash) ||
            !ParseHashToken(new_token, &blob.new_present, &blob.new_hash) ||
            (!blob.old_present && !blob.new_present)) {
            failed = true;
            break;
        }
        parsed.blobs.push_back(std::move(blob));
        ++blob_lines;
        ++line_index;
    }

    const bool unterminated_tail = !text.empty() && text.back() != '\n';
    SaveJournalParseResult result = SaveJournalParseResult::kComplete;
    if (failed) {
        result = SaveJournalParseResult::kMalformed;
    } else if (!header_ok || !count_known || !saw_end || blob_lines != declared_count ||
               unterminated_tail) {
        result = SaveJournalParseResult::kIncomplete;
    }
    if (out != nullptr) {
        *out = std::move(parsed);
    }
    return result;
}

bool WriteSaveJournalFile(const std::filesystem::path& path, const SaveJournal& journal) {
    const std::string text = FormatSaveJournal(journal);
    std::FILE* file = nullptr;
#if defined(_WIN32)
    if (_wfopen_s(&file, path.wstring().c_str(), L"wb") != 0 || !file) {
        return false;
    }
#else
    file = std::fopen(path.string().c_str(), "wb");
    if (!file) {
        return false;
    }
#endif
    bool ok = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    if (std::fflush(file) != 0) {
        ok = false;
    }
#if defined(_WIN32)
    if (ok && _commit(_fileno(file)) != 0) {
        ok = false;
    }
#endif
    if (std::fclose(file) != 0) {
        ok = false;
    }
    return ok;
}

SaveJournalParseResult ReadSaveJournalFile(const std::filesystem::path& path,
                                           SaveJournal* out) {
    if (out != nullptr) {
        *out = SaveJournal{};
    }
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec || !exists) {
        return SaveJournalParseResult::kMalformed;
    }
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || size > kSaveJournalMaxBytes) {
        return SaveJournalParseResult::kMalformed;
    }
    std::FILE* file = nullptr;
#if defined(_WIN32)
    if (_wfopen_s(&file, path.wstring().c_str(), L"rb") != 0) {
        file = nullptr;
    }
#else
    file = std::fopen(path.string().c_str(), "rb");
#endif
    if (!file) {
        return SaveJournalParseResult::kMalformed;
    }
    std::string text;
    text.resize(static_cast<size_t>(size));
    size_t read = 0;
    if (!text.empty()) {
        read = std::fread(&text[0], 1, text.size(), file);
    }
    const bool failed = std::ferror(file) != 0;
    std::fclose(file);
    if (failed || read != text.size()) {
        return SaveJournalParseResult::kMalformed;
    }
    return ParseSaveJournalText(text, out);
}

// ---------------------------------------------------------------------------
// Issue #1151: the Win32 file IO journal (append-only record log).
// ---------------------------------------------------------------------------

namespace {

// A relative path below the save root, `/` separators: no absolute path, no
// empty or dots-only segment, no segment ending in a dot or a space, no drive
// or stream separator and no metadata marker. A planted or corrupted journal therefore cannot name anything
// outside the save root or shadow the shim's own files.
bool ValidSaveIoRelativeName(const std::string& name) {
    if (name.empty() || name.front() == '/' || name.back() == '/') {
        return false;
    }
    size_t at = 0;
    while (at <= name.size()) {
        size_t end = name.find('/', at);
        if (end == std::string::npos) end = name.size();
        const std::string segment = name.substr(at, end - at);
        if (segment.empty() || segment == "." || segment == ".." ||
            segment.back() == '.' || segment.back() == ' ' ||
            segment.find_first_not_of('.') == std::string::npos ||
            segment.find(':') != std::string::npos || segment.find('\\') != std::string::npos ||
            IsSaveMetadataName(segment)) {
            return false;
        }
        if (end >= name.size()) {
            break;
        }
        at = end + 1;
    }
    return true;
}

bool DecodeSaveIoName(const std::string& token, std::string* out) {
    if (token.empty() || (token.size() % 2) != 0) {
        return false;
    }
    std::string decoded;
    decoded.reserve(token.size() / 2);
    for (size_t i = 0; i < token.size(); i += 2) {
        uint64_t hi = 0;
        uint64_t lo = 0;
        if (!HexNibble(token[i], &hi) || !HexNibble(token[i + 1], &lo)) {
            return false;
        }
        decoded.push_back(static_cast<char>((hi << 4) | lo));
    }
    if (!ValidSaveIoRelativeName(decoded)) {
        return false;
    }
    *out = decoded;
    return true;
}

// Splits `line` after `prefix` into exactly `expected` space-separated tokens,
// none empty.
bool SplitIoRecordTokens(const std::string& line, const char* prefix, size_t expected,
                         std::vector<std::string>* tokens) {
    const std::string head(prefix);
    if (line.rfind(head, 0) != 0) {
        return false;
    }
    const std::string rest = line.substr(head.size());
    tokens->clear();
    size_t at = 0;
    while (at <= rest.size()) {
        const size_t space = rest.find(' ', at);
        const std::string token =
            (space == std::string::npos) ? rest.substr(at) : rest.substr(at, space - at);
        if (token.empty()) {
            return false;
        }
        tokens->push_back(token);
        if (space == std::string::npos) {
            break;
        }
        at = space + 1;
    }
    return tokens->size() == expected;
}

}  // namespace

std::string FormatSaveIoJournalRecord(const SaveIoJournalRecord& record) {
    std::string line;
    switch (record.kind) {
        case SaveIoJournalKind::kOpen:
            line = "open ";
            line += EncodeName(record.name);
            line += ' ';
            line += std::to_string(record.access);
            line += ' ';
            line += std::to_string(record.disposition);
            break;
        case SaveIoJournalKind::kWrite:
            line = "write ";
            line += EncodeName(record.name);
            line += ' ';
            line += std::to_string(record.bytes);
            break;
        case SaveIoJournalKind::kClose:
            line = "close ";
            line += EncodeName(record.name);
            break;
    }
    line += '\n';
    return line;
}

bool AppendSaveIoJournalRecords(const std::filesystem::path& path,
                                const std::vector<SaveIoJournalRecord>& records) {
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        return false;
    }
    std::string payload;
    if (!exists) {
        payload = kSaveIoJournalHeader;
        payload += '\n';
    }
    for (const SaveIoJournalRecord& record : records) {
        payload += FormatSaveIoJournalRecord(record);
    }
    std::FILE* file = nullptr;
#if defined(_WIN32)
    if (_wfopen_s(&file, path.wstring().c_str(), L"ab") != 0 || !file) {
        return false;
    }
#else
    file = std::fopen(path.string().c_str(), "ab");
    if (!file) {
        return false;
    }
#endif
    bool ok = payload.empty() ||
              std::fwrite(payload.data(), 1, payload.size(), file) == payload.size();
    if (std::fflush(file) != 0) {
        ok = false;
    }
#if defined(_WIN32)
    if (ok && _commit(_fileno(file)) != 0) {
        ok = false;
    }
#endif
    if (std::fclose(file) != 0) {
        ok = false;
    }
    return ok;
}

bool ReadSaveIoJournalFile(const std::filesystem::path& path,
                           std::vector<SaveIoJournalRecord>* out) {
    if (out != nullptr) {
        out->clear();
    }
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec || !exists) {
        return false;
    }
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || size > kSaveIoJournalMaxBytes) {
        return false;
    }
    std::FILE* file = nullptr;
#if defined(_WIN32)
    if (_wfopen_s(&file, path.wstring().c_str(), L"rb") != 0) {
        file = nullptr;
    }
#else
    file = std::fopen(path.string().c_str(), "rb");
#endif
    if (!file) {
        return false;
    }
    std::string text;
    text.resize(static_cast<size_t>(size));
    size_t read = 0;
    if (!text.empty()) {
        read = std::fread(&text[0], 1, text.size(), file);
    }
    const bool failed = std::ferror(file) != 0;
    std::fclose(file);
    if (failed || read != text.size()) {
        return false;
    }

    std::vector<SaveIoJournalRecord> records;
    size_t pos = 0;
    bool first = true;
    while (pos < text.size()) {
        const size_t newline = text.find('\n', pos);
        if (newline == std::string::npos) {
            break;  // a torn trailing append without its newline is ignored
        }
        std::string line = text.substr(pos, newline - pos);
        pos = newline + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (first) {
            first = false;
            if (line != kSaveIoJournalHeader) {
                return false;
            }
            continue;
        }
        if (line.empty()) {
            continue;
        }
        SaveIoJournalRecord record;
        std::vector<std::string> tokens;
        if (line.rfind("open ", 0) == 0) {
            if (!SplitIoRecordTokens(line, "open ", 3, &tokens) ||
                !DecodeSaveIoName(tokens[0], &record.name)) {
                return false;
            }
            uint64_t access = 0;
            uint64_t disposition = 0;
            if (!ParseDecimalToken(tokens[1], &access) ||
                !ParseDecimalToken(tokens[2], &disposition) ||
                access > std::numeric_limits<uint32_t>::max() ||
                disposition > std::numeric_limits<uint32_t>::max()) {
                return false;
            }
            record.kind = SaveIoJournalKind::kOpen;
            record.access = static_cast<uint32_t>(access);
            record.disposition = static_cast<uint32_t>(disposition);
        } else if (line.rfind("write ", 0) == 0) {
            if (!SplitIoRecordTokens(line, "write ", 2, &tokens) ||
                !DecodeSaveIoName(tokens[0], &record.name) ||
                !ParseDecimalToken(tokens[1], &record.bytes)) {
                return false;
            }
            record.kind = SaveIoJournalKind::kWrite;
        } else if (line.rfind("close ", 0) == 0) {
            if (!SplitIoRecordTokens(line, "close ", 1, &tokens) ||
                !DecodeSaveIoName(tokens[0], &record.name)) {
                return false;
            }
            record.kind = SaveIoJournalKind::kClose;
        } else {
            return false;
        }
        records.push_back(std::move(record));
    }
    if (first) {
        return false;  // an empty file carries no header
    }
    if (out != nullptr) {
        *out = std::move(records);
    }
    return true;
}

}  // namespace blackwall
