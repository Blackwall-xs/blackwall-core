// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// N7 - the driver shader heap has a ceiling, and crossing it is a named failure.
//
// N3 translates shaders and has no budget. A title with enough pipelines would
// run the driver out of shader memory, the device would leave, and the runner
// would see a lost device instead of a decision it can report. This component
// puts one number in front of the compile: the ceiling, in bytes, is checked
// before the driver is asked for anything, and a compile that would cross it is
// refused as `shader-heap-exhausted` with the limit, the bytes built, the bytes
// free and the peak. Shaders already built stay valid, and the title sees the
// refusal rather than a device that stopped answering.
//
// The ceiling is ours, not the driver's. Nothing here measures the driver's
// real shader heap, and the two are deliberately not conflated: the driver may
// have more room than this ceiling or less, and this component claims nothing
// about which. The number exists so that running out is a decision with a name,
// a limit and a count, taken here instead of inside the driver.
//
// No title data is read, and no value in this header comes from a title.
//
// The ceiling is off until a run asks for it. `kShaderHeapCeilingEnabledByDefault`
// is the switch, written once here; the runner carries it in
// `EmulatorConfig::enable_shader_heap_ceiling` and publishes it in the process
// environment for the shim, which has its own copy of this library and no view
// of the runner's configuration. With the switch off this file does nothing at
// all: no compile is admitted, no byte is counted and no line is written.

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall::gpu {

// The name every refusal carries. A log reader matches this string, so it is
// written once here and spelled nowhere else.
inline constexpr std::string_view kShaderHeapRefusalName = "shader-heap-exhausted";

// The switch, and its default: off.
//
// The ceiling is a class B change, so it is armed only when a run asks for it.
// With the switch off nothing is admitted, nothing is released, no byte is
// counted against the ceiling and no refusal line is written: the compile is
// the driver call it would have been. This constant is the only place the
// default is written down, so `EmulatorConfig` and the shim read the same one.
inline constexpr bool kShaderHeapCeilingEnabledByDefault = false;

// How the switch reaches a module that cannot read the runner's configuration.
//
// A shim is a DLL and carries its own copy of this library, so it never sees the
// `EmulatorConfig` the runner parsed. The runner publishes the same switch in the
// process environment before any title or shim is loaded, and the shim reads it
// with the parser below. `"1"` turns the ceiling on; anything else, including an
// unset variable, leaves it off.
inline constexpr std::string_view kShaderHeapCeilingEnvVar = "BLACKWALL_SHADER_HEAP_CEILING";

// The limit, in bytes, published beside the switch. A run that configures a limit
// other than the default has to say so across the module boundary too, or the
// shim would apply the default and call it the configured one. The floor and the
// headroom fraction stay at the values in this header and do not cross yet.
inline constexpr std::string_view kShaderHeapLimitEnvVar = "BLACKWALL_SHADER_HEAP_LIMIT_BYTES";

// The environment spelling of the switch, as a value a test can pin.
//
// `value` is what the environment holds, or nullptr when it is unset. Only "1"
// arms the ceiling, which is what the other off-by-default switches in this tree
// read too; a value that is not "1" is not an error and stays off.
bool ShaderHeapCeilingSwitchIsOn(const char* value);

// The limit a published value names. A value that is absent, empty, not a plain
// decimal number or zero is not a limit and leaves the header default in place,
// because a ceiling of no bytes would refuse every compile.
std::uint64_t ShaderHeapLimitFromValue(const char* value);

// The ceiling's defaults, in the one place the ceiling is defined.
//
// 64 MiB is room for a large title's worth of pipelines at the sizes the
// runner builds today, small enough that a title which never frees anything
// meets the ceiling inside a run rather than after the device is gone.
inline constexpr std::uint64_t kDefaultShaderHeapLimitBytes = 64ull * 1024 * 1024;
// The smallest ceiling the runner will apply. A configuration that names less
// than this gets this: a ceiling below one program's worth of bytes refuses
// every compile, and would hide a configuration mistake behind a refusal that
// looks like exhaustion.
inline constexpr std::uint64_t kDefaultShaderHeapFloorBytes = 8ull * 1024 * 1024;
// Headroom kept over the largest shader built so far, as a fraction of it. A
// title's biggest program is the one that decides whether its next build fits;
// growing the ceiling by a slice of that keeps a growing set of pipelines from
// being refused at a number that one program already nearly reached.
inline constexpr double kDefaultShaderHeapHeadroomFraction = 0.125;

// The ceiling, as configured. `EffectiveLimit` is the only place the setting
// turns into a number, so the default, the floor and the headroom are read
// together and cannot drift apart.
struct ShaderHeapCeiling {
    // The configured limit, before the floor and the headroom are applied.
    std::uint64_t limit_bytes = kDefaultShaderHeapLimitBytes;
    // The ceiling is never applied below this.
    std::uint64_t floor_bytes = kDefaultShaderHeapFloorBytes;
    // Headroom over the largest shader built so far, clamped to [0, 1].
    double headroom_fraction = kDefaultShaderHeapHeadroomFraction;

    // max(floor, limit + headroom * largest shader built so far).
    std::uint64_t EffectiveLimit(std::uint64_t largest_shader_bytes) const noexcept;
};

// Writes the switch and the limit into this process's environment, where a module
// that cannot see the runner's configuration reads them. The runner calls this
// once, from `--shader-heap-ceiling`, before the package is opened and before any
// shim is loaded; nothing else writes either variable. It exists here rather than
// in the runner so that the values published and the values read are one pair a
// test can check.
void PublishShaderHeapCeilingSwitch(const ShaderHeapCeiling& ceiling);

// The counters, both all-time and per frame. Bytes are gross: `bytes_built`
// never goes down, `bytes_freed` counts every byte handed back (a shader
// destroyed, or a driver call that failed and gave the reservation back), and
// `bytes_in_use` is the difference.
struct ShaderHeapCounters {
    std::uint64_t shaders_built = 0;
    std::uint64_t bytes_built = 0;
    std::uint64_t bytes_freed = 0;
    std::uint64_t bytes_in_use = 0;  // built - freed
    std::uint64_t peak_bytes = 0;    // highest bytes_in_use seen
    std::uint64_t refusals = 0;
};

// The answer of the check, with every number the refusal names.
struct ShaderHeapAdmission {
    bool admitted = false;
    // True when the compile was refused; `refusal` then holds the name above.
    bool refused() const noexcept { return !admitted; }
    std::string refusal;  // empty when admitted
    std::uint64_t limit_bytes = 0;
    std::uint64_t requested_bytes = 0;
    std::uint64_t built_bytes = 0;  // bytes in use at the check
    std::uint64_t free_bytes = 0;   // limit - built, never negative
    std::uint64_t peak_bytes = 0;
    // The line to print: filled on a refusal, empty when admitted.
    std::string log_line;
};

// One budget over the driver's shader heap.
//
// The compile path is three steps, in this order:
//   1. `Admit(bytes)` - the check. Before it, the driver has not been called.
//   2. the driver call itself.
//   3. `Release(bytes)` - only for a compile the driver failed, or for a shader
//      that later goes away. Admission reserves the bytes, so concurrent
//      compiles cannot each read the same free room.
class ShaderHeap {
public:
    explicit ShaderHeap(ShaderHeapCeiling ceiling = {});

    const ShaderHeapCeiling& ceiling() const noexcept { return ceiling_; }

    // The ceiling in force right now, given the largest shader built so far.
    std::uint64_t effective_limit() const;

    // The check. On a refusal nothing is reserved: the counters move only
    // `refusals`, and the refusal gets its log line.
    ShaderHeapAdmission Admit(std::uint64_t bytecode_bytes);

    // Gives bytes back: a shader destroyed, or a driver call that failed after
    // admission. Bytes never handed out are ignored rather than underflowed.
    void Release(std::uint64_t bytecode_bytes);

    ShaderHeapCounters Counters() const;

    // Ends a frame: returns what moved since the previous call and starts a new
    // window. `bytes_in_use` and `peak_bytes` in the returned counters are the
    // gauge at the end of the window and the highest value during it.
    ShaderHeapCounters EndFrame();

    // Every refusal line, oldest first, one per refusal.
    std::vector<std::string> RefusalLog() const;

private:
    mutable std::mutex mutex_;
    ShaderHeapCeiling ceiling_;
    ShaderHeapCounters counters_;
    ShaderHeapCounters frame_;
    std::uint64_t largest_shader_bytes_ = 0;
    std::vector<std::string> refusal_log_;
};

// The driver call the ceiling stands in front of: it builds one shader of
// `bytecode_bytes` and says whether it worked. The runner keeps the D3D12 call;
// a test keeps a synthetic allocator.
using ShaderDriverCompile = std::function<Status(std::uint64_t bytecode_bytes)>;

// The retry one admitted compile that built nothing gets: the runtime-coverage
// twin the shim builds when the plain root signature was refused. It answers
// true only when the retry built a state. A compile the ceiling refused never
// reaches the retry, because no driver call was started for it.
using ShaderDriverRetry = std::function<bool()>;

// The compile entry point. Both graphics pipeline entry points and both compute
// pipeline entry points of the runner's D3D12 shim go through here -
// `CreateGraphicsPipelineState` and `CreateComputePipelineState` on the device
// proxy, and the exported `D3D12XboxCreateGraphicsPipelineState` and
// `D3D12XboxCreateComputePipelineState` on a cache miss - so there is one place
// the ceiling is checked and one place a refusal becomes a `Status`.
//
// A refusal returns StatusCode::ShaderError whose message is the refusal line,
// and `compile` is not called at all: a refused compile starts nothing.
Status CompileShader(ShaderHeap& heap, std::uint64_t bytecode_bytes,
                     const ShaderDriverCompile& compile);

// The compile entry point with the twin retry, shared by the graphics and the
// compute pipeline builds. It keeps the order the graphics path established:
//   1. The ceiling is asked first. On a refusal neither `compile` nor `retry`
//      is called and the refusal is the whole answer.
//   2. An admitted compile holds its reservation while the driver builds, and a
//      state the driver built is the answer with its bytes held.
//   3. When the driver built nothing, `retry` runs. A state the retry builds
//      keeps the reservation held against the ceiling, and a retry that built
//      nothing gives the reservation back and leaves the driver's own failure
//      as the answer.
Status CompileShaderWithRetry(ShaderHeap& heap, std::uint64_t bytecode_bytes,
                              const ShaderDriverCompile& compile,
                              const ShaderDriverRetry& retry);

}  // namespace blackwall::gpu
