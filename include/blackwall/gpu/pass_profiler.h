// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Stage F78: the per-queue GPU timestamp pass profiler.
//
// The decoded PIX3 markers name a title's passes; this half measures them. A
// decoded BeginEvent brackets a pass with two timestamp queries recorded into
// the list the marker arrived on, and the queue the list runs on resolves
// those queries after the submission and turns the tick pairs into the
// per-pass millisecond breakdown a report or the diagnostic dump reads.
//
// The decision layer - which query slots a pass takes, how tick pairs become
// milliseconds, how the passes of a run aggregate per queue and per name - is
// device-free and tested without a device. The live half holds the query
// heap, the readback buffer and the resolve lists one host device owns, one
// resolve list per command-list type that records queries (direct and
// compute), behind the `BLACKWALL_PIX3_TIMING=1` switch (off by default), and
// resolves on the queue's own submission path.
//
// One limit is a rule of the host API, not a choice: a copy command list
// records no queries, so a pass bracketed on a COPY queue is journalled by
// name and counted untimed rather than inserted into.
//
// Issue #757: the same timestamp machinery carries the optional per-frame GPU
// execution time the frame log records as `gpu_us`. One bounded pair (two
// query slots, one frame in flight) brackets the frame; the tick pair becomes
// integer microseconds in the device-free FrameGpuTimestampPair, unit-tested
// with injected ticks, and the present path reads it behind the class B switch
// `BLACKWALL_FRAME_LOG_GPU_US`.
namespace blackwall::gpu::passes {

enum class QueueKind : uint8_t {
    Direct,
    Compute,
    Copy,
    Unknown,
};

const char* QueueKindName(QueueKind kind);

// The query slot a pass did not get: the heap was full, or the list kind the
// pass arrived on records no queries. The pass is still journalled by name.
inline constexpr uint32_t kNoQuerySlot = 0xFFFFFFFFu;

// One bracketed pass, from the list that recorded it. The slots name two
// timestamp queries; `kNoQuerySlot` on either side means the pass ran untimed.
struct PassInterval {
    std::string name;
    uint32_t begin_slot = kNoQuerySlot;
    uint32_t end_slot = kNoQuerySlot;
};

// The two query slots one pass brackets. A pair is allocated whole, so a
// begin and its end never land on different sides of a refuse.
struct SlotPair {
    uint32_t begin = kNoQuerySlot;
    uint32_t end = kNoQuerySlot;
};

// The query-slot ring. One timestamp query per bracket edge, two per pass,
// against the fixed capacity the device's query heap was created with; a
// resolved pass returns its pair, so a run that labels the same four passes
// every frame keeps fitting the same heap. Allocation is a free list over
// pairs, so passes that complete out of order return their slots cleanly.
class SlotRing {
public:
    explicit SlotRing(uint32_t query_capacity);
    bool Allocate(SlotPair* out);  // false when fewer than two slots are free
    void Release(const SlotPair& pair);
    uint32_t capacity() const { return capacity_; }
    uint32_t used_queries() const { return used_; }
    uint32_t allocated_pairs() const { return allocated_; }

private:
    uint32_t capacity_ = 0;
    uint32_t used_ = 0;
    uint32_t allocated_ = 0;
    std::vector<bool> pair_free_;
};

// One list's passes: the stack of opens since the list was last submitted and
// the closed intervals the next submission adopts. Kept by the profiler,
// keyed by the list, so the shim's list proxy carries one pointer.
class ListPassJournal {
public:
    // Opens a pass. Returns the slots to record EndQuery into, or nullopt
    // when the ring is out of room - the pass is then untimed and the
    // refusal is counted by the caller.
    std::optional<SlotPair> BeginPass(const std::string& name, SlotRing* ring);
    // Opens a pass whose pair the caller already allocated (the live path:
    // the profiler's BeginTimedPass allocated it against the device's heap).
    void BeginPassWithSlots(const std::string& name, const SlotPair& pair);
    // Closes the innermost open pass and answers it. nullopt when nothing
    // was open, which is an EndEvent the list never began; the refusal is
    // counted either way.
    std::optional<PassInterval> ClosePass();
    bool HasOpen() const { return !open_.empty(); }
    size_t opened_total() const { return opened_total_; }
    size_t unbalanced_total() const { return unbalanced_total_; }
    // The closed intervals since the last take. The open ones stay open: a
    // list submitted with a pass still running has the pass end in a later
    // list, and the pair resolves when it does.
    std::vector<PassInterval> TakeClosed();
    bool Empty() const { return open_.empty() && closed_.empty(); }

private:
    struct OpenPass {
        std::string name;
        uint32_t begin_slot;
        uint32_t end_slot;
    };
    std::vector<OpenPass> open_;
    std::vector<PassInterval> closed_;
    size_t opened_total_ = 0;
    size_t unbalanced_total_ = 0;
};

// One resolved pass: the ticks the GPU answered and the milliseconds they
// mean. An untimed pass keeps its name and queue so the breakdown never
// silently drops the passes the heap could not hold.
struct ResolvedPass {
    std::string name;
    QueueKind queue = QueueKind::Unknown;
    uint64_t begin_ticks = 0;
    uint64_t end_ticks = 0;
    double duration_ms = 0.0;
    bool timed = false;
};

// Tick pairs to milliseconds. `slot_values` holds one timestamp per query
// slot, as the resolve read it back; a pair whose values did not come back,
// or whose end is before its begin (the GPU's disjoint answer), is reported
// untimed and counted, never dropped and never reported as a negative time.
// A zero frequency is a refusal: without the queue's own frequency the ticks
// mean nothing.
struct ResolveOutcome {
    std::vector<ResolvedPass> passes;
    uint32_t untimed = 0;
    bool refused = false;
    std::string refusal;
};
ResolveOutcome ResolvePassTimings(const std::vector<PassInterval>& intervals,
                                  const uint64_t* slot_values, size_t slot_count,
                                  uint64_t frequency_hz);

// Issue #757: the per-frame GPU execution time pair. The bound is two query
// slots (one pair, one frame in flight), the capacity of the ring the pair
// takes its slots from; a frame that spans kFrameGpuMaxUs microseconds or more
// is refused as untimed rather than reported as a fabricated duration.
inline constexpr uint32_t kFrameGpuQueryCapacity = 2;
inline constexpr uint64_t kFrameGpuMaxUs = 10000000;  // 10 s

// One injected tick reading and the queue frequency it is in, so the tick path
// is exercised with no D3D12 device in the process.
struct FrameGpuTicks {
    uint64_t ticks = 0;
    uint64_t frequency_hz = 0;
};

// Tick pair to integer microseconds (rounded down). Refuses a zero frequency,
// an end that does not advance past its begin (a disjoint GPU answer) and a
// span at or over kFrameGpuMaxUs; a refusal is nullopt, never a negative or a
// clamped duration.
std::optional<uint64_t> ResolveFrameGpuUs(uint64_t begin_ticks, uint64_t end_ticks,
                                          uint64_t frequency_hz);

// The bounded per-frame pair. Begin takes the one pair of the two-slot ring
// and stores the frame's begin tick; a second Begin before End is refused and
// leaves the open pair untouched. End resolves the pair, always returns its
// slots to the ring and answers the GPU microseconds, or nullopt as untimed
// (not open, frequency changed between the ticks, or ResolveFrameGpuUs
// refused). Never allocates and never grows.
class FrameGpuTimestampPair {
public:
    bool Begin(const FrameGpuTicks& tick);
    std::optional<uint64_t> End(const FrameGpuTicks& tick);
    bool open() const { return open_; }
    uint32_t used_queries() const { return ring_.used_queries(); }

private:
    SlotRing ring_{kFrameGpuQueryCapacity};
    bool open_ = false;
    SlotPair pair_{};
    FrameGpuTicks begin_{};
};

// Issue #922: the live frame GPU timestamp tick adapter. The present pacer
// samples its tick source twice per frame, at the frame origin and when the
// frame closes. A D3D12 queue cannot answer a timestamp pair in the frame that
// recorded it without making the present path wait on the GPU, so the adapter
// answers the pair the previous frame recorded, once that submission's fence
// has passed: one frame of lag, no stall. FrameGpuTimestampPair owns the
// frequency, disjoint and span-over-ceiling refusals; a refused or unavailable
// pair answers false, leaves the frame with no gpu_us and is counted.
//
// The queue half is a port. The shim implements one bounded two-slot D3D12
// timestamp query heap, its readback buffer, a fence and the timestamp command
// lists behind it, and a device-free test injects its own query results.
struct FrameGpuQueryResult {
    bool available = false;
    FrameGpuTicks begin{};
    FrameGpuTicks end{};
};

class FrameGpuQueryPort {
public:
    virtual ~FrameGpuQueryPort() = default;
    // Polls the previous frame's submission without blocking. Answers true and
    // fills `out` when its fence passed and the readback answered both values;
    // answers false and leaves the pair pending while the GPU has not finished,
    // and answers false with the pair cleared when no pair exists.
    virtual bool TryReadPrevious(FrameGpuQueryResult* out) = 0;
    // Records the frame's begin timestamp at the head of its submissions; false
    // when no pair can be recorded (no timestamp support, a previous pair still
    // in flight, or a host refusal).
    virtual bool RecordBegin() = 0;
    // Records the frame's end timestamp after the frame's submissions and
    // closes the pair. A no-op when RecordBegin did not start a pair.
    virtual void RecordEnd() = 0;
};

class FrameGpuTickAdapter {
public:
    // The frame origin sample: polls the previous pair, records the new frame's
    // begin timestamp and answers the previous pair's begin tick when it is
    // complete and accepted by the bounded pair.
    bool SampleBegin(FrameGpuQueryPort* port, FrameGpuTicks* out);
    // The frame close sample: records the new frame's end timestamp and answers
    // the pending pair's end tick.
    bool SampleEnd(FrameGpuQueryPort* port, FrameGpuTicks* out);
    uint64_t resolved_total() const { return resolved_total_; }
    uint64_t refused_total() const { return refused_total_; }
    bool pending() const { return has_pending_; }

private:
    FrameGpuTimestampPair pair_;
    FrameGpuTicks begin_{};
    FrameGpuTicks end_{};
    bool has_pending_ = false;
    uint64_t resolved_total_ = 0;
    uint64_t refused_total_ = 0;
};

// The run's totals, per queue and per pass name, from the resolved passes.
struct QueueAggregate {
    QueueKind queue = QueueKind::Unknown;
    uint32_t pass_count = 0;
    uint32_t timed_count = 0;
    double total_ms = 0.0;
    double max_ms = 0.0;
};
struct NameAggregate {
    std::string name;
    uint32_t count = 0;
    double total_ms = 0.0;
};
struct FrameSummary {
    std::vector<QueueAggregate> queues;   // ordered Direct, Compute, Copy, Unknown
    std::vector<NameAggregate> passes;    // by total time, longest first
    double total_ms = 0.0;
    uint32_t untimed_count = 0;
};
FrameSummary AggregatePasses(const std::vector<ResolvedPass>& passes);

// The dumps. The text form is the block a log or crash report carries; the
// JSON form is the machine-readable one a tool consumes. Both end without a
// trailing newline.
std::string FormatPassTimingsText(const FrameSummary& summary,
                                  const std::vector<ResolvedPass>& passes);
std::string FormatPassTimingsJson(const FrameSummary& summary,
                                  const std::vector<ResolvedPass>& passes);

// The live half. The profiler holds one query heap, one readback buffer and
// one fence per host device, plus one resolve list per command-list type that
// records queries, created the first time a timed pass asks for them, and
// resolves through the command list made to match the queue kind the
// submission ran on. `void*` keeps this header free of d3d12.h so the
// device-free half tests anywhere; the live half is Windows-only and its
// arguments are the COM pointers the shim already holds.
class GpuPassProfiler {
public:
    static GpuPassProfiler& Global();

    GpuPassProfiler();
    ~GpuPassProfiler();
    GpuPassProfiler(const GpuPassProfiler&) = delete;
    GpuPassProfiler& operator=(const GpuPassProfiler&) = delete;

    void AttachDevice(const void* device_key, void* id3d12_device);
    void DetachDevice(const void* device_key);

    // The list half. `BeginTimedPass` allocates the pair against the device's
    // heap and answers it; the caller records the EndQuery calls and journalls
    // the interval through the list's own journal (`BeginPassWithSlots`). A
    // pass whose list kind records no queries, or whose heap is full, answers
    // kNoQuerySlot and is journalled untimed by the caller.
    SlotPair BeginTimedPass(const void* device_key, const std::string& name, bool list_takes_queries);
    // The query heap the device's pairs name, as the `ID3D12QueryHeap*` the
    // caller records EndQuery into; null when the device has none. `void*`
    // keeps this header free of d3d12.h like the rest of the class.
    void* QueryHeapFor(const void* device_key);
    ListPassJournal* JournalFor(const void* list_key);
    void DropJournal(const void* list_key);

    // The queue half: adopt the intervals the submission carried, resolve
    // their queries on this queue at the queue's own timestamp frequency,
    // aggregate the answer and dump it where the run asked for one.
    void AdoptAndResolve(const void* device_key, void* id3d12_queue, QueueKind kind,
                         uint64_t frequency_hz, std::vector<PassInterval> intervals);
    FrameSummary TakeSummary();

private:
    struct Impl;
    Impl* impl_ = nullptr;  // own type in the .cpp; no d3d12 types here
};

}  // namespace blackwall::gpu::passes
