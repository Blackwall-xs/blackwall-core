// N7 - shader-heap ceiling test. A synthetic allocator stands in for the driver,
// so the ceiling is proven without a device and without any title data.
#include "sx_check.h"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "blackwall/core/config.h"
#include "blackwall/gpu/shader_heap.h"

using namespace blackwall;
using namespace blackwall::gpu;

namespace {

constexpr std::uint64_t kMib = 1024ull * 1024ull;
constexpr std::uint64_t kKib = 1024ull;

// The synthetic allocator: it behaves like a driver's shader heap that always
// has room, so the ceiling is the only thing that can refuse. Every call is
// counted, which is how the test proves a refused compile never reaches it.
class SyntheticShaderHeap {
public:
    explicit SyntheticShaderHeap(std::uint64_t capacity_bytes) : capacity_bytes_(capacity_bytes) {}

    Status Build(std::uint64_t bytecode_bytes) {
        ++calls_;
        if (used_bytes_ + bytecode_bytes > capacity_bytes_) {
            ++failures_;
            return Status::Error(StatusCode::DeviceError, "synthetic shader heap is full");
        }
        used_bytes_ += bytecode_bytes;
        peak_bytes_ = used_bytes_ > peak_bytes_ ? used_bytes_ : peak_bytes_;
        return Status::Ok();
    }

    std::uint64_t calls() const noexcept { return calls_; }
    std::uint64_t used_bytes() const noexcept { return used_bytes_; }
    std::uint64_t peak_bytes() const noexcept { return peak_bytes_; }
    void Free(std::uint64_t bytecode_bytes) {
        used_bytes_ = bytecode_bytes < used_bytes_ ? used_bytes_ - bytecode_bytes : 0;
    }

private:
    std::uint64_t capacity_bytes_ = 0;
    std::uint64_t used_bytes_ = 0;
    std::uint64_t peak_bytes_ = 0;
    std::uint64_t calls_ = 0;
    std::uint64_t failures_ = 0;
};

// A compile through the ceiling, with the synthetic allocator behind it.
Status CompileThroughHeap(ShaderHeap& heap, SyntheticShaderHeap& driver, std::uint64_t bytes) {
    return CompileShader(heap, bytes, [&driver](std::uint64_t size) { return driver.Build(size); });
}

// One ceiling for the refusal run: the configured limit and the floor are left
// at their defaults, so the arithmetic in the test is the arithmetic a run of
// the runner would use.
ShaderHeapCeiling RunCeiling() {
    ShaderHeapCeiling ceiling;
    ceiling.limit_bytes = 32 * kMib;
    return ceiling;
}

void DefaultsLiveInOnePlace() {
    // The defaults the runner starts from, asserted here as literal numbers so a
    // change to any of the three is a change to this test. The object is not
    // const on purpose: a comparison of two literals is a constant expression,
    // and this test builds under the warnings policy.
    ShaderHeapCeiling ceiling;
    SX_REQUIRE(ceiling.limit_bytes == 64 * kMib);
    SX_REQUIRE(ceiling.floor_bytes == 8 * kMib);
    SX_REQUIRE(ceiling.headroom_fraction == 0.125);

    // The named constants and the default member values are the same number.
    SX_REQUIRE(ceiling.limit_bytes == kDefaultShaderHeapLimitBytes);
    SX_REQUIRE(ceiling.floor_bytes == kDefaultShaderHeapFloorBytes);
    SX_REQUIRE(ceiling.headroom_fraction == kDefaultShaderHeapHeadroomFraction);

    // Nothing built yet: the ceiling is the configured limit and no more.
    SX_REQUIRE(ceiling.EffectiveLimit(0) == 64 * kMib);
    // The floor holds when a configuration names less than it.
    ShaderHeapCeiling tiny;
    tiny.limit_bytes = 1 * kMib;
    SX_REQUIRE(tiny.EffectiveLimit(0) == 8 * kMib);
    // The headroom is a slice of the largest shader built so far.
    SX_REQUIRE(ceiling.EffectiveLimit(16 * kMib) == 64 * kMib + 2 * kMib);

    // The runner's own configuration carries this ceiling and not a second one.
    const EmulatorConfig config;
    SX_REQUIRE(config.shader_heap.limit_bytes == kDefaultShaderHeapLimitBytes);
    SX_REQUIRE(config.shader_heap.floor_bytes == kDefaultShaderHeapFloorBytes);
    SX_REQUIRE(config.shader_heap.headroom_fraction == kDefaultShaderHeapHeadroomFraction);
}

// The run the Outcome records: six programs, then one that does not fit.
void RefusalBeforeTheDriver() {
    ShaderHeap heap(RunCeiling());
    SyntheticShaderHeap driver(1024 * kMib);

    const std::vector<std::uint64_t> sizes = {2 * kMib, 3 * kMib, 5 * kMib,
                                              8 * kMib, 6 * kMib, 9 * kMib};
    for (std::uint64_t bytes : sizes) {
        const Status status = CompileThroughHeap(heap, driver, bytes);
        SX_REQUIRE(status.ok());
    }
    SX_REQUIRE(driver.calls() == sizes.size());

    // 9 MiB was the largest program, so the ceiling is 32 MiB + 1.125 MiB.
    const std::uint64_t expected_limit = 32 * kMib + (9 * kMib) / 8;
    SX_REQUIRE(heap.effective_limit() == expected_limit);

    const std::uint64_t in_use = 33 * kMib;
    const std::uint64_t calls_before = driver.calls();
    const std::uint64_t used_before = driver.used_bytes();

    const Status refused = CompileThroughHeap(heap, driver, 1 * kMib);

    // The refusal is named, and it carries the four numbers.
    SX_REQUIRE(!refused.ok());
    SX_REQUIRE(refused.code == StatusCode::ShaderError);
    const std::string& line = refused.message;
    SX_REQUIRE(line.find(kShaderHeapRefusalName) == 0);
    SX_REQUIRE(line.find("limit_bytes=" + std::to_string(expected_limit)) != std::string::npos);
    SX_REQUIRE(line.find("built_bytes=" + std::to_string(in_use)) != std::string::npos);
    SX_REQUIRE(line.find("free_bytes=" + std::to_string(expected_limit - in_use)) !=
               std::string::npos);
    SX_REQUIRE(line.find("peak_bytes=" + std::to_string(in_use)) != std::string::npos);

    // The refused compile started nothing: the driver was not reached, and the
    // bytes it holds did not move.
    SX_REQUIRE(driver.calls() == calls_before);
    SX_REQUIRE(driver.used_bytes() == used_before);

    // One log line per refusal.
    const std::vector<std::string> log = heap.RefusalLog();
    SX_REQUIRE(log.size() == 1);
    SX_REQUIRE(log.front() == line);

    // The shaders already built stay valid, and the refusal is not sticky: a
    // compile the ceiling has room for still goes through.
    SX_REQUIRE(driver.used_bytes() == in_use);
    SX_REQUIRE(CompileThroughHeap(heap, driver, 128 * kKib).ok());
    SX_REQUIRE(driver.calls() == calls_before + 1);

    // And the next one does not fit, refused again, one more line, driver still
    // not reached for it.
    const std::uint64_t calls_now = driver.calls();
    SX_REQUIRE(!CompileThroughHeap(heap, driver, 1 * kMib).ok());
    SX_REQUIRE(driver.calls() == calls_now);
    SX_REQUIRE(heap.RefusalLog().size() == 2);

    const ShaderHeapCounters counters = heap.Counters();
    SX_REQUIRE(counters.shaders_built == sizes.size() + 1);
    SX_REQUIRE(counters.bytes_built == in_use + 128 * kKib);
    SX_REQUIRE(counters.bytes_freed == 0);
    SX_REQUIRE(counters.bytes_in_use == counters.bytes_built);
    SX_REQUIRE(counters.peak_bytes == in_use + 128 * kKib);
    SX_REQUIRE(counters.refusals == 2);

    std::cout << "[test_shader_heap] refused: " << line << "\n";
    std::cout << "[test_shader_heap] counters: shaders=" << counters.shaders_built
              << " built=" << counters.bytes_built << " freed=" << counters.bytes_freed
              << " peak=" << counters.peak_bytes << " refusals=" << counters.refusals << "\n";
    std::cout << "[test_shader_heap] driver: calls=" << driver.calls()
              << " used=" << driver.used_bytes() << " peak=" << driver.peak_bytes() << "\n";
    std::cout << "[test_shader_heap] headroom left at refusal="
              << (expected_limit - in_use) << " bytes\n";
}

// A single program larger than the whole ceiling is refused with nothing built,
// which is the shape a configuration mistake takes.
void OneProgramLargerThanTheCeiling() {
    ShaderHeap heap(RunCeiling());
    SyntheticShaderHeap driver(1024 * kMib);

    const Status refused = CompileThroughHeap(heap, driver, 40 * kMib);
    SX_REQUIRE(!refused.ok());
    SX_REQUIRE(driver.calls() == 0);
    SX_REQUIRE(driver.used_bytes() == 0);
    SX_REQUIRE(refused.message.find("built_bytes=0") != std::string::npos);
    SX_REQUIRE(refused.message.find("free_bytes=" + std::to_string(32 * kMib)) !=
               std::string::npos);
    SX_REQUIRE(refused.message.find("peak_bytes=0") != std::string::npos);
    SX_REQUIRE(heap.Counters().refusals == 1);
    SX_REQUIRE(heap.RefusalLog().size() == 1);
}

// Bytes handed back come off the budget, so a title that frees a pipeline can
// build another one.
void ReleaseGivesRoomBack() {
    ShaderHeap heap(RunCeiling());
    SyntheticShaderHeap driver(1024 * kMib);

    for (int i = 0; i < 6; ++i) {
        SX_REQUIRE(CompileThroughHeap(heap, driver, 5 * kMib).ok());
    }
    SX_REQUIRE(!CompileThroughHeap(heap, driver, 4 * kMib).ok());

    heap.Release(5 * kMib);
    driver.Free(5 * kMib);

    SX_REQUIRE(CompileThroughHeap(heap, driver, 4 * kMib).ok());
    const ShaderHeapCounters counters = heap.Counters();
    SX_REQUIRE(counters.bytes_freed == 5 * kMib);
    SX_REQUIRE(counters.bytes_in_use == counters.bytes_built - counters.bytes_freed);
    SX_REQUIRE(counters.peak_bytes == 30 * kMib);
}

// A driver that fails built nothing, so the reservation goes back and the
// failure is reported as the driver's own.
void DriverFailureIsRefunded() {
    ShaderHeap heap(RunCeiling());
    SyntheticShaderHeap small(4 * kMib);

    SX_REQUIRE(CompileThroughHeap(heap, small, 2 * kMib).ok());
    const Status failed = CompileThroughHeap(heap, small, 8 * kMib);
    SX_REQUIRE(!failed.ok());
    SX_REQUIRE(failed.code == StatusCode::DeviceError);
    SX_REQUIRE(failed.message.find(kShaderHeapRefusalName) == std::string::npos);

    const ShaderHeapCounters counters = heap.Counters();
    SX_REQUIRE(counters.bytes_in_use == 2 * kMib);
    SX_REQUIRE(counters.refusals == 0);
    SX_REQUIRE(heap.RefusalLog().empty());
}

// The counters roll per frame; the all-time counters do not.
void FrameRoll() {
    ShaderHeap heap(RunCeiling());
    SyntheticShaderHeap driver(1024 * kMib);

    SX_REQUIRE(CompileThroughHeap(heap, driver, 2 * kMib).ok());
    SX_REQUIRE(CompileThroughHeap(heap, driver, 3 * kMib).ok());
    const ShaderHeapCounters first = heap.EndFrame();
    SX_REQUIRE(first.shaders_built == 2);
    SX_REQUIRE(first.bytes_built == 5 * kMib);
    SX_REQUIRE(first.bytes_freed == 0);
    SX_REQUIRE(first.peak_bytes == 5 * kMib);
    SX_REQUIRE(first.bytes_in_use == 5 * kMib);
    SX_REQUIRE(first.refusals == 0);

    heap.Release(2 * kMib);
    for (int i = 0; i < 6; ++i) {
        SX_REQUIRE(CompileThroughHeap(heap, driver, 2 * kMib).ok());
    }
    SX_REQUIRE(!CompileThroughHeap(heap, driver, 20 * kMib).ok());

    const ShaderHeapCounters second = heap.EndFrame();
    SX_REQUIRE(second.shaders_built == 6);
    SX_REQUIRE(second.bytes_built == 12 * kMib);
    SX_REQUIRE(second.bytes_freed == 2 * kMib);
    SX_REQUIRE(second.refusals == 1);
    SX_REQUIRE(second.bytes_in_use == 15 * kMib);

    const ShaderHeapCounters third = heap.EndFrame();
    SX_REQUIRE(third.shaders_built == 0);
    SX_REQUIRE(third.bytes_built == 0);
    SX_REQUIRE(third.bytes_freed == 0);
    SX_REQUIRE(third.refusals == 0);
    SX_REQUIRE(third.bytes_in_use == 15 * kMib);

    const ShaderHeapCounters all = heap.Counters();
    SX_REQUIRE(all.shaders_built == 8);
    SX_REQUIRE(all.bytes_built == 17 * kMib);
    SX_REQUIRE(all.bytes_freed == 2 * kMib);
    SX_REQUIRE(all.refusals == 1);
}

// The switch, and the only default it has: off. Nothing arms the ceiling by
// accident, in the runner's configuration or in the environment the shim reads.
void TheSwitchIsOffByDefault() {
    SX_REQUIRE(!kShaderHeapCeilingEnabledByDefault);

    // The runner's own configuration carries that same default, not a second one.
    const EmulatorConfig config;
    SX_REQUIRE(!config.enable_shader_heap_ceiling);
    SX_REQUIRE(config.enable_shader_heap_ceiling == kShaderHeapCeilingEnabledByDefault);

    // An unset or empty variable, and every value that is not "1", leave the
    // ceiling off: a stray value is not an error and does not arm anything.
    SX_REQUIRE(!ShaderHeapCeilingSwitchIsOn(nullptr));
    SX_REQUIRE(!ShaderHeapCeilingSwitchIsOn(""));
    SX_REQUIRE(!ShaderHeapCeilingSwitchIsOn("0"));
    SX_REQUIRE(!ShaderHeapCeilingSwitchIsOn("off"));
    SX_REQUIRE(!ShaderHeapCeilingSwitchIsOn("false"));
    // Only "1" arms it, which is the spelling the runner publishes.
    SX_REQUIRE(ShaderHeapCeilingSwitchIsOn("1"));

    std::cout << "[test_shader_heap] switch: default="
              << (kShaderHeapCeilingEnabledByDefault ? "on" : "off") << " (header) default="
              << (EmulatorConfig{}.enable_shader_heap_ceiling ? "on" : "off") << " (config)"
              << " env=\"\"->" << (ShaderHeapCeilingSwitchIsOn("") ? "on" : "off")
              << " env=\"1\"->" << (ShaderHeapCeilingSwitchIsOn("1") ? "on" : "off") << "\n";
}

// Reads one environment variable. The MSVC spelling is used on Windows because
// this test target is pinned to /W4 and CI builds it with /WX, where the portable
// `getenv` is a deprecation warning.
std::string ReadEnvironment(const std::string& name) {
#if defined(_WIN32)
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, name.c_str()) != 0 || value == nullptr) {
        return {};
    }
    std::string result(value);
    std::free(value);
    return result;
#else
    const char* value = std::getenv(name.c_str());
    return value != nullptr ? std::string(value) : std::string();
#endif
}

// What the runner publishes is what the shim reads. The switch and the limit cross
// the module boundary as values in the environment, so the publication and the
// reading are checked against each other here rather than assumed to agree - and
// the limit checked here is not the default, so a publication that ignored it
// would fail rather than pass by coincidence.
void PublishedSwitchIsTheOneTheShimReads() {
    const std::string name(kShaderHeapCeilingEnvVar);
    const std::string limit_name(kShaderHeapLimitEnvVar);

    ShaderHeapCeiling configured;
    configured.limit_bytes = 48 * kMib;
    PublishShaderHeapCeilingSwitch(configured);

    const std::string published = ReadEnvironment(name);
    SX_REQUIRE(!published.empty());
    SX_REQUIRE(ShaderHeapCeilingSwitchIsOn(published.c_str()));
    SX_REQUIRE(published == "1");

    const std::string published_limit = ReadEnvironment(limit_name);
    SX_REQUIRE(published_limit == "50331648");
    SX_REQUIRE(ShaderHeapLimitFromValue(published_limit.c_str()) == 48 * kMib);
    SX_REQUIRE(ShaderHeapLimitFromValue(published_limit.c_str()) == configured.limit_bytes);

    // The switch is a run-long decision, so a second publication changes nothing.
    PublishShaderHeapCeilingSwitch(configured);
    SX_REQUIRE(ReadEnvironment(name) == "1");
    SX_REQUIRE(ReadEnvironment(limit_name) == "50331648");

    // A limit that is not a limit leaves the header default in place: a ceiling of
    // no bytes would refuse every compile, which is a configuration mistake and
    // not an exhaustion.
    SX_REQUIRE(ShaderHeapLimitFromValue(nullptr) == kDefaultShaderHeapLimitBytes);
    SX_REQUIRE(ShaderHeapLimitFromValue("") == kDefaultShaderHeapLimitBytes);
    SX_REQUIRE(ShaderHeapLimitFromValue("0") == kDefaultShaderHeapLimitBytes);
    SX_REQUIRE(ShaderHeapLimitFromValue("-1") == kDefaultShaderHeapLimitBytes);
    SX_REQUIRE(ShaderHeapLimitFromValue(" 64") == kDefaultShaderHeapLimitBytes);
    SX_REQUIRE(ShaderHeapLimitFromValue("64MiB") == kDefaultShaderHeapLimitBytes);
    SX_REQUIRE(ShaderHeapLimitFromValue("67108864") == 64 * kMib);

    std::cout << "[test_shader_heap] published " << name << "=" << published << ", "
              << limit_name << "=" << published_limit << " (read back as "
              << ShaderHeapLimitFromValue(ReadEnvironment(limit_name).c_str()) << " bytes)\n";

    // Leave nothing behind for anything else in this process.
#if defined(_WIN32)
    _putenv_s(name.c_str(), "");
    _putenv_s(limit_name.c_str(), "");
#else
    unsetenv(name.c_str());
    unsetenv(limit_name.c_str());
#endif
    SX_REQUIRE(!ShaderHeapCeilingSwitchIsOn(ReadEnvironment(name).c_str()));
    SX_REQUIRE(ShaderHeapLimitFromValue(ReadEnvironment(limit_name).c_str()) ==
               kDefaultShaderHeapLimitBytes);
}

// The shape the shim gives one graphics pipeline: the bytes of the stages it
// names are held for as long as the pipeline exists, and given back when its last
// reference goes. A title that rebuilds a pipeline gets its room back.
void GraphicsPipelineBytesAreHeldThenGivenBack() {
    ShaderHeap heap(RunCeiling());
    SyntheticShaderHeap driver(1024 * kMib);

    const std::uint64_t vertex = 512 * kKib;
    const std::uint64_t pixel = 768 * kKib;
    const std::uint64_t pipeline_bytes = vertex + pixel;

    SX_REQUIRE(CompileThroughHeap(heap, driver, pipeline_bytes).ok());
    SX_REQUIRE(heap.Counters().bytes_in_use == pipeline_bytes);
    SX_REQUIRE(driver.used_bytes() == pipeline_bytes);

    // Rebuilt four times over: without the bytes coming back this would cross the
    // ceiling, and with them back it never does.
    for (int i = 0; i < 4; ++i) {
        heap.Release(pipeline_bytes);
        driver.Free(pipeline_bytes);
        SX_REQUIRE(heap.Counters().bytes_in_use == 0);
        SX_REQUIRE(CompileThroughHeap(heap, driver, pipeline_bytes).ok());
    }
    SX_REQUIRE(heap.Counters().refusals == 0);
    SX_REQUIRE(heap.Counters().shaders_built == 5);
    SX_REQUIRE(heap.Counters().bytes_freed == 4 * pipeline_bytes);
    SX_REQUIRE(heap.Counters().peak_bytes == pipeline_bytes);
}

// The twin retry path, in the order the graphics shim gives it: an admitted
// compile that built nothing is retried once, and the ceiling's reservation
// follows the state that exists afterwards.
void TwinRetryFollowsTheGraphicsOrder() {
    // 1. A driver compile that builds a state never reaches the retry.
    {
        ShaderHeap heap(RunCeiling());
        SyntheticShaderHeap driver(1024 * kMib);
        int compile_calls = 0;
        int retry_calls = 0;
        const Status built = CompileShaderWithRetry(
            heap, 4 * kMib,
            [&](std::uint64_t bytes) {
                ++compile_calls;
                return driver.Build(bytes);
            },
            [&]() {
                ++retry_calls;
                return true;
            });
        SX_REQUIRE(built.ok());
        SX_REQUIRE(compile_calls == 1);
        SX_REQUIRE(retry_calls == 0);
        SX_REQUIRE(heap.Counters().bytes_in_use == 4 * kMib);
    }

    // 2. A driver compile that fails is retried once. A retry that builds a
    //    state keeps the bytes held against the ceiling: a later compile that
    //    would cross the ceiling is refused, so the retry cannot leave the
    //    budget undercounted.
    {
        ShaderHeap heap(RunCeiling());
        const std::uint64_t bytes = 20 * kMib;
        int compile_calls = 0;
        int retry_calls = 0;
        const Status retried = CompileShaderWithRetry(
            heap, bytes,
            [&](std::uint64_t) {
                ++compile_calls;
                return Status::Error(StatusCode::DeviceError,
                                     "driver refused the plain signature");
            },
            [&]() {
                ++retry_calls;
                return true;
            });
        SX_REQUIRE(retried.ok());
        SX_REQUIRE(compile_calls == 1);
        SX_REQUIRE(retry_calls == 1);
        const ShaderHeapCounters held = heap.Counters();
        SX_REQUIRE(held.bytes_built == bytes);
        SX_REQUIRE(held.bytes_freed == 0);
        SX_REQUIRE(held.bytes_in_use == bytes);
        SX_REQUIRE(held.peak_bytes == bytes);
        SX_REQUIRE(held.refusals == 0);
        SX_REQUIRE(heap.RefusalLog().empty());

        // 20 MiB is the largest shader so far, so the ceiling is 32 + 2.5 MiB;
        // 20 MiB more would cross it, and a refused compile offers no retry.
        int refused_retry_calls = 0;
        const Status refused = CompileShaderWithRetry(
            heap, 20 * kMib, [&](std::uint64_t) { return Status::Ok(); },
            [&]() {
                ++refused_retry_calls;
                return true;
            });
        SX_REQUIRE(!refused.ok());
        SX_REQUIRE(refused.code == StatusCode::ShaderError);
        SX_REQUIRE(refused.message.find(kShaderHeapRefusalName) == 0);
        SX_REQUIRE(refused_retry_calls == 0);
        SX_REQUIRE(heap.Counters().refusals == 1);
    }

    // 3. A retry that builds nothing either gives the reservation back and
    //    leaves the driver's own failure as the answer, not a refusal.
    {
        ShaderHeap heap(RunCeiling());
        const std::uint64_t bytes = 6 * kMib;
        int compile_calls = 0;
        int retry_calls = 0;
        const Status failed = CompileShaderWithRetry(
            heap, bytes,
            [&](std::uint64_t) {
                ++compile_calls;
                return Status::Error(StatusCode::DeviceError, "driver failure");
            },
            [&]() {
                ++retry_calls;
                return false;
            });
        SX_REQUIRE(!failed.ok());
        SX_REQUIRE(failed.code == StatusCode::DeviceError);
        SX_REQUIRE(failed.message == "driver failure");
        SX_REQUIRE(compile_calls == 1);
        SX_REQUIRE(retry_calls == 1);
        const ShaderHeapCounters refunded = heap.Counters();
        SX_REQUIRE(refunded.bytes_in_use == 0);
        SX_REQUIRE(refunded.bytes_freed == bytes);
        SX_REQUIRE(refunded.refusals == 0);
        SX_REQUIRE(heap.RefusalLog().empty());
    }

    // 4. A ceiling refusal never reaches the driver compile or the retry, so
    //    no second attempt can build a state the ceiling did not admit.
    {
        ShaderHeap heap(RunCeiling());
        int compile_calls = 0;
        int retry_calls = 0;
        const Status refused = CompileShaderWithRetry(
            heap, 40 * kMib,
            [&](std::uint64_t) {
                ++compile_calls;
                return Status::Ok();
            },
            [&]() {
                ++retry_calls;
                return true;
            });
        SX_REQUIRE(!refused.ok());
        SX_REQUIRE(refused.code == StatusCode::ShaderError);
        SX_REQUIRE(refused.message.find(kShaderHeapRefusalName) == 0);
        SX_REQUIRE(compile_calls == 0);
        SX_REQUIRE(retry_calls == 0);
        SX_REQUIRE(heap.Counters().bytes_in_use == 0);
        SX_REQUIRE(heap.Counters().refusals == 1);
        std::cout << "[test_shader_heap] twin retry: refused before driver and retry, line="
                  << refused.message << "\n";
    }
}

}  // namespace

int main() {
    DefaultsLiveInOnePlace();
    RefusalBeforeTheDriver();
    OneProgramLargerThanTheCeiling();
    ReleaseGivesRoomBack();
    DriverFailureIsRefunded();
    FrameRoll();
    TheSwitchIsOffByDefault();
    PublishedSwitchIsTheOneTheShimReads();
    GraphicsPipelineBytesAreHeldThenGivenBack();
    TwinRetryFollowsTheGraphicsOrder();
    std::cout << "[test_shader_heap] all checks passed\n";
    return 0;
}
