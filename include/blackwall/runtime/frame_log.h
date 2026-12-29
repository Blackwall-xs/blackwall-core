// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #529: the versioned per-frame text log and its offline comparison.
// Issue #568: the per-session frame-period statistics appended when the log
// closes, with hitch counts and configurable period thresholds in the
// comparison.
// Issue #589: the optional session metadata comment line written after the
// version header, compared by the offline tool on mismatch.
// Issue #757: schema v3 adds the optional per-frame `gpu_us` field, fed from
// a bounded per-frame timestamp query pair behind `BLACKWALL_FRAME_LOG_GPU_US`.
// Issue #855: the comparison takes a GPU p95 delta budget and an optional GPU
// hitch threshold over `gpu_us`, and reports the GPU rows as not compared with
// a named reason when either log carries no GPU time.
// Issue #934: the late session update comment line carries the render size and
// the selected device description once the title's swap chain exists, and the
// comparison prefers those values over the boot session line's `unknown`.
//
// The log is a header line, one line per presented frame and (in schema v2 and
// later) one session summary line when the writer closes, written only when the
// run asks for it (`BLACKWALL_FRAME_LOG=1`, with the file named by
// `BLACKWALL_FRAME_LOG_PATH`). With the switch off nothing is opened and
// nothing is written. The schema is documented in docs/FRAME_LOG.md.
//
// Nothing here names a title, a package or a capture: a record is the frame
// index, the frame's own timings, the pacing target and three flags, all from
// the runner's own schedule.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace blackwall {

// Schema version of the header line this build writes. A reader accepts this
// version and every version from kFrameLogMinReadVersion up to it, so a v1 log
// written before issue #568 still reads, and a v2 log written before issue
// #757 still reads with its records carrying no `gpu_us`; any other version is
// refused.
inline constexpr uint32_t kFrameLogVersion = 3;
inline constexpr uint32_t kFrameLogMinReadVersion = 1;
// Schema version of the optional session metadata comment line (#589), carried
// in its `schema=` token. It is independent of the log file schema above: a v2
// log still writes and accepts session metadata schema 1, and any other value
// is refused as a future or malformed schema.
inline constexpr uint32_t kFrameLogSessionMetadataVersion = 1;
inline constexpr char kFrameLogHeaderPrefix[] = "blackwall-frame-log";
inline constexpr char kFrameLogSwitchName[] = "BLACKWALL_FRAME_LOG";
inline constexpr char kFrameLogPathName[] = "BLACKWALL_FRAME_LOG_PATH";
// Issue #757: class B switch (off by default) that arms the bounded per-frame
// GPU timestamp query pair the optional `gpu_us` field is fed from. Exact `1`
// arms it; the frame log itself still needs BLACKWALL_FRAME_LOG=1.
inline constexpr char kFrameLogGpuUsSwitchName[] = "BLACKWALL_FRAME_LOG_GPU_US";
// Issue #649: internal runner channel that carries the encoded session
// metadata line from the runner's publish site to the frame log writer. The
// writer lives in the d3d12_xs shim module (a second copy of the library) and
// in a child-process boot in another process, so the environment is the
// channel both already share. The runner publishes it before the guest runs
// and before a child process is spawned; FrameLogWriter::FromEnvironment
// reads it once and consumes it, and a malformed value opens no log.
inline constexpr char kFrameLogSessionEnvName[] = "BLACKWALL_FRAME_LOG_SESSION";
// Issue #934: prefix of the late session update comment line. The line is a
// `#` comment, so an older reader skips it as it skips any other comment; the
// prefix does not start with the session metadata comment prefix, so an older
// reader never tries to parse it as a session line.
inline constexpr char kFrameLogSessionUpdatePrefix[] = "#session_update";

// Default frame-period threshold above which a frame counts as a hitch: 50 ms,
// the 20 frames-per-second line. The comparison tool and the statistics
// functions take the threshold as a parameter; this is the value they use when
// a caller sets none, and the value the writer records in the session summary.
inline constexpr uint64_t kFrameLogHitchThresholdUs = 50000;

// Issue #934: the late session update, written once the title's swap chain
// exists and its back-buffer extent and the selected device description are
// known. The boot session line cannot know the render size (it records
// `unknown`), and the adapter the title selected can differ from the boot
// device probe. The update line (`#session_update schema=1 resolution=WxH
// adapter=Name`) is a `#` comment, so older readers skip it and older logs
// without it parse and compare as before. Values use the same no-space charset
// as the session line, and nothing here names a title, a package, a capture or
// a user path.
struct FrameLogSessionUpdate {
    uint32_t schema_version = kFrameLogSessionMetadataVersion;
    std::string resolution;  // "WxH", e.g. "1920x1080"
    std::string adapter;     // selected device adapter description
    bool present = false;    // true when the log carried an update line
};

// Optional session metadata comment line, written right after the version
// header (issue #589). It is a `#` comment line, distinct from the schema v2
// `session` summary record written when the writer closes. Old readers skip it
// as a comment line; new readers parse it. All values are plain strings except
// schema_version and target_fps, and none of them name a title, a package, a
// capture or a user path.
struct FrameLogSessionMetadata {
    uint32_t schema_version = kFrameLogSessionMetadataVersion;
    std::string build_id;          // e.g. the build changelist / content hash
    std::string adapter;           // late update when present, else the boot value
    std::string resolution;        // late update when present, else the boot value
    uint32_t target_fps = 0;       // 0 when not paced to a fixed frame rate
    std::string switches;          // the title/run switches that shaped the log
    std::string session_start_utc; // ISO-8601 UTC, e.g. "2026-12-17T12:00:00Z"
    bool present = false;          // true when the log carried a session line
    // Issue #934: the late session update the log carried, when one did. The
    // parser applies its adapter and resolution to the fields above, so a
    // comparison prefers the values the run actually used.
    FrameLogSessionUpdate late_update{};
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
// `gpu_us` (schema v3, issue #757) is the optional GPU execution time of the
// frame, reported beside the CPU and wait fields and never part of the frame
// period (`cpu_us + gpu_wait_us`). It is absent (nullopt) for a v1 or v2 log
// and for a v3 frame whose timestamp pair was not captured.
struct FrameLogSample {
    uint64_t frame = 0;
    uint64_t cpu_us = 0;
    uint64_t gpu_wait_us = 0;
    std::optional<uint64_t> gpu_us;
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
    // Issue #757: the optional GPU execution time, summarized over the records
    // that carry `gpu_us` only. It is reported separately and never redefines
    // the frame period above. `gpu_frames` is 0 (and the figures are zero) when
    // no record carried a GPU time.
    size_t gpu_frames = 0;
    uint64_t gpu_mean_us = 0;
    uint64_t gpu_p95_us = 0;
    uint64_t gpu_max_us = 0;
};

// The per-session line a closed v2 log ends with. `present` is false for a v1
// log or a log cut off before the writer closed; the frame records are still
// complete in that case and the statistics are recomputed from them.
struct FrameLogSessionSummary {
    bool present = false;
    FramePeriodStatistics period;
};

// Issue #645: the bottleneck verdict. One pure function over a summarized run
// names the limiter that owned the run. The fixed thresholds are chosen here
// and documented in docs/FRAME_LOG.md; no sampling is added.
inline constexpr size_t kFrameLogBottleneckMinFrames = 60;
inline constexpr uint64_t kFrameLogBottleneckSlowPeriodUs = 20000;  // 50 fps line
inline constexpr uint64_t kFrameLogBottleneckTitleCpuUs = 16667;    // one 60 Hz interval
inline constexpr uint64_t kFrameLogBottleneckCompileBurstCount = 2;
inline constexpr uint64_t kFrameLogBottleneckDrawsPerFrame = 500;
inline constexpr uint64_t kFrameLogBottleneckFlagPercent = 1;

// Nine ordered rules, evaluated top to bottom; every rule whose condition holds
// is recorded in order and the first is the primary verdict.
enum class BottleneckRule : uint8_t {
    CompileBurst = 0,
    PresentTimeout = 1,
    PresentDropped = 2,
    RunnerWait = 3,
    TitleWait = 4,
    PeriodBound = 5,
    TitleCpuBound = 6,
    DrawBound = 7,
    SlowFrame = 8,
};

inline constexpr size_t kFrameLogBottleneckRuleCount = 9;

const char* BottleneckRuleName(BottleneckRule rule) noexcept;
bool BottleneckRuleFromName(const std::string& name, BottleneckRule* out) noexcept;

// Which side of the boundary the limiting thread belongs to: a title thread or
// a runner thread.
enum class BottleneckThreadRole : uint8_t {
    Unknown = 0,
    TitleThread = 1,
    RunnerThread = 2,
};

const char* BottleneckThreadRoleName(BottleneckThreadRole role) noexcept;
bool BottleneckThreadRoleFromName(const std::string& name,
                                  BottleneckThreadRole* out) noexcept;

// The summarized run the pure verdict function reads. Only `frame_period_us`
// is required. `frame_cpu_us` and `frame_compiles`, when present, must align
// one-to-one with `frame_period_us` (a mismatched length is ignored). Wait
// times come from the wait-time evidence record (I1) when present, draw counts
// from the draw telemetry when present; neither is sampled here.
struct BottleneckRunSummary {
    std::vector<uint64_t> frame_period_us;
    std::vector<uint64_t> frame_cpu_us;
    std::vector<uint32_t> frame_compiles;
    size_t dropped_frames = 0;
    size_t timeout_frames = 0;
    bool has_wait_evidence = false;
    uint64_t runner_wait_us = 0;
    uint64_t title_wait_us = 0;
    bool has_draw_count = false;
    uint64_t draw_calls = 0;
};

// One rule that fired, carrying the compact evidence that justified it
// (`key=value` pairs joined by commas, no spaces).
struct BottleneckRuleHit {
    BottleneckRule rule = BottleneckRule::PeriodBound;
    std::string evidence;
};

// One verdict over a summarized run. `present` is false for a log without a
// verdict record; `insufficient_evidence` is true for a series below the
// minimum window, where no rule fires and no thread is named.
struct BottleneckVerdict {
    bool present = false;
    bool insufficient_evidence = false;
    bool has_rule = false;
    BottleneckRule rule = BottleneckRule::PeriodBound;
    std::vector<BottleneckRuleHit> rules;
    std::string thread_name;
    BottleneckThreadRole thread_role = BottleneckThreadRole::Unknown;
    size_t frames = 0;
    size_t min_frames = kFrameLogBottleneckMinFrames;
    uint64_t p95_period_us = 0;
    uint64_t max_period_us = 0;
    size_t slow_frames = 0;
    uint64_t compile_count = 0;
    bool compile_burst = false;
    bool has_attributed_frame = false;
    uint64_t attributed_frame = 0;
    uint64_t attributed_period_us = 0;
    BottleneckThreadRole attributed_role = BottleneckThreadRole::Unknown;
};

// The pure verdict over a summarized run. Fixed thresholds, ordered rules, no
// I/O and no clock; a series below kFrameLogBottleneckMinFrames answers
// `insufficient_evidence` and never guesses.
BottleneckVerdict EvaluateBottleneckVerdict(const BottleneckRunSummary& run);
// Builds the summarized run from frame records: period, CPU split and the
// dropped/timeout flags. The optional evidence fields stay unset.
BottleneckRunSummary SummarizeBottleneckRun(const std::vector<FrameLogSample>& samples);
// "verdict insufficient=0 rule=... thread=... role=... frames=... ... rules=..."
std::string FormatFrameLogBottleneckVerdict(const BottleneckVerdict& verdict);
// Parses one optional verdict record line. Returns false (leaving *out
// unchanged) on an unknown key, a repeated key, a missing key, a bad number,
// an unknown rule or role, or a rule list that disagrees with `rule`.
bool ParseFrameLogVerdict(const std::string& line, BottleneckVerdict* out,
                          std::string* error);

// "blackwall-frame-log v3"
std::string FrameLogHeaderLine();
// The optional session metadata comment line (#589), or empty when
// `metadata.present` is false. Written immediately after the version header,
// before the first record. Old readers skip it as a comment; new readers parse
// it. It is not the schema v2 `session` summary record written on close.
std::string FrameLogSessionHeaderLine(const FrameLogSessionMetadata& metadata);
// Parses one session metadata comment line. Returns false (leaving *out
// unchanged) when the line is not a session metadata line, carries an unknown
// key, a future schema, or a value that breaks the value encoding (any white
// space, control character or non-ASCII byte). Values are a no-space charset:
// keys and values are `key=value` tokens split on single spaces, so a value
// may not contain a space.
bool ParseFrameLogSessionMetadata(const std::string& line,
                                  FrameLogSessionMetadata* out);
// Issue #934: the late session update comment line, or empty when
// `update.present` is false or a value breaks the no-space charset encoding.
// Written once by the writer when the swap chain update arrives, after the
// session line and before the frame records (or before the close records when
// the swap chain is created later).
std::string FrameLogSessionUpdateLine(const FrameLogSessionUpdate& update);
// Parses one late session update comment line. Returns false (leaving *out
// unchanged) when the line is not an update line, carries an unknown key, a
// future schema, a missing key, a repeated key or a value that breaks the
// value encoding.
bool ParseFrameLogSessionUpdate(const std::string& line, FrameLogSessionUpdate* out);
// One record line, without its newline.
std::string FormatFrameLogSample(const FrameLogSample& sample);
// Reads a whole log written in any schema version from kFrameLogMinReadVersion
// to kFrameLogVersion. Blank lines and lines starting with '#' are skipped, and
// the optional session metadata comment line (#589) is captured when a caller
// asks for it; a malformed session metadata line (#609), a malformed record, a
// repeated key in one record, a frame id that does not strictly ascend, or a
// malformed session summary is an error and leaves `samples` empty. One reader
// fills both the metadata (#589) and the v2 session summary (#568); the
// overloads below expose it one output at a time.
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       std::string* error);
// The same read, also answering the v2 `session` summary record. `summary->present`
// is false for a v1 log or a v2 log that closed without a summary (a run cut
// off before the writer closed), and the parse still succeeds.
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionSummary* summary, std::string* error);
// The same read, also capturing the optional session metadata comment line when
// the log carries one. A log without metadata leaves `metadata->present` false.
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionMetadata* metadata, std::string* error);
// The same read, also answering the optional bottleneck verdict record (#645).
// A log without the line leaves `verdict->present` false.
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       BottleneckVerdict* verdict, std::string* error);
// The combined read: one pass fills the metadata comment line (#589), the v2
// session summary record (#568) and the optional verdict record (#645). Either
// output may be null.
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionSummary* summary, FrameLogSessionMetadata* metadata,
                       std::string* error);
bool ParseFrameLogText(const std::string& text, std::vector<FrameLogSample>* samples,
                       FrameLogSessionSummary* summary, FrameLogSessionMetadata* metadata,
                       BottleneckVerdict* verdict, std::string* error);
bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      std::string* error);
// Same as above, but also captures the optional session metadata header when the
// log carries one. Older logs that lack metadata leave `metadata` unchanged.
bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      FrameLogSessionMetadata* metadata, std::string* error);
// Same as above, also answering the session summary and the optional verdict.
bool ReadFrameLogFile(const std::string& path, std::vector<FrameLogSample>* samples,
                      FrameLogSessionSummary* summary, FrameLogSessionMetadata* metadata,
                      BottleneckVerdict* verdict, std::string* error);

FramePeriodStatistics SummarizeFramePeriods(
    const std::vector<FrameLogSample>& samples,
    uint64_t hitch_threshold_us = kFrameLogHitchThresholdUs);
// "session frames=N period_mean_us=N period_p95_us=N period_p99_us=N
//  period_low1_us=N period_max_us=N hitches=N hitch_threshold_us=N" and, when
// the period statistics carry GPU frames, " gpu_frames=N gpu_mean_us=N
// gpu_p95_us=N gpu_max_us=N" after it (schema v3, issue #757).
std::string FormatFrameLogSessionSummary(const FramePeriodStatistics& period);

// The switch is exact "1"; absent, empty or any other value leaves the log off.
bool FrameLogSwitchOn(const char* value) noexcept;

// Issue #1000: the lock-free 64-frame CPU frame-gap flight recorder.
//
// A class B switch (`BLACKWALL_CPU_FLIGHT_RECORDER`, exact "1", off by default)
// arms a fixed 64-frame atomic ring that records per-frame timestamps, frame
// gaps and pre-submit gaps on the frame hot path without allocating. With the
// switch off every hot-path call is one relaxed atomic load and a return. When
// a frame gap exceeds 33.5 ms or a pre-submit gap exceeds 20 ms, and the
// cooldown window has elapsed, the ring is copied into a two-slot lock-free
// mailbox and a background formatter thread turns the snapshot into one bounded
// text block. A snapshot held back by the cooldown or by a full mailbox is
// counted and dropped, never queued without a bound. Nothing here names a
// title, a package or a capture.
inline constexpr char kCpuFlightRecorderSwitchName[] = "BLACKWALL_CPU_FLIGHT_RECORDER";
inline constexpr std::size_t kCpuFlightRecorderRingFrames = 64;
inline constexpr uint64_t kCpuFlightRecorderFrameGapThresholdUs = 33500;    // 33.5 ms
inline constexpr uint64_t kCpuFlightRecorderPreSubmitGapThresholdUs = 20000;  // 20 ms
inline constexpr uint64_t kCpuFlightRecorderCooldownMs = 1000;
inline constexpr std::size_t kCpuFlightRecorderMailboxSlots = 2;

struct CpuFlightFrame {
    uint64_t frame = 0;
    uint64_t timestamp_us = 0;
    uint64_t frame_gap_us = 0;
    uint64_t pre_submit_gap_us = 0;
};

// One snapshot of the 64-frame ring, oldest frame first.
struct CpuFlightSnapshot {
    uint64_t sequence = 0;
    uint64_t trigger_frame = 0;
    uint64_t trigger_frame_gap_us = 0;
    uint64_t trigger_pre_submit_gap_us = 0;
    bool frame_gap_exceeded = false;
    bool pre_submit_gap_exceeded = false;
    bool armed_snapshot = false;  // true for an explicit arm, false for a gap trigger
    uint32_t count = 0;
    std::array<CpuFlightFrame, kCpuFlightRecorderRingFrames> frames{};
};

// The switch is exact "1"; absent, empty or any other value leaves it off.
bool CpuFlightRecorderSwitchOn(const char* value) noexcept;

// The bounded snapshot text: one `[Blackwall][cpu-flight]` header line and one
// line per recorded frame, oldest first.
std::string FormatCpuFlightSnapshot(const CpuFlightSnapshot& snapshot);

class CpuFlightRecorder {
public:
    // Microseconds on a monotonic clock.
    using ClockFn = std::function<uint64_t()>;
    // Where the background formatter thread sends a formatted snapshot.
    using SinkFn = std::function<void(const std::string&)>;

    struct Config {
        uint64_t frame_gap_threshold_us = kCpuFlightRecorderFrameGapThresholdUs;
        uint64_t pre_submit_gap_threshold_us = kCpuFlightRecorderPreSubmitGapThresholdUs;
        uint64_t cooldown_us = kCpuFlightRecorderCooldownMs * 1000;
    };

    CpuFlightRecorder();
    explicit CpuFlightRecorder(Config config);
    ~CpuFlightRecorder();
    CpuFlightRecorder(const CpuFlightRecorder&) = delete;
    CpuFlightRecorder& operator=(const CpuFlightRecorder&) = delete;

    // Starts the background formatter thread. Idempotent.
    void Start();
    void Stop();

    void SetClock(ClockFn clock);
    // The default sink writes one snapshot block to stderr.
    void SetSink(SinkFn sink);

    // The frame hot path. Zero heap allocations: one slot write in the fixed
    // ring and, only when a gap threshold and the cooldown both allow it, a
    // fixed-size copy into the two-slot mailbox. A short copy spinlock
    // serializes ring writes, SetClock and snapshots across producer threads.
    void RecordFrame(uint64_t frame, uint64_t frame_gap_us,
                     uint64_t pre_submit_gap_us) noexcept;
    // Takes an explicit snapshot now, bypassing the gap thresholds; the cooldown
    // still applies unless `ignore_cooldown` is true.
    void TriggerSnapshot(bool ignore_cooldown) noexcept;

    // Snapshots handed to the formatter thread, and gap triggers held back by
    // the cooldown or a full mailbox.
    uint64_t snapshot_count() const noexcept;
    uint64_t suppressed_count() const noexcept;

    // The process-wide recorder, or nullptr with the switch off. Built once and
    // started from the environment.
    static CpuFlightRecorder* FromEnvironment();

private:
    struct State;
    std::unique_ptr<State> state_;
};

// The process-wide arming flag, resolved from the environment once. With the
// switch off a hot-path call is one relaxed atomic load and a return.
std::atomic<bool>& CpuFlightRecorderArmedFlag() noexcept;
inline bool CpuFlightRecorderArmed() noexcept {
    return CpuFlightRecorderArmedFlag().load(std::memory_order_relaxed);
}
// Frame hot path: one relaxed atomic load when the switch is off.
inline void CpuFlightNoteFrame(uint64_t frame, uint64_t frame_gap_us,
                               uint64_t pre_submit_gap_us) noexcept {
    if (!CpuFlightRecorderArmed()) return;
    if (CpuFlightRecorder* recorder = CpuFlightRecorder::FromEnvironment()) {
        recorder->RecordFrame(frame, frame_gap_us, pre_submit_gap_us);
    }
}

// The writer opens the file, writes the header line and appends one line per
// record. It is a plain std::FILE so the same code writes the log on every host.
// A failed header write leaves the writer closed; a failed record write closes
// it and reports the failure once on stderr instead of losing records silently.
// Closing the writer appends the per-session frame-period summary line (schema
// v2), so a process that exits normally ends its log with the session totals.
class FrameLogWriter {
public:
    // Issue #934: when the late session update hook (frame_log_session.h) has
    // recorded the swap-chain extent and selected adapter, the writer emits one
    // `#session_update` comment line beside the session metadata line: right
    // after the session line when the update is already known at open, or
    // before the next frame record or the close records when it arrives later.
    // A log written without a session metadata line carries no update line, so
    // a gate-off boot stays byte-identical.
    explicit FrameLogWriter(const std::string& path,
                            const FrameLogSessionMetadata& metadata = FrameLogSessionMetadata{});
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
    void EmitSessionUpdateIfPending();

    std::FILE* file_ = nullptr;
    bool opened_ = false;
    bool failed_ = false;
    bool finished_ = false;
    bool has_session_line_ = false;
    bool update_written_ = false;
    // Records written, for the session summary and the verdict the close
    // appends.
    std::vector<FrameLogSample> samples_;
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
    // GPU duration thresholds (issue #855). The GPU series is over the records
    // that carried `gpu_us` only. A GPU budget is evaluated only when both logs
    // carry GPU time; when either log carries none the GPU rows are reported as
    // not compared with a named reason and no violation is raised, so a log
    // without GPU time never passes the GPU gate silently. `check_gpu_p95` is
    // the one-sided regression budget on the GPU p95 delta, like the frame
    // period budget above. `gpu_hitch_threshold_us`, when set, counts a record
    // whose `gpu_us` is strictly above the threshold as a GPU hitch.
    bool check_gpu_p95 = false;
    int64_t max_gpu_p95_delta_us = 0;
    std::optional<uint64_t> gpu_hitch_threshold_us;
};

struct FrameLogComparison {
    FrameLogStatistics baseline;
    FrameLogStatistics candidate;
    // Frame-period statistics of each log over `cpu_us + gpu_wait_us`, with the
    // hitch threshold the options name.
    FramePeriodStatistics baseline_period;
    FramePeriodStatistics candidate_period;
    // Bottleneck verdicts (#645) recomputed from each log's records; the tool
    // replaces either with the log's recorded verdict when it carries one.
    BottleneckVerdict baseline_verdict;
    BottleneckVerdict candidate_verdict;
    // Issue #855: the GPU comparison rows. `gpu_compared` is true only when
    // both logs carry `gpu_us` records, so the GPU p95 delta and the GPU hitch
    // counts exist; when it is false, `gpu_not_compared_reason` names the side
    // that carried no GPU time and no GPU budget is evaluated.
    bool gpu_compared = false;
    std::string gpu_not_compared_reason;
    // GPU hitches per log (records whose `gpu_us` is strictly above the
    // requested threshold); both stay zero when no threshold is set.
    size_t baseline_gpu_hitches = 0;
    size_t candidate_gpu_hitches = 0;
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
