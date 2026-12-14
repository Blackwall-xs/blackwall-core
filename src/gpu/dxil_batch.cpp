// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include "blackwall/gpu/dxil_batch.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <system_error>

namespace blackwall::dxil {

namespace {

// ASCII-only lower-casing, so the match below is case-insensitive without a
// locale or a copy of the text for the allocation's sake.
std::string Lowered(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return out;
}

bool Holds(const std::string& lowered, const char* needle) {
    return lowered.find(needle) != std::string::npos;
}

// The first line of a validator message, trimmed: the report keeps the class
// and the opening sentence, and the example's own .txt keeps the whole text.
std::string FirstLineOf(const std::string& text) {
    std::string line = text.substr(0, text.find('\n'));
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
        line.pop_back();
    }
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.erase(line.begin());
    }
    static constexpr size_t kMaxLine = 120;
    if (line.size() > kMaxLine) {
        line.resize(kMaxLine);
        line += "...";
    }
    return line;
}

// A name that is safe as a file name: the dump's own names are already plain,
// and a caller's name that is not becomes one rather than escaping the
// directory it was written under.
std::string FileSafeName(const std::string& name) {
    std::string out;
    out.reserve(std::min<size_t>(name.size(), 96u));
    for (const char c : name) {
        if (out.size() >= 96u) break;
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        out.push_back(plain ? c : '_');
    }
    if (out.empty()) out = "module";
    return out;
}

// The container's own little-endian word at `at`. The caller has already
// proved that `at + 4` is inside the buffer.
uint32_t ReadU32(const std::vector<uint8_t>& bytes, size_t at) {
    return static_cast<uint32_t>(bytes[at]) | (static_cast<uint32_t>(bytes[at + 1]) << 8) |
           (static_cast<uint32_t>(bytes[at + 2]) << 16) |
           (static_cast<uint32_t>(bytes[at + 3]) << 24);
}

// The DXBC header: the FourCC, the 16-byte digest, the version, the total size
// and the part count, then one 4-byte offset per part.
constexpr size_t kDxbcHeaderBytes = 32u;

std::string Truncated(const std::string& why) { return "Truncated container: " + why; }

void RebuildSummary(DxilBatchReport* report);

// Files one module into its class's bucket and keeps the example.  The class's
// count is incremented whether or not the example was kept, so a capped class
// still states how big it is.
void FileModule(DxilBatchReport* report, const DxilBatchModule& module,
                DxilRefusalClass klass, const std::string& error,
                const DxilBatchOptions& options) {
    report->total += 1u;
    switch (klass) {
        case DxilRefusalClass::kValidated:
            report->validated += 1u;
            break;
        case DxilRefusalClass::kTruncated:
            report->truncated += 1u;
            break;
        case DxilRefusalClass::kCallFailed:
        case DxilRefusalClass::kUnavailable:
            report->unjudged += 1u;
            break;
        default:
            report->refused += 1u;
            break;
    }

    DxilBatchClassReport* bucket = nullptr;
    for (DxilBatchClassReport& entry : report->classes) {
        if (entry.klass == klass) {
            bucket = &entry;
            break;
        }
    }
    if (bucket == nullptr) {
        DxilBatchClassReport fresh;
        fresh.klass = klass;
        // Classes stay in their declared order, so two runs over the same
        // modules print their lines the same way round whatever order the
        // classes were first met in.
        auto at = report->classes.begin();
        while (at != report->classes.end() &&
               static_cast<uint8_t>(at->klass) < static_cast<uint8_t>(klass)) {
            ++at;
        }
        bucket = &*report->classes.insert(at, std::move(fresh));
    }
    bucket->count += 1u;
    if (bucket->examples.size() < options.example_cap) {
        DxilBatchExample example;
        example.name = module.name;
        example.error = error;
        example.container = module.container;
        bucket->examples.push_back(std::move(example));
    } else {
        bucket->examples_capped = true;
    }
    RebuildSummary(report);
}

void RebuildSummary(DxilBatchReport* report) {
    std::string text;
    char line[256];
    std::snprintf(line, sizeof(line),
                  "dxil-batch: %u modules, %u validated, %u truncated, %u refused, %u "
                  "unjudged\n",
                  report->total, report->validated, report->truncated, report->refused,
                  report->unjudged);
    text += line;
    for (const DxilBatchClassReport& entry : report->classes) {
        std::snprintf(line, sizeof(line), "  %-16s %5u%s\n", DxilRefusalClassName(entry.klass),
                      entry.count,
                      entry.examples_capped ? "  (examples capped)" : "");
        text += line;
        for (size_t i = 0; i < entry.examples.size(); ++i) {
            const DxilBatchExample& example = entry.examples[i];
            std::snprintf(line, sizeof(line), "    %zu. %s (%zu bytes): ", i + 1,
                          example.name.c_str(), example.container.size());
            text += line;
            const std::string first = FirstLineOf(example.error);
            text += first.empty() ? "(no message)" : first;
            text += '\n';
        }
    }
    if (report->classes.empty()) text += "  (no module reached the validator)\n";
    report->summary = std::move(text);
}

}  // namespace

const char* DxilRefusalClassName(DxilRefusalClass klass) noexcept {
    switch (klass) {
        case DxilRefusalClass::kValidated: return "validated";
        case DxilRefusalClass::kCompareForm: return "compare-form";
        case DxilRefusalClass::kFlagMismatch: return "flag-mismatch";
        case DxilRefusalClass::kLoop: return "loop";
        case DxilRefusalClass::kMixedUse: return "mixed-use";
        case DxilRefusalClass::kInvalidRecord: return "invalid-record";
        case DxilRefusalClass::kTruncated: return "truncated";
        case DxilRefusalClass::kCallFailed: return "call-failed";
        case DxilRefusalClass::kUnavailable: return "unavailable";
        case DxilRefusalClass::kOther: break;
    }
    return "other";
}

DxilRefusalClass ClassifyDxilRefusalText(const std::string& error) noexcept {
    const std::string lowered = Lowered(error);
    // The loop class first: its message names no container part, and a module
    // can carry both a broken loop and a stale flag word - the loop is the
    // refusal to fix, so it is the one the bucket names.
    if (Holds(lowered, "loop must have break")) return DxilRefusalClass::kLoop;
    // #355: one register declared both ways.
    if (Holds(lowered, "buffer load/store only works on")) return DxilRefusalClass::kMixedUse;
    // i351: the compare form the emitter spelled and the validator will not.
    if (Holds(lowered, "invalid predicate in fcmp")) return DxilRefusalClass::kCompareForm;
    // The container's own words against the module's declarations: the flags
    // word, the feature info, or a part whose contents disagree with the
    // metadata the module carries.
    if (Holds(lowered, "flags must match usage")) return DxilRefusalClass::kFlagMismatch;
    if (Holds(lowered, "does not match expected for module")) {
        return DxilRefusalClass::kFlagMismatch;
    }
    if (Holds(lowered, "invalid record")) return DxilRefusalClass::kInvalidRecord;
    if (Holds(lowered, "module bitcode is invalid")) return DxilRefusalClass::kInvalidRecord;
    return DxilRefusalClass::kOther;
}

const DxilBatchClassReport* DxilBatchReport::Find(DxilRefusalClass klass) const noexcept {
    for (const DxilBatchClassReport& entry : classes) {
        if (entry.klass == klass) return &entry;
    }
    return nullptr;
}

uint32_t DxilBatchReport::CountOf(DxilRefusalClass klass) const noexcept {
    const DxilBatchClassReport* entry = Find(klass);
    return entry != nullptr ? entry->count : 0u;
}

std::string DxilContainerShapeError(const std::vector<uint8_t>& container) {
    if (container.size() < kDxbcHeaderBytes) {
        return Truncated("the header is " + std::to_string(kDxbcHeaderBytes) +
                         " bytes, the file has " + std::to_string(container.size()));
    }
    if (!(container[0] == 'D' && container[1] == 'X' && container[2] == 'B' &&
          container[3] == 'C')) {
        return Truncated("the file does not start with a DXBC FourCC");
    }
    const uint64_t total = ReadU32(container, 24);
    const uint64_t parts = ReadU32(container, 28);
    // The header digest covers bytes 20..total, so `total` is the container's
    // own claim about how much buffer it needs.  A file shorter than its own
    // claim is the half-written dump this guard exists for.
    if (total < kDxbcHeaderBytes || total > container.size()) {
        return Truncated("the header claims " + std::to_string(total) +
                         " bytes, the file has " + std::to_string(container.size()));
    }
    const uint64_t table = kDxbcHeaderBytes + parts * 4u;
    if (table > total) {
        return Truncated("" + std::to_string(parts) + " parts need a " +
                         std::to_string(table) + " byte table, the container claims " +
                         std::to_string(total));
    }
    for (uint64_t i = 0; i < parts; ++i) {
        const uint64_t offset = ReadU32(container, kDxbcHeaderBytes + i * 4u);
        if (offset < table || offset > total || total - offset < 8u) {
            return Truncated("part " + std::to_string(i) + " starts at " +
                             std::to_string(offset) + ", outside the container's " +
                             std::to_string(total) + " bytes");
        }
        const uint64_t size = ReadU32(container, offset + 4u);
        if (offset + 8u + size > total) {
            return Truncated("part " + std::to_string(i) + " holds " + std::to_string(size) +
                             " bytes at " + std::to_string(offset) +
                             ", past the container's " + std::to_string(total) + " bytes");
        }
    }
    return std::string();
}

void AddDxilBatchVerdict(DxilBatchReport* report, const DxilBatchModule& module,
                         const DxilValidationResult& verdict,
                         const DxilBatchOptions& options) {
    if (report == nullptr) return;
    // A verdict the tool could not reach is not a judgement of the module: no
    // validator at all, or a Validate call that failed, both leave the class
    // to the accounting rather than to the text.
    DxilRefusalClass klass = DxilRefusalClass::kOther;
    if (!verdict.available) {
        klass = DxilRefusalClass::kUnavailable;
    } else if (verdict.passed) {
        klass = DxilRefusalClass::kValidated;
    } else if (verdict.call_failed) {
        klass = DxilRefusalClass::kCallFailed;
    } else {
        klass = ClassifyDxilRefusalText(verdict.error);
    }

    FileModule(report, module, klass, verdict.error, options);
}

DxilBatchReport ValidateDxilBatch(const std::vector<DxilBatchModule>& modules,
                                  const DxilBatchOptions& options) {
    DxilBatchReport report;
    for (const DxilBatchModule& module : modules) {
        // R1: never hand a file to dxil.dll that its own header says is
        // incomplete.  The validator parses to the offsets the header names and
        // has no length guard, so a dump file cut short of a write faults
        // inside it and takes the whole batch's report with it.
        const std::string shape_error = DxilContainerShapeError(module.container);
        if (!shape_error.empty()) {
            FileModule(&report, module, DxilRefusalClass::kTruncated, shape_error, options);
            continue;
        }
        const DxilValidationResult verdict = ValidateDxbcContainer(module.container);
        AddDxilBatchVerdict(&report, module, verdict, options);
    }
    // A batch with no module still prints its (empty) account.
    if (modules.empty()) RebuildSummary(&report);
    return report;
}

bool WriteDxilBatchReport(const DxilBatchReport& report, const std::string& dir,
                          std::string* error) {
    const auto fail = [error](const std::string& why) {
        if (error != nullptr) *error = why;
        return false;
    };
    if (dir.empty()) return fail("no directory named");
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(fs::path(dir), ec);
    if (ec) return fail("cannot create " + dir + ": " + ec.message());

    {
        const fs::path path = fs::path(dir) / "dxil-batch-report.txt";
        std::FILE* out = std::fopen(path.string().c_str(), "wb");
        if (out == nullptr) return fail("cannot write " + path.string());
        const size_t wrote = std::fwrite(report.summary.data(), 1, report.summary.size(), out);
        std::fclose(out);
        if (wrote != report.summary.size()) {
            std::remove(path.string().c_str());
            return fail("short write to " + path.string());
        }
    }

    for (const DxilBatchClassReport& entry : report.classes) {
        const fs::path klass_dir = fs::path(dir) / DxilRefusalClassName(entry.klass);
        fs::create_directories(klass_dir, ec);
        if (ec) return fail("cannot create " + klass_dir.string() + ": " + ec.message());
        for (size_t i = 0; i < entry.examples.size(); ++i) {
            const DxilBatchExample& example = entry.examples[i];
            // A dump's own name already ends in `.bin`; the example's file
            // extension is the one this writer adds, so the stem drops it.
            std::string stem_name = example.name;
            if (stem_name.size() > 4u && stem_name.compare(stem_name.size() - 4u, 4u, ".bin") == 0) {
                stem_name.resize(stem_name.size() - 4u);
            }
            char stem[128] = {};
            std::snprintf(stem, sizeof(stem), "%03zu-%s", i + 1u,
                          FileSafeName(stem_name).c_str());
            const fs::path bin = klass_dir / (std::string(stem) + ".bin");
            std::FILE* out = std::fopen(bin.string().c_str(), "wb");
            if (out == nullptr) return fail("cannot write " + bin.string());
            const size_t wrote = std::fwrite(example.container.data(), 1,
                                             example.container.size(), out);
            std::fclose(out);
            if (wrote != example.container.size()) {
                std::remove(bin.string().c_str());
                return fail("short write to " + bin.string());
            }
            const fs::path txt = klass_dir / (std::string(stem) + ".txt");
            out = std::fopen(txt.string().c_str(), "wb");
            if (out == nullptr) return fail("cannot write " + txt.string());
            const std::string& text = example.error;
            const size_t text_wrote = std::fwrite(text.data(), 1, text.size(), out);
            std::fclose(out);
            if (text_wrote != text.size()) {
                std::remove(txt.string().c_str());
                return fail("short write to " + txt.string());
            }
        }
    }
    if (error != nullptr) error->clear();
    return true;
}

}  // namespace blackwall::dxil
