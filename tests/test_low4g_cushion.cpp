// Issue #526 - the low-4 GiB virtual cushion reserved before host D3D12 device
// creation. The switch, the reserve, the release under pressure and the no-room
// log line are checked over an injected backend; the Windows host path reserves
// a real virtual-only range below 4 GiB and gives it back.
#include "sx_check.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <vector>

#include "blackwall/runtime/low4g_cushion.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using blackwall::runtime::EnsureLow4gCushionBeforeDevice;
using blackwall::runtime::kLow4gCushionDefaultBytes;
using blackwall::runtime::kLow4gCushionLimitBytes;
using blackwall::runtime::Low4gCushion;
using blackwall::runtime::Low4gCushionSwitchIsOn;
using blackwall::runtime::ProcessLow4gCushionBase;
using blackwall::runtime::ReleaseLow4gCushionOnNoRoom;

#if defined(_WIN32)
using blackwall::runtime::Low4gCushionEnabled;
#endif

namespace {

bool Contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

struct FakeBackend {
    void* answer = nullptr;
    uint64_t asked_bytes = 0;
    int reserve_calls = 0;
    int release_calls = 0;
    void* released = nullptr;
    bool release_ok = true;
    std::vector<std::string> lines;

    Low4gCushion Make(uint64_t bytes) {
        return Low4gCushion(
            bytes,
            [this](uint64_t asked) -> void* {
                asked_bytes = asked;
                ++reserve_calls;
                return answer;
            },
            [this](void* base) -> bool {
                ++release_calls;
                released = base;
                return release_ok;
            },
            [this](const std::string& line) { lines.push_back(line); });
    }
};

void TestSwitchIsDefaultOn() {
    static_assert(kLow4gCushionDefaultBytes == 512ull * 1024ull * 1024ull,
                  "the default cushion is 512 MiB");
    static_assert(kLow4gCushionLimitBytes == 0x100000000ull, "the low limit is 4 GiB");
    SX_REQUIRE(Low4gCushionSwitchIsOn(nullptr));
    SX_REQUIRE(Low4gCushionSwitchIsOn(""));
    SX_REQUIRE(Low4gCushionSwitchIsOn("1"));
    SX_REQUIRE(Low4gCushionSwitchIsOn("Off"));
    SX_REQUIRE(!Low4gCushionSwitchIsOn("0"));
    SX_REQUIRE(!Low4gCushionSwitchIsOn("off"));
    SX_REQUIRE(!Low4gCushionSwitchIsOn("false"));
    SX_REQUIRE(!Low4gCushionSwitchIsOn("OFF"));
    SX_REQUIRE(!Low4gCushionSwitchIsOn("FALSE"));
}

void TestReserveReleaseAndNoRoomLog() {
    FakeBackend backend;
    void* const fake = reinterpret_cast<void*>(0x20000000ull);
    backend.answer = fake;
    Low4gCushion cushion = backend.Make(kLow4gCushionDefaultBytes);

    // Reserve once: one line, one backend call, the base held.
    SX_REQUIRE(!cushion.held() && !cushion.attempted());
    SX_REQUIRE(cushion.Reserve());
    SX_REQUIRE(cushion.held() && cushion.attempted());
    SX_REQUIRE(cushion.base() == fake);
    SX_REQUIRE(cushion.bytes() == kLow4gCushionDefaultBytes);
    SX_REQUIRE(backend.asked_bytes == kLow4gCushionDefaultBytes);
    SX_REQUIRE(backend.reserve_calls == 1);
    SX_REQUIRE(cushion.reserve_log_lines() == 1);
    SX_REQUIRE(backend.lines.size() == 1);
    SX_REQUIRE(Contains(backend.lines[0], "cushion reserved"));
    SX_REQUIRE(Contains(backend.lines[0], "base=0x0000000020000000"));
    SX_REQUIRE(Contains(backend.lines[0], "bytes=536870912"));

    // A second device creation leaves the cushion and the log alone.
    SX_REQUIRE(cushion.Reserve());
    SX_REQUIRE(backend.reserve_calls == 1);
    SX_REQUIRE(backend.lines.size() == 1);

    // Release on pressure: one no-room line and the base handed back.
    SX_REQUIRE(cushion.ReleaseForNoRoom(0x40000));
    SX_REQUIRE(!cushion.held());
    SX_REQUIRE(cushion.base() == nullptr);
    SX_REQUIRE(backend.release_calls == 1);
    SX_REQUIRE(backend.released == fake);
    SX_REQUIRE(cushion.no_room_log_lines() == 1);
    SX_REQUIRE(backend.lines.size() == 2);
    SX_REQUIRE(Contains(backend.lines[1], "no free run below 4 GiB"));
    SX_REQUIRE(Contains(backend.lines[1], "bytes=262144"));
    SX_REQUIRE(Contains(backend.lines[1], "cushion_released=yes"));

    // A later no-room request releases nothing and does not log again: the
    // no-room line is emitted once per process, not once per retry.
    SX_REQUIRE(!cushion.ReleaseForNoRoom(4096));
    SX_REQUIRE(backend.release_calls == 1);
    SX_REQUIRE(cushion.no_room_log_lines() == 1);
    SX_REQUIRE(backend.lines.size() == 2);
}

void TestFailedReleaseAndNonCopyable() {
    static_assert(!std::is_copy_constructible_v<Low4gCushion>,
                  "the cushion owns a raw base and must not be copied");
    static_assert(!std::is_copy_assignable_v<Low4gCushion>,
                  "the cushion owns a raw base and must not be copied");
    static_assert(!std::is_move_constructible_v<Low4gCushion>,
                  "the cushion owns a raw base and must not be moved");
    static_assert(!std::is_move_assignable_v<Low4gCushion>,
                  "the cushion owns a raw base and must not be moved");

    // A failed free keeps the base held and is not reported as released; the
    // one no-room line records the failure.
    FakeBackend backend;
    void* const fake = reinterpret_cast<void*>(0x20000000ull);
    backend.answer = fake;
    backend.release_ok = false;
    Low4gCushion cushion = backend.Make(kLow4gCushionDefaultBytes);
    SX_REQUIRE(cushion.Reserve());
    SX_REQUIRE(!cushion.ReleaseForNoRoom(4096));
    SX_REQUIRE(cushion.held());
    SX_REQUIRE(cushion.base() == fake);
    SX_REQUIRE(backend.release_calls == 1);
    SX_REQUIRE(backend.lines.size() == 2);
    SX_REQUIRE(Contains(backend.lines[1], "cushion_released=no"));

    // The base stays held for a later attempt, and the log stays at one line.
    SX_REQUIRE(!cushion.ReleaseForNoRoom(4096));
    SX_REQUIRE(cushion.held());
    SX_REQUIRE(backend.release_calls == 2);
    SX_REQUIRE(cushion.no_room_log_lines() == 1);
    SX_REQUIRE(backend.lines.size() == 2);
}

void TestFailedAndHighReservations() {
    // A backend that answers nothing logs the failed line once and holds nothing.
    {
        FakeBackend backend;
        Low4gCushion cushion = backend.Make(1024);
        SX_REQUIRE(!cushion.Reserve());
        SX_REQUIRE(!cushion.held() && cushion.attempted());
        SX_REQUIRE(backend.lines.size() == 1);
        SX_REQUIRE(Contains(backend.lines[0], "cushion reserve failed"));
        SX_REQUIRE(Contains(backend.lines[0], "bytes=1024"));
        SX_REQUIRE(!cushion.Reserve());
        SX_REQUIRE(backend.reserve_calls == 1 && backend.lines.size() == 1);
    }

    // A backend answer at or above 4 GiB, or one whose end crosses 4 GiB, is
    // released and treated as a failed reservation.
    const uintptr_t answers[] = {kLow4gCushionLimitBytes, 0xFFFFFC00ull};
    for (uintptr_t answer : answers) {
        FakeBackend backend;
        backend.answer = reinterpret_cast<void*>(answer);
        Low4gCushion cushion = backend.Make(2048);
        SX_REQUIRE(!cushion.Reserve());
        SX_REQUIRE(!cushion.held());
        SX_REQUIRE(backend.release_calls == 1);
        SX_REQUIRE(backend.released == backend.answer);
        SX_REQUIRE(backend.lines.size() == 1);
        SX_REQUIRE(Contains(backend.lines[0], "cushion reserve failed"));
    }
}

#if defined(_WIN32)
void TestRealHostReservation() {
    // A clean switch value keeps the test independent of the caller's
    // environment; the previous value is put back at the end.
    char* previous = nullptr;
    size_t previous_length = 0;
    _dupenv_s(&previous, &previous_length, "BLACKWALL_LOW4G_CUSHION");
    const bool had_previous = previous != nullptr;
    const std::string saved(previous != nullptr ? previous : "");
    std::free(previous);
    _putenv_s("BLACKWALL_LOW4G_CUSHION", "");
    SX_REQUIRE(Low4gCushionEnabled());
    SX_REQUIRE(ProcessLow4gCushionBase() == nullptr);

    // Reserve the real host cushion below 4 GiB, virtual-only.
    SX_REQUIRE(EnsureLow4gCushionBeforeDevice());
    void* const base = ProcessLow4gCushionBase();
    SX_REQUIRE(base != nullptr);
    const auto address = reinterpret_cast<uintptr_t>(base);
    SX_REQUIRE(address >= 0x10000ull);
    SX_REQUIRE(address < kLow4gCushionLimitBytes);
    SX_REQUIRE(kLow4gCushionDefaultBytes <= kLow4gCushionLimitBytes - address);

    MEMORY_BASIC_INFORMATION info{};
    SX_REQUIRE(VirtualQuery(base, &info, sizeof(info)) == sizeof(info));
    SX_REQUIRE(reinterpret_cast<uintptr_t>(info.BaseAddress) == address);
    SX_REQUIRE(info.State == MEM_RESERVE);
    SX_REQUIRE(info.Type == MEM_PRIVATE);
    // Reserve-only pages carry no access mode; the host reports 0 or PAGE_NOACCESS.
    SX_REQUIRE(info.Protect == 0 || info.Protect == PAGE_NOACCESS);
    SX_REQUIRE(info.RegionSize >= kLow4gCushionDefaultBytes);

    // A second device creation keeps the same cushion.
    SX_REQUIRE(EnsureLow4gCushionBeforeDevice());
    SX_REQUIRE(ProcessLow4gCushionBase() == base);

    // Release on pressure gives the range back to the host.
    SX_REQUIRE(ReleaseLow4gCushionOnNoRoom(64ull * 1024ull));
    SX_REQUIRE(ProcessLow4gCushionBase() == nullptr);
    MEMORY_BASIC_INFORMATION after{};
    SX_REQUIRE(VirtualQuery(base, &after, sizeof(after)) == sizeof(after));
    SX_REQUIRE(after.State == MEM_FREE);

    // Nothing is held now, and a released cushion is not reserved again.
    SX_REQUIRE(!ReleaseLow4gCushionOnNoRoom(64ull * 1024ull));
    SX_REQUIRE(!EnsureLow4gCushionBeforeDevice());
    SX_REQUIRE(ProcessLow4gCushionBase() == nullptr);

    _putenv_s("BLACKWALL_LOW4G_CUSHION",
              had_previous ? saved.c_str() : "");
}
#endif

}  // namespace

int main() {
    TestSwitchIsDefaultOn();
    TestReserveReleaseAndNoRoomLog();
    TestFailedReleaseAndNonCopyable();
    TestFailedAndHighReservations();
#if defined(_WIN32)
    TestRealHostReservation();
#endif
    std::printf("test_low4g_cushion: all checks passed\n");
    return 0;
}
