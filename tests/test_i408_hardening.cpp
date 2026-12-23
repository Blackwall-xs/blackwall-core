// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #408 hardening checks: atomic persistence retries on a transient
// Windows lock, the periodic memory telemetry format, the exclusive-fullscreen
// recovery classifier, and the AVX2 XMA2 stages against the bit-exact scalar
// reference.

#include "sx_check.h"

#include "blackwall/core/atomic_write.h"
#include "blackwall/gpu/present_recovery.h"
#include "blackwall/runtime/memory_telemetry.h"

#include "../src/shims/xma2_avx2.h"
#include "../src/shims/xma2_decoder.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

std::string TempRoot() {
#if defined(_WIN32)
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    return (std::filesystem::temp_directory_path() / ("blackwall_i408_" + std::to_string(pid))).string();
}

std::string ReadAll(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::string();
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

void WriteAll(const std::string& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    SX_REQUIRE(static_cast<bool>(file));
    if (!text.empty()) file.write(text.data(), static_cast<std::streamsize>(text.size()));
    file.flush();
    SX_REQUIRE(static_cast<bool>(file));
}

void RemoveQuietly(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

void TestAtomicWriteSuccess() {
    const std::string root = TempRoot();
    std::filesystem::create_directories(root);
    const std::string target = root + "/atomic_success.bin";
    RemoveQuietly(target);

    const std::string payload = "blackwall-atomic-write";
    const blackwall::AtomicWriteOutcome outcome =
        blackwall::WriteFileAtomicWithRetry(target, payload.data(), payload.size());
    SX_REQUIRE(outcome.ok);
    SX_REQUIRE(outcome.attempts == 1);
    SX_REQUIRE(outcome.last_error == 0);
    SX_REQUIRE(ReadAll(target) == payload);

    // A replacement replaces the old content.
    const std::string second = "blackwall-atomic-replace";
    const blackwall::AtomicWriteOutcome replaced =
        blackwall::WriteFileAtomicWithRetry(target, second.data(), second.size());
    SX_REQUIRE(replaced.ok);
    SX_REQUIRE(ReadAll(target) == second);
    RemoveQuietly(target);
}

#if defined(_WIN32)
// Holds a file open with no sharing allowed, the way an antivirus scanner or
// the search indexer holds a just-written file for a moment. The handle stays
// held until Release() runs or the object leaves scope.
class ExclusiveFileHold {
  public:
    explicit ExclusiveFileHold(const std::string& path)
        : handle_(CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr)) {
        SX_REQUIRE(handle_ != INVALID_HANDLE_VALUE);
    }
    ~ExclusiveFileHold() { Release(); }
    ExclusiveFileHold(const ExclusiveFileHold&) = delete;
    ExclusiveFileHold& operator=(const ExclusiveFileHold&) = delete;

    void Release() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
    }

  private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

bool HasStaleTemporaryFile(const std::string& root, const std::string& target_stem) {
    std::error_code ec;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(root, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(target_stem + ".tmp", 0) == 0) return true;
    }
    SX_REQUIRE(!ec);
    return false;
}

void TestAtomicWriteRetriesOnTransientLock() {
    const std::string root = TempRoot();
    std::filesystem::create_directories(root);
    const std::string target = root + "/atomic_retry.bin";
    const std::string temp = root + "/atomic_retry.tmp";
    RemoveQuietly(target);
    RemoveQuietly(temp);

    // The retry count is proven while the target is locked for the whole call.
    // These checks involve no second thread and no sleep, so no scheduler delay
    // can turn them into a single attempt. Removing the retry loop leaves
    // attempts at 1 and fails here.
    const blackwall::AtomicWriteOptions spent_options{4, 1};
    {
        WriteAll(target, "old");
        WriteAll(temp, "new");
        {
            ExclusiveFileHold hold(target);
            const blackwall::AtomicWriteOutcome outcome =
                blackwall::ReplaceFileWithRetry(temp, target, spent_options);
            SX_REQUIRE(!outcome.ok);
            SX_REQUIRE(outcome.attempts == spent_options.max_attempts);
            SX_REQUIRE(blackwall::IsTransientReplaceError(outcome.last_error));
            SX_REQUIRE(ReadAll(temp) == "new");
        }
        // The locked target is readable again once the hold is released.
        SX_REQUIRE(ReadAll(target) == "old");
    }

    // The full atomic writer spends the same budget on the same lock and
    // removes its temporary file when it gives up.
    RemoveQuietly(temp);
    {
        WriteAll(target, "old2");
        {
            ExclusiveFileHold hold(target);
            const blackwall::AtomicWriteOutcome written =
                blackwall::WriteFileAtomicWithRetry(target, "new2", 4, spent_options);
            SX_REQUIRE(!written.ok);
            SX_REQUIRE(written.attempts == spent_options.max_attempts);
            SX_REQUIRE(blackwall::IsTransientReplaceError(written.last_error));
        }
        SX_REQUIRE(ReadAll(target) == "old2");
    }
    SX_REQUIRE(!HasStaleTemporaryFile(root, "atomic_retry.bin"));

    // A lock that clears while the writer still has budget ends in a successful
    // replace. The release thread waits on an event the writer sets as it enters
    // the call, so no wall-clock delay decides when the hold clears: the call
    // succeeds whether the lock clears before the first attempt or between two
    // retries, and the attempt count is already proven by the locked runs above.
    const blackwall::AtomicWriteOptions patient_options{12, 50};
    {
        WriteAll(target, "old3");
        WriteAll(temp, "new3");
        ExclusiveFileHold hold(target);
        HANDLE call_started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SX_REQUIRE(call_started != nullptr);
        std::thread release([&hold, call_started] {
            WaitForSingleObject(call_started, 5000);
            hold.Release();
        });
        SetEvent(call_started);
        const blackwall::AtomicWriteOutcome outcome =
            blackwall::ReplaceFileWithRetry(temp, target, patient_options);
        release.join();
        CloseHandle(call_started);
        SX_REQUIRE(outcome.ok);
        SX_REQUIRE(ReadAll(target) == "new3");
    }

    // The full atomic writer clears the same kind of lock.
    {
        WriteAll(target, "old4");
        ExclusiveFileHold hold(target);
        HANDLE call_started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SX_REQUIRE(call_started != nullptr);
        std::thread release([&hold, call_started] {
            WaitForSingleObject(call_started, 5000);
            hold.Release();
        });
        SetEvent(call_started);
        const blackwall::AtomicWriteOutcome written =
            blackwall::WriteFileAtomicWithRetry(target, "new4", 4, patient_options);
        release.join();
        CloseHandle(call_started);
        SX_REQUIRE(written.ok);
        SX_REQUIRE(ReadAll(target) == "new4");
    }
    SX_REQUIRE(!HasStaleTemporaryFile(root, "atomic_retry.bin"));

    // A missing temporary file is not a transient error: one attempt, then fail.
    const blackwall::AtomicWriteOutcome missing =
        blackwall::ReplaceFileWithRetry(root + "/does_not_exist.tmp", target, spent_options);
    SX_REQUIRE(!missing.ok);
    SX_REQUIRE(missing.attempts == 1);
    SX_REQUIRE(!blackwall::IsTransientReplaceError(ERROR_FILE_NOT_FOUND));
    SX_REQUIRE(blackwall::IsTransientReplaceError(ERROR_ACCESS_DENIED));
    SX_REQUIRE(blackwall::IsTransientReplaceError(ERROR_SHARING_VIOLATION));
    SX_REQUIRE(blackwall::IsTransientReplaceError(ERROR_LOCK_VIOLATION));

    RemoveQuietly(target);
    RemoveQuietly(temp);
}
#endif

void TestMemoryTelemetryFormatting() {
    blackwall::MemoryTelemetry telemetry;
    telemetry.ram_mb = 512;
    telemetry.committed_mb = 640;
    telemetry.pc_ram_free_mb = 8192;
    telemetry.pc_commit_free_mb = 16384;
    SX_REQUIRE(blackwall::FormatMemoryTelemetry(telemetry) ==
               "ram_mb=512 committed_mb=640 pc_ram_free_mb=8192 pc_commit_free_mb=16384");

    blackwall::MemoryTelemetry zero;
    SX_REQUIRE(blackwall::FormatMemoryTelemetry(zero) ==
               "ram_mb=0 committed_mb=0 pc_ram_free_mb=0 pc_commit_free_mb=0");

    const blackwall::MemoryTelemetry sampled = blackwall::SampleMemoryTelemetry();
#if defined(_WIN32)
    // Only the Windows sampler answers figures; elsewhere every field stays
    // zero by contract (see memory_telemetry.h), so only formatting is checked.
    SX_REQUIRE(sampled.ram_mb > 0);
    SX_REQUIRE(sampled.committed_mb > 0);
    SX_REQUIRE(sampled.pc_ram_free_mb > 0);
    SX_REQUIRE(sampled.pc_commit_free_mb > 0);
#else
    SX_REQUIRE(sampled.ram_mb == 0);
    SX_REQUIRE(sampled.committed_mb == 0);
    SX_REQUIRE(sampled.pc_ram_free_mb == 0);
    SX_REQUIRE(sampled.pc_commit_free_mb == 0);
#endif
}

void TestPresentRecoveryClassifier() {
    using blackwall::gpu::PresentRecovery;
    SX_REQUIRE(blackwall::gpu::PresentRecoveryForHresult(static_cast<int32_t>(0x887A0026u)) ==
               PresentRecovery::kLeaveExclusiveAndRetry);  // DXGI_ERROR_ACCESS_LOST
    SX_REQUIRE(blackwall::gpu::PresentRecoveryForHresult(static_cast<int32_t>(0x887A0022u)) ==
               PresentRecovery::kLeaveExclusiveAndRetry);  // DXGI_ERROR_NOT_CURRENTLY_AVAILABLE
    SX_REQUIRE(blackwall::gpu::PresentRecoveryForHresult(static_cast<int32_t>(0x887A0025u)) ==
               PresentRecovery::kRetryPresent);  // DXGI_ERROR_MODE_CHANGE_IN_PROGRESS
    SX_REQUIRE(blackwall::gpu::PresentRecoveryForHresult(static_cast<int32_t>(0x887A0005u)) ==
               PresentRecovery::kNone);  // DXGI_ERROR_DEVICE_REMOVED
    SX_REQUIRE(blackwall::gpu::PresentRecoveryForHresult(0) == PresentRecovery::kNone);
    SX_REQUIRE(blackwall::gpu::PresentRecoveryForHresult(static_cast<int32_t>(0x80004005u)) ==
               PresentRecovery::kNone);
    SX_REQUIRE(std::string(blackwall::gpu::PresentRecoveryName(PresentRecovery::kNone)) == "none");
    SX_REQUIRE(std::string(blackwall::gpu::PresentRecoveryName(PresentRecovery::kRetryPresent)) ==
               "retry-present");
    SX_REQUIRE(std::string(blackwall::gpu::PresentRecoveryName(PresentRecovery::kLeaveExclusiveAndRetry)) ==
               "leave-exclusive-and-retry");
}

void TestXma2Avx2MatchesScalar() {
    uint32_t seed = 0x12345678u;
    const auto next = [&seed] {
        seed = seed * 1664525u + 1013904223u;
        return (static_cast<float>(seed & 0xFFFFu) / 32768.0f) - 1.0f;
    };
    const bool have_avx2 = blackwall::xma2::avx2::CpuSupportsAvx2();
    std::printf("[test_i408_hardening] XMA2 AVX2 path: %s\n",
                have_avx2 ? "compared bit-exact against scalar" : "unavailable on this host");

    // The scalar path is always selectable and reports itself inactive.
    blackwall::xma2::SetAvx2DispatchOverride(0);
    SX_REQUIRE(!blackwall::xma2::Avx2AccelerationActive());

    for (const size_t n : {size_t{128}, size_t{256}, size_t{512}}) {
        std::vector<float> input(n);
        for (float& value : input) value = next();

        std::vector<float> imdct_scalar(n, 0.0f);
        blackwall::xma2::detail::ImdctHalfBlock(input.data(), n, imdct_scalar.data(), 0.001f);

        std::vector<float> window(n);
        for (float& value : window) value = std::fabs(next()) + 0.01f;
        std::vector<float> initial(n);
        for (float& value : initial) value = next();
        std::vector<float> overlap_scalar = initial;
        blackwall::xma2::detail::WindowOverlapBlock(overlap_scalar.data(), n, window.data());

        if (have_avx2) {
            blackwall::xma2::SetAvx2DispatchOverride(1);
            SX_REQUIRE(blackwall::xma2::Avx2AccelerationActive());

            std::vector<float> imdct_avx(n, 0.0f);
            blackwall::xma2::detail::ImdctHalfBlock(input.data(), n, imdct_avx.data(), 0.001f);
            SX_REQUIRE(std::memcmp(imdct_scalar.data(), imdct_avx.data(), n * sizeof(float)) == 0);

            std::vector<float> overlap_avx = initial;
            blackwall::xma2::detail::WindowOverlapBlock(overlap_avx.data(), n, window.data());
            SX_REQUIRE(std::memcmp(overlap_scalar.data(), overlap_avx.data(), n * sizeof(float)) == 0);
        }
    }
    blackwall::xma2::SetAvx2DispatchOverride(-1);
}

}  // namespace

int main() {
    TestAtomicWriteSuccess();
#if defined(_WIN32)
    TestAtomicWriteRetriesOnTransientLock();
#endif
    TestMemoryTelemetryFormatting();
    TestPresentRecoveryClassifier();
    TestXma2Avx2MatchesScalar();
    std::printf("[test_i408_hardening] PASSED\n");
    return 0;
}
