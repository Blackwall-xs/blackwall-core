// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #529: the versioned per-frame text log and its offline comparison.
//
// The log is a header line and one line per presented frame, written only when
// the run asks for it (`BLACKWALL_FRAME_LOG=1`, with the file named by
// `BLACKWALL_FRAME_LOG_PATH`). With the switch off nothing is opened and
// nothing is written. The schema is documented in docs/FRAME_LOG.md.
//
// Nothing here names a title, a package or a capture: a record is the frame
// index, the frame's own timings, the pacing target and three flags, all from
// the runner's own schedule.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace blackwall {

// Schema version of the header line. A reader refuses any other version.
inline constexpr uint32_t kFrameLogVersion = 1;
inline constexpr char kFrameLogHeaderPrefix[] = "blackwall-frame-log";
inline constexpr char kFrameLogSwitchName[] = "BLACKWALL_FRAME_LOG";
inline constexpr char kFrameLogPathName[] = "BLACKWALL_FRAME_LOG_PATH";

// Optional session metadata line, written right after the version header.
// Old readers skip it as a comment line; new readers parse it. All values are
// plain strings except schema_version and target_fps, and none of them name a
// title, a package, a capture or a user path.
struct FrameLogSessionMetadata {
    uint32_t schema_version = 1;
    std::string build_id;          // e.g. the build changelist / content hash
    std::string adapter;           // e.g. the adapter the run used
    std::string resolution;        // e.g. "1920x1080"
    uint32_t target_fps = 0;       // 0 when not paced to a fixed frame rate
    std::string switches;          // the title/run switches that shaped the log
    std::string session_start_utc; // ISO-8601 UTC, e.g. "2026-12-17T12:00:00Z"
    bool present = false;          // true when the log carried a session line
};

// How the frame reached its slot, as the pacer's PacingPath names it.
enum class FramePresentMode : uint8_t {
    Unpaced = 0,        // no interval: the frame was not held to a slot
    SoftwareTimer = 1,  // the runner's own timer held the frame
    HardwareVblank = 2, // the display's vblank held the frame
};

const char* FramePresentModeName(FramePresentMode mode) noexcept;
bool FramePresentModeFromName(const std::string& name, FramePresentMode* out) noexcept;

// One frame. `cpu_us` is the part of the frame after its slot opened (the
// title's work for the frame and its present); `gpu_wait_us` is the part
// before it (the time the frame waited behind the schedule), so the two sum to
// the frame period. `pacing_target_us` is the effective interval the frame was
// held to (the fixed interval, or the limiter's chosen one), 0 when unpaced.
// `dropped` is a present the host refused; `timeout` is the pacer's own
// per-frame timed-out flag: a present or fence wait that hit its bound, passed
// to `EndFrame`, and the shim passes it for a refused present too.
struct FrameLogSample {
    uint64_t frame = 0;
    uint64_t cpu_us = 0;
    uint64_t gpu_wait_us = 0;
    uint32_t pacing_target_us = 0;
    FramePresentMode present_mode = FramePresentMode::Unpaced;
    bool dropped = false;
    bool timeout = false;
};

// "blackwall-frame-log v1"
std::string FrameLogHeaderLine();
// The optional session metadata comment line, or empty when `metadata.present`
// is false. Written immediately after the version header, before the first
// record. Old readers skip it as a comment; new readers parse it.
std::string FrameLogSessionHeaderLine(const FrameLogSessionMetadata& metadata);
// Parses one session metadata comment line. Returns false (leaving *out
// unchanged) when the line is not a session metadata line, carries an unknown
// key, a future schema, or a value that breaks the value encoding (any white
// space or control character). Values are a no-space charset: keys and values
// are `key=value` tokens split on single spaces, so a value may not contain a
// space.
bool ParseFrameLogSessionMetadata(const std::string& line,
                                  FrameLogSessionMetadata* out);
// One record line, without its newline.
std::string FormatFrameLogSample(const FrameLogSample& sample);
// Reads a whole log. The header must carry this reader's version. Blank lines
// and lines starting with '#' are skipped; a malformed record, a repeated key
// in one record, or a frame id that does not strictly ascend is an error and
// leaves `samples` empty.
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       std::string* error);
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionMetadata* metadata, std::string* error);
bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      std::string* error);
// Same as above, but also captures the optional session metadata header when the
// log carries one. Older logs that lack metadata leave `metadata` unchanged.
bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      FrameLogSessionMetadata* metadata, std::string* error);

// The switch is exact "1"; absent, empty or any other value leaves the log off.
bool FrameLogSwitchOn(const char* value) noexcept;

// The writer opens the file, writes the header line and appends one line per
// record. It is a plain std::FILE so the same code writes the log on every host.
// A failed header write leaves the writer closed; a failed record write closes
// it and reports the failure once on stderr instead of losing records silently.
class FrameLogWriter {
public:
    explicit FrameLogWriter(const std::string& path,
                            const FrameLogSessionMetadata& metadata = FrameLogSessionMetadata{});
    ~FrameLogWriter();
    FrameLogWriter(const FrameLogWriter&) = delete;
    FrameLogWriter& operator=(const FrameLogWriter&) = delete;

    bool ok() const noexcept { return file_ != nullptr && !failed_; }
    void Record(const FrameLogSample& sample);
    void Flush();

    // The process-wide writer opened from the environment, or nullptr when the
    // switch is off (or names no writable file). The answer is cached.
    static FrameLogWriter* FromEnvironment();

private:
    void Fail();

    std::FILE* file_ = nullptr;
    bool failed_ = false;
};

// Nearest-rank percentiles over `cpu_us` (the post-slot work), using the same
// helper as the harness's frame-time report (`blackwall/bench/statistics.h`):
// the sample at ceil(p * n) in an ascending set. The percentiles are over
// `cpu_us` only, not over the frame period `cpu_us + gpu_wait_us`.
// `pacing_misses` counts frames whose cpu_us is over a non-zero pacing target;
// `timed_out` counts flagged frames; `dropped` counts refused presents.
struct FrameLogStatistics {
    size_t frames = 0;
    uint64_t median_us = 0;
    uint64_t p95_us = 0;
    uint64_t p99_us = 0;
    size_t timed_out = 0;
    size_t pacing_misses = 0;
    size_t dropped = 0;
};

FrameLogStatistics SummarizeFrameLog(const std::vector<FrameLogSample>& samples);

// A maximal run of consecutive frames, present in both logs, whose frame-time
// delta (candidate minus baseline) exceeds the threshold in either direction.
struct FrameTimingWindow {
    uint64_t first_frame = 0;
    uint64_t last_frame = 0;
    size_t frames = 0;
    uint64_t first_baseline_us = 0;
    uint64_t first_candidate_us = 0;
    uint64_t last_baseline_us = 0;
    uint64_t last_candidate_us = 0;
    int64_t peak_delta_us = 0;
};

std::vector<FrameTimingWindow> FindFrameTimingWindows(
    const std::vector<FrameLogSample>& baseline, const std::vector<FrameLogSample>& candidate,
    int64_t threshold_us);

// The thresholds a comparison checks. Each is off until a caller sets it.
struct FrameLogComparisonOptions {
    int64_t window_threshold_us = 2000;
    bool check_median = false;
    int64_t max_median_delta_us = 0;
    bool check_p95 = false;
    int64_t max_p95_delta_us = 0;
    bool check_windows = false;
    size_t max_windows = 0;
};

struct FrameLogComparison {
    FrameLogStatistics baseline;
    FrameLogStatistics candidate;
    std::vector<FrameTimingWindow> windows;
    // One line per threshold the comparison exceeded; empty when none was.
    std::vector<std::string> violations;
    bool ThresholdsExceeded() const noexcept { return !violations.empty(); }
};

FrameLogComparison CompareFrameLogs(const std::vector<FrameLogSample>& baseline,
                                    const std::vector<FrameLogSample>& candidate,
                                    const FrameLogComparisonOptions& options);

// The plain-text report the comparison tool prints, and its JSON form.
std::string FormatFrameLogComparison(const FrameLogComparison& comparison,
                                     const FrameLogComparisonOptions& options);
std::string FormatFrameLogComparisonJson(const FrameLogComparison& comparison,
                                         const FrameLogComparisonOptions& options);


// Compares the session metadata that matters for a like-for-like comparison:
// build, adapter, resolution and switches. Fields absent on either side (older
// logs that carry no metadata) are not mismatches and are not reported.
struct FrameLogSessionMismatch {
    std::string field;           // "build_id", "adapter", "resolution" or "switches"
    std::string baseline_value;
    std::string candidate_value;
};

std::vector<FrameLogSessionMismatch> CompareFrameLogSessionMetadata(
    const FrameLogSessionMetadata& baseline,
    const FrameLogSessionMetadata& candidate);

}  // namespace blackwall
