// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef BLACKWALL_GPU_PIPELINE_DIGEST_DIAGNOSTICS_H
#define BLACKWALL_GPU_PIPELINE_DIGEST_DIAGNOSTICS_H

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

namespace blackwall::gpu {

// Issue #1147: opt-in class B diagnostic switches for one graphics pipeline
// state, named by the vertex shader's console digest (the same digest the
// pipeline book records as vs_digest).
inline constexpr const char* kPipelineSkipVsDigestEnvVar =
    "BLACKWALL_PIPELINE_SKIP_VS_DIGEST";
inline constexpr const char* kPipelineDumpVsDigestEnvVar =
    "BLACKWALL_PIPELINE_DUMP_VS_DIGEST";

// The default directory the digest dump uses when BLACKWALL_PSO_DUMP_DIR is
// unset. It is relative to the process working directory.
inline constexpr const char* kPipelineDigestDumpDir = "blackwall-pipeline-dump";

// Parses a non-zero 64-bit digest written as exactly 16 hex digits (upper or
// lower case). Anything else is refused and leaves the switch off.
inline bool ParsePipelineVsDigestHex(const char* text, uint64_t* out) {
    if (text == nullptr || out == nullptr) return false;
    size_t length = 0;
    while (text[length] != '\0') ++length;
    if (length != 16) return false;
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        const char ch = text[i];
        uint64_t digit = 0;
        if (ch >= '0' && ch <= '9') {
            digit = static_cast<uint64_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            digit = static_cast<uint64_t>(ch - 'a') + 10u;
        } else if (ch >= 'A' && ch <= 'F') {
            digit = static_cast<uint64_t>(ch - 'A') + 10u;
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }
    if (value == 0) return false;
    *out = value;
    return true;
}

struct PipelineVsDigestSwitches {
    uint64_t skip_digest = 0;
    bool skip_armed = false;
    uint64_t dump_digest = 0;
    bool dump_armed = false;
};

inline PipelineVsDigestSwitches ReadPipelineVsDigestSwitchesFromEnv() {
    PipelineVsDigestSwitches switches;
    if (ParsePipelineVsDigestHex(std::getenv(kPipelineSkipVsDigestEnvVar),
                                 &switches.skip_digest)) {
        switches.skip_armed = true;
    }
    if (ParsePipelineVsDigestHex(std::getenv(kPipelineDumpVsDigestEnvVar),
                                 &switches.dump_digest)) {
        switches.dump_armed = true;
    }
    return switches;
}

// The process-wide state of both switches: the skip decision with its capped
// skip log, the dump-once claim and the counters the stats surfaces report.
class PipelineVsDigestState {
public:
    static constexpr uint64_t kSkipLogCap = 8;

    struct SkipDecision {
        bool skip = false;
        bool emit_log = false;
        uint64_t skip_count = 0;
    };

    struct DumpDecision {
        bool dump = false;
        uint64_t dump_count = 0;
    };

    struct Stats {
        uint64_t skipped = 0;
        uint64_t dumped = 0;
    };

    SkipDecision DecideSkip(const PipelineVsDigestSwitches& switches, uint64_t vs_digest) {
        std::lock_guard<std::mutex> lock(mutex_);
        SkipDecision decision;
        if (!switches.skip_armed || vs_digest == 0 || switches.skip_digest != vs_digest) {
            return decision;
        }
        decision.skip = true;
        decision.skip_count = ++skipped_;
        if (skip_logs_ < kSkipLogCap) {
            ++skip_logs_;
            decision.emit_log = true;
        }
        return decision;
    }

    // A matching digest is dumped once per process. The first match claims the
    // dump and increments the counter; every later match does nothing.
    DumpDecision ClaimDump(const PipelineVsDigestSwitches& switches, uint64_t vs_digest) {
        std::lock_guard<std::mutex> lock(mutex_);
        DumpDecision decision;
        if (!switches.dump_armed || vs_digest == 0 || switches.dump_digest != vs_digest) {
            return decision;
        }
        if (dump_claimed_) return decision;
        dump_claimed_ = true;
        decision.dump = true;
        decision.dump_count = ++dumped_;
        return decision;
    }

    Stats ReadStats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        Stats stats;
        stats.skipped = skipped_;
        stats.dumped = dumped_;
        return stats;
    }

    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        skipped_ = 0;
        dumped_ = 0;
        skip_logs_ = 0;
        dump_claimed_ = false;
    }

private:
    mutable std::mutex mutex_;
    uint64_t skipped_ = 0;
    uint64_t dumped_ = 0;
    uint64_t skip_logs_ = 0;
    bool dump_claimed_ = false;
};

// Writes the pre-call graphics state blobs for one matched VS digest into the
// dump directory: the vertex and pixel shader modules, the serialized root
// signature and one small metadata text file. Empty stages write no file and
// are reported by length in the metadata. Returns true only when every file
// that was selected for writing landed whole.
inline bool WritePipelineVsDigestDump(const std::string& directory, uint64_t vs_digest,
                                      const void* vs, size_t vs_size, const void* ps,
                                      size_t ps_size, const void* root_signature,
                                      size_t root_signature_size) {
    if (directory.empty() || vs_digest == 0) return false;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec || !std::filesystem::is_directory(directory, ec)) return false;
    char prefix[17] = {};
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < 16; ++i) {
        const unsigned shift = static_cast<unsigned>((15u - i) * 4u);
        prefix[i] = kHex[(vs_digest >> shift) & 0xfu];
    }
    prefix[16] = '\0';
    const std::filesystem::path base =
        std::filesystem::path(directory) / (std::string("vsdigest-") + prefix);
    const auto write_blob = [&base](const char* suffix, const void* bytes, size_t size) {
        if (bytes == nullptr || size == 0) return true;
        const std::filesystem::path path = base.string() + suffix;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(static_cast<const char*>(bytes), static_cast<std::streamsize>(size));
        out.flush();
        return static_cast<bool>(out);
    };
    if (!write_blob("-vs.bin", vs, vs_size)) return false;
    if (!write_blob("-ps.bin", ps, ps_size)) return false;
    if (!write_blob("-rootsig.bin", root_signature, root_signature_size)) return false;
    const std::filesystem::path meta = base.string() + "-meta.txt";
    std::ofstream out(meta, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "vs_digest=" << prefix << "\n"
        << "vs_bytes=" << vs_size << "\n"
        << "ps_bytes=" << ps_size << "\n"
        << "root_sig_bytes=" << root_signature_size << "\n";
    out.flush();
    return static_cast<bool>(out);
}

}  // namespace blackwall::gpu

#endif  // BLACKWALL_GPU_PIPELINE_DIGEST_DIAGNOSTICS_H
