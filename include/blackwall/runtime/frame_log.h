// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #529: the versioned per-frame text log and its offline comparison.
// Issue #568: the per-session frame-period statistics appended when the log
// closes, with hitch counts and configurable period thresholds in the
// comparison.
//
// The log is a header line, one line per presented frame and (in schema v2) one
// session summary line when the writer closes, written only when the run asks
// for it (`BLACKWALL_FRAME_LOG=1`, with the file named by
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

// Schema version of the header line this build writes. A reader accepts this
// version and every version from kFrameLogMinReadVersion up to it, so a v1 log
// written before issue #568 still reads; any other version is refused.
inline constexpr uint32_t kFrameLogVersion = 2;
inline constexpr uint32_t kFrameLogMinReadVersion = 1;
inline constexpr char kFrameLogHeaderPrefix[] = "blackwall-frame-log";
inline constexpr char kFrameLogSwitchName[] = "BLACKWALL_FRAME_LOG";
inline constexpr char kFrameLogPathName[] = "BLACKWALL_FRAME_LOG_PATH";

// Default frame-period threshold above which a frame counts as a hitch: 50 ms,
// the 20 frames-per-second line. The comparison tool and the statistics
// functions take the threshold as a parameter; this is the value they use when
// a caller sets none, and the value the writer records in the session summary.
inline constexpr uint64_t kFrameLogHitchThresholdUs = 50000;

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

// Per-session frame-period statistics over `cpu_us + gpu_wait_us` (the frame
// period the pacer logs, the number that decides whether a run is playable).
// `mean_us` is the integer mean of every period (rounded down) and `max_us` the
// largest; `p95_us` and `p99_us` are nearest-rank over the ascending periods
// (`blackwall::bench::NearestRank`, the same rule as the frame-time summary);
// `low1_us` is the 1 percent low, the mean of the slowest ceil(frames / 100)
// periods (at least one, rounded down). `hitches` counts frames whose period is
// strictly greater than `hitch_threshold_us`, the threshold in force when the
// statistics were taken. An empty series answers zeros.
struct FramePeriodStatistics {
    size_t frames = 0;
    uint64_t mean_us = 0;
    uint64_t p95_us = 0;
    uint64_t p99_us = 0;
    uint64_t low1_us = 0;
    uint64_t max_us = 0;
    size_t hitches = 0;
    uint64_t hitch_threshold_us = kFrameLogHitchThresholdUs;
};

// The per-session line a closed v2 log ends with. `present` is false for a v1
// log or a log cut off before the writer closed; the frame records are still
// complete in that case and the statistics are recomputed from them.
struct FrameLogSessionSummary {
    bool present = false;
    FramePeriodStatistics period;
};

// "blackwall-frame-log v2"
std::string FrameLogHeaderLine();
// One record line, without its newline.
std::string FormatFrameLogSample(const FrameLogSample& sample);
// Reads a whole log written in any schema version from kFrameLogMinReadVersion
// to kFrameLogVersion. Blank lines and lines starting with '#' are skipped; a
// malformed record, a repeated key in one record, a frame id that does not
// strictly ascend, or a malformed session summary is an error and leaves
// `samples` empty.
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       std::string* error);
// The same read, also answering the v2 session summary line. `summary->present`
// is false for a v1 log or a v2 log that closed without a summary (a run cut
// off before the writer closed), and the parse still succeeds.
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionSummary* summary, std::string* error);
bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      std::string* error);

FramePeriodStatistics SummarizeFramePeriods(
    const std::vector<FrameLogSample>& samples,
    uint64_t hitch_threshold_us = kFrameLogHitchThresholdUs);
// "session frames=N period_mean_us=N period_p95_us=N period_p99_us=N
//  period_low1_us=N period_max_us=N hitches=N hitch_threshold_us=N"
std::string FormatFrameLogSessionSummary(const FramePeriodStatistics& period);

// The switch is exact "1"; absent, empty or any other value leaves the log off.
bool FrameLogSwitchOn(const char* value) noexcept;

// The writer opens the file, writes the header line and appends one line per
// record. It is a plain std::FILE so the same code writes the log on every host.
// A failed header write leaves the writer closed; a failed record write closes
// it and reports the failure once on stderr instead of losing records silently.
// Closing the writer appends the per-session frame-period summary line (schema
// v2), so a process that exits normally ends its log with the session totals.
class FrameLogWriter {
public:
    explicit FrameLogWriter(const std::string& path);
    ~FrameLogWriter();
    FrameLogWriter(const FrameLogWriter&) = delete;
    FrameLogWriter& operator=(const FrameLogWriter&) = delete;

    // True once the header was written and no write has failed; stays true after
    // Finish() closed the file cleanly.
    bool ok() const noexcept { return opened_ && !failed_; }
    void Record(const FrameLogSample& sample);
    void Flush();
    // Writes the session summary line, flushes and closes the file. Idempotent;
    // the destructor calls it, so a normal exit closes the log the same way.
    void Finish();

    // The process-wide writer opened from the environment, or nullptr when the
    // switch is off (or names no writable file). The answer is cached.
    static FrameLogWriter* FromEnvironment();

private:
    void Fail();

    std::FILE* file_ = nullptr;
    bool opened_ = false;
    bool failed_ = false;
    bool finished_ = false;
    // Frame periods (cpu_us + gpu_wait_us) of the records written, for the
    // session summary the close appends.
    std::vector<uint64_t> periods_;
};

// Nearest-rank percentiles over `cpu_us` (the post-slot work), using the same
// helper as the harness's frame-time report (`blackwall/bench/statistics.h`):
// the sample at ceil(p * n) in an ascending set. The percentiles are over
// `cpu_us` only, not over the frame period `cpu_us + gpu_wait_us`; the frame
// period has its own summary above (issue #568).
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
    // Frame-period thresholds (issue #568). The period checks are one-sided
    // regression budgets, like the frame-time ones: a candidate that is slower
    // than the baseline fails them, a faster one does not.
    uint64_t hitch_threshold_us = kFrameLogHitchThresholdUs;
    bool check_period_p95 = false;
    int64_t max_period_p95_delta_us = 0;
    bool check_period_low1 = false;
    int64_t max_period_low1_delta_us = 0;
    bool check_hitch_delta = false;
    int64_t max_hitch_delta = 0;
};

struct FrameLogComparison {
    FrameLogStatistics baseline;
    FrameLogStatistics candidate;
    // Frame-period statistics of each log over `cpu_us + gpu_wait_us`, with the
    // hitch threshold the options name.
    FramePeriodStatistics baseline_period;
    FramePeriodStatistics candidate_period;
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

}  // namespace blackwall
