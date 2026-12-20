// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/shader_heap.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <string>

namespace blackwall::gpu {
namespace {

// Rounds the headroom and saturates instead of wrapping: a ceiling near the top
// of the range must stay a ceiling.
std::uint64_t AddHeadroom(std::uint64_t limit_bytes, double headroom_bytes) noexcept {
    const auto whole = static_cast<std::uint64_t>(headroom_bytes + 0.5);
    if (limit_bytes > std::numeric_limits<std::uint64_t>::max() - whole) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return limit_bytes + whole;
}

std::uint64_t BytesInUse(const ShaderHeapCounters& counters) noexcept {
    return counters.bytes_built >= counters.bytes_freed ? counters.bytes_built - counters.bytes_freed
                                                        : 0;
}

// One line, one refusal, every number the task asks for. The name comes first so
// a reader that only greps for it still finds the numbers after it.
std::string RefusalLine(const ShaderHeapAdmission& admission) {
    std::string line(kShaderHeapRefusalName);
    line += " limit_bytes=";
    line += std::to_string(admission.limit_bytes);
    line += " built_bytes=";
    line += std::to_string(admission.built_bytes);
    line += " free_bytes=";
    line += std::to_string(admission.free_bytes);
    line += " peak_bytes=";
    line += std::to_string(admission.peak_bytes);
    line += " requested_bytes=";
    line += std::to_string(admission.requested_bytes);
    return line;
}

}  // namespace

bool ShaderHeapCeilingSwitchIsOn(const char* value) { return value != nullptr && value[0] == '1'; }

std::uint64_t ShaderHeapLimitFromValue(const char* value) {
    if (value == nullptr || value[0] == '\0') {
        return kDefaultShaderHeapLimitBytes;
    }
    // Plain digits only: a limit is a count of bytes, so a sign, a space or a
    // suffix is not a limit and is treated the same way an absent one is.
    std::uint64_t limit = 0;
    for (const char* digit = value; *digit != '\0'; ++digit) {
        if (*digit < '0' || *digit > '9') {
            return kDefaultShaderHeapLimitBytes;
        }
        const auto value_of_digit = static_cast<std::uint64_t>(*digit - '0');
        if (limit > (std::numeric_limits<std::uint64_t>::max() - value_of_digit) / 10) {
            return kDefaultShaderHeapLimitBytes;
        }
        limit = limit * 10 + value_of_digit;
    }
    return limit == 0 ? kDefaultShaderHeapLimitBytes : limit;
}

void PublishShaderHeapCeilingSwitch(const ShaderHeapCeiling& ceiling) {
    const std::string name(kShaderHeapCeilingEnvVar);
    const std::string limit_name(kShaderHeapLimitEnvVar);
    const std::string limit(std::to_string(ceiling.limit_bytes));
#if defined(_WIN32)
    _putenv_s(name.c_str(), "1");
    _putenv_s(limit_name.c_str(), limit.c_str());
#else
    setenv(name.c_str(), "1", 1);
    setenv(limit_name.c_str(), limit.c_str(), 1);
#endif
}

std::uint64_t ShaderHeapCeiling::EffectiveLimit(std::uint64_t largest_shader_bytes) const noexcept {
    const double fraction = std::clamp(headroom_fraction, 0.0, 1.0);
    const double headroom = fraction * static_cast<double>(largest_shader_bytes);
    const std::uint64_t grown = AddHeadroom(limit_bytes, headroom);
    return std::max(grown, floor_bytes);
}

ShaderHeap::ShaderHeap(ShaderHeapCeiling ceiling) : ceiling_(ceiling) {}

std::uint64_t ShaderHeap::effective_limit() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ceiling_.EffectiveLimit(largest_shader_bytes_);
}

ShaderHeapAdmission ShaderHeap::Admit(std::uint64_t bytecode_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);

    const std::uint64_t limit = ceiling_.EffectiveLimit(largest_shader_bytes_);
    const std::uint64_t built = BytesInUse(counters_);

    ShaderHeapAdmission admission;
    admission.limit_bytes = limit;
    admission.requested_bytes = bytecode_bytes;
    admission.built_bytes = built;
    admission.free_bytes = limit > built ? limit - built : 0;
    admission.peak_bytes = counters_.peak_bytes;

    if (bytecode_bytes > admission.free_bytes) {
        // The refusal changes nothing about the budget: no bytes are reserved,
        // and the shaders already built stay valid.
        admission.admitted = false;
        admission.refusal = std::string(kShaderHeapRefusalName);
        admission.log_line = RefusalLine(admission);
        ++counters_.refusals;
        ++frame_.refusals;
        refusal_log_.push_back(admission.log_line);
        return admission;
    }

    admission.admitted = true;
    counters_.bytes_built += bytecode_bytes;
    ++counters_.shaders_built;
    counters_.bytes_in_use = BytesInUse(counters_);
    counters_.peak_bytes = std::max(counters_.peak_bytes, counters_.bytes_in_use);
    largest_shader_bytes_ = std::max(largest_shader_bytes_, bytecode_bytes);

    frame_.bytes_built += bytecode_bytes;
    ++frame_.shaders_built;
    frame_.bytes_in_use = counters_.bytes_in_use;
    frame_.peak_bytes = std::max(frame_.peak_bytes, counters_.bytes_in_use);
    return admission;
}

void ShaderHeap::Release(std::uint64_t bytecode_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);

    const std::uint64_t in_use = BytesInUse(counters_);
    const std::uint64_t freed = std::min(bytecode_bytes, in_use);
    if (freed == 0) {
        return;
    }
    counters_.bytes_freed += freed;
    counters_.bytes_in_use = BytesInUse(counters_);

    frame_.bytes_freed += freed;
    frame_.bytes_in_use = counters_.bytes_in_use;
}

ShaderHeapCounters ShaderHeap::Counters() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ShaderHeapCounters counters = counters_;
    counters.bytes_in_use = BytesInUse(counters);
    return counters;
}

ShaderHeapCounters ShaderHeap::EndFrame() {
    std::lock_guard<std::mutex> lock(mutex_);

    ShaderHeapCounters window = frame_;
    window.bytes_in_use = BytesInUse(counters_);
    frame_ = ShaderHeapCounters{};
    frame_.bytes_in_use = window.bytes_in_use;
    return window;
}

std::vector<std::string> ShaderHeap::RefusalLog() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return refusal_log_;
}

Status CompileShader(ShaderHeap& heap, std::uint64_t bytecode_bytes,
                     const ShaderDriverCompile& compile) {
    // No retry: a compile the driver failed simply gives its bytes back.
    return CompileShaderWithRetry(heap, bytecode_bytes, compile, []() { return false; });
}

Status CompileShaderWithRetry(ShaderHeap& heap, std::uint64_t bytecode_bytes,
                              const ShaderDriverCompile& compile,
                              const ShaderDriverRetry& retry) {
    const ShaderHeapAdmission admission = heap.Admit(bytecode_bytes);
    if (admission.refused()) {
        // The driver is not called: a refused compile starts nothing, and the
        // refusal is the whole answer. The retry is not offered either, so no
        // second attempt can build a state the ceiling did not admit.
        return Status::Error(StatusCode::ShaderError, admission.log_line);
    }

    const Status status = compile(bytecode_bytes);
    if (status.ok()) {
        return status;
    }
    // The ceiling admitted the compile and the driver built nothing. The
    // reservation stays held across the retry: a state the retry builds is a
    // state that exists, and its bytes are the reservation this compile took.
    if (retry()) {
        return Status::Ok();
    }
    // Neither the compile nor the retry built anything, so the reservation
    // goes back: the budget tracks shaders that exist, not compiles that were
    // attempted. The driver's own failure stays the answer.
    heap.Release(bytecode_bytes);
    return status;
}

}  // namespace blackwall::gpu
