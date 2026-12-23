// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Issue #625: the diagnostic HUD feed of the D3D12.X present path.
//
// The first half needs no device: the two switches parse as documented, the
// feed prints on frame 0 and every Nth frame, fills the HUD fields from the
// counters it is handed, writes the coverage image as a binary PGM and does
// nothing while off.
//
// The second half presents three frames on a WARP synthetic device with
// BLACKWALL_HUD armed and reads the HUD state for each frame through the
// in-process synchronisation point (BlackwallGetDiagnosticHudStats and
// BlackwallGetDiagnosticHudLines): the lines carry frame indices 0, 1 and 2,
// a frame period measured between presents and the PSO counters a created and
// a refused pipeline state moved. With the switch off the same presents print
// no HUD line and move no HUD counter.

#define _CRT_SECURE_NO_WARNINGS

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gpu/diagnostic_hud_feed.h"
#include "skip_report.h"
#include "sx_check.h"

#if defined(_WIN32)
#include <io.h>
#include <process.h>

#include <d3d12.h>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/shader_ir.h"
#endif

namespace hud = blackwall::gpu;

namespace {

void SetEnv(const char* name, const char* value) {
#if defined(_WIN32)
    SX_REQUIRE(_putenv_s(name, value) == 0);
#else
    if (value == nullptr || value[0] == '\0') {
        unsetenv(name);
    } else {
        SX_REQUIRE(setenv(name, value, 1) == 0);
    }
#endif
}

bool Contains(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

bool LineStartsWith(const std::vector<std::string>& lines, const std::string& prefix) {
    for (const std::string& line : lines) {
        if (line.compare(0, prefix.size(), prefix) == 0) return true;
    }
    return false;
}

std::string ReadFileBytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::filesystem::path ScratchDirectory() {
#if defined(_WIN32)
    const long pid = _getpid();
#else
    const long pid = 0;
#endif
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("blackwall_hud_test_" + std::to_string(pid));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

// ---------------------------------------------------------------------------
// The switches, with no device
// ---------------------------------------------------------------------------
int TestSwitches() {
    SetEnv("BLACKWALL_HUD", "");
    SetEnv("BLACKWALL_HUD_IMAGE", "");
    hud::DiagnosticHudSwitch sw = hud::ReadDiagnosticHudSwitch();
    SX_REQUIRE(sw.every_frames == 0);
    SX_REQUIRE(sw.image_path.empty());

    for (const char* off : {"", "0", "00", "abc", "-1", "1x", "2 3", "99999999999999999999"}) {
        SetEnv("BLACKWALL_HUD", off);
        sw = hud::ReadDiagnosticHudSwitch();
        SX_REQUIRE(sw.every_frames == 0);
    }
    SetEnv("BLACKWALL_HUD", "1");
    SX_REQUIRE(hud::ReadDiagnosticHudSwitch().every_frames == 1);
    SetEnv("BLACKWALL_HUD", "7");
    SX_REQUIRE(hud::ReadDiagnosticHudSwitch().every_frames == 7);
    SetEnv("BLACKWALL_HUD_IMAGE", "/tmp/not-a-real-hud-image.pgm");
    sw = hud::ReadDiagnosticHudSwitch();
    SX_REQUIRE(sw.every_frames == 7);
    SX_REQUIRE(sw.image_path == "/tmp/not-a-real-hud-image.pgm");

    SetEnv("BLACKWALL_HUD", "");
    SetEnv("BLACKWALL_HUD_IMAGE", "");
    return 0;
}

// ---------------------------------------------------------------------------
// The feed itself, with no device
// ---------------------------------------------------------------------------
int TestFeedCadenceAndLines() {
    hud::DiagnosticHudFeed::Config config;
    config.every_frames = 1;
    config.out = nullptr;
    hud::DiagnosticHudFeed feed(config);

    hud::DiagnosticHudFrameCounters counters;
    counters.draws = 5;
    counters.pso_created = 2;
    counters.pso_refused = 1;
    counters.unsupported_opcodes = 3;
    counters.shader_fallbacks = 2;
    counters.vram_used_bytes = 3ull * 1024ull * 1024ull * 1024ull;
    counters.vram_budget_bytes = 8ull * 1024ull * 1024ull * 1024ull;
    counters.vram_pressure_percent = 37;
    counters.audio_buffer_health_percent = 55.0f;

    feed.NoteFrame(0, counters);
    feed.NoteFrame(16000, counters);
    feed.NoteFrame(17000, counters);
    const hud::DiagnosticHudSnapshot snapshot = feed.Snapshot();
    SX_REQUIRE(snapshot.armed);
    SX_REQUIRE(snapshot.every_frames == 1u);
    SX_REQUIRE(snapshot.frames_seen == 3);
    SX_REQUIRE(snapshot.frames_logged == 3);
    SX_REQUIRE(snapshot.images_written == 0);
    SX_REQUIRE(snapshot.last_frame_index == 2u);
    SX_REQUIRE(snapshot.last_pso_created == 2u);
    SX_REQUIRE(snapshot.last_pso_refused == 1u);
    SX_REQUIRE(snapshot.last_lines.size() >= 4u);
    SX_REQUIRE(LineStartsWith(snapshot.last_lines, "F2 "));
    SX_REQUIRE(!LineStartsWith(snapshot.last_lines, "F1 "));
    const std::string joined = [&] {
        std::string text;
        for (const std::string& line : snapshot.last_lines) text += line + "\n";
        return text;
    }();
    SX_REQUIRE(Contains(joined, "F2 17.0MS 58.8FPS"));
    SX_REQUIRE(Contains(joined, "DRAWS 5 PRESENTS 3"));
    SX_REQUIRE(Contains(joined, "SHADERS 0 FALLBACKS 2 FAILED 0"));
    SX_REQUIRE(Contains(joined, "UNSUPPORTED OPCODES 3"));
    SX_REQUIRE(Contains(joined, "VRAM 3072/8192MB"));
    SX_REQUIRE(Contains(joined, "VRAM PRESSURE 37%"));
    SX_REQUIRE(Contains(joined, "PSO CREATED 2"));
    SX_REQUIRE(Contains(joined, "PSO REFUSED 1 FALLBACKS 0"));
    SX_REQUIRE(Contains(joined, "AUDIO HEALTH 55%"));
    // The per-frame cost is reported in the microsecond counters.
    SX_REQUIRE(snapshot.max_cost_us >= snapshot.last_cost_us);
    SX_REQUIRE(snapshot.total_cost_us >= snapshot.last_cost_us);
    SX_REQUIRE(snapshot.total_cost_us < 5ull * 1000ull * 1000ull);

    // The first frame has no previous frame to measure a period against, and
    // the second carries the 16 ms period it was handed.
    hud::DiagnosticHudFeed::Config cadence_config;
    cadence_config.every_frames = 2;
    cadence_config.out = nullptr;
    hud::DiagnosticHudFeed cadence(cadence_config);
    for (int i = 0; i < 5; ++i) {
        cadence.NoteFrame(i == 0 ? 0 : 16000, counters);
        const hud::DiagnosticHudSnapshot step = cadence.Snapshot();
        SX_REQUIRE(step.frames_seen == static_cast<uint64_t>(i + 1));
        SX_REQUIRE(step.last_frame_index == static_cast<uint32_t>(i));
        SX_REQUIRE(LineStartsWith(step.last_lines, "F" + std::to_string(i) + " "));
        if (i == 1) SX_REQUIRE(Contains(step.last_lines[0], "F1 16.0MS 62.5FPS"));
    }
    const hud::DiagnosticHudSnapshot cadence_snapshot = cadence.Snapshot();
    SX_REQUIRE(cadence_snapshot.frames_seen == 5);
    SX_REQUIRE(cadence_snapshot.frames_logged == 3);  // frames 0, 2 and 4
    return 0;
}

int TestFeedOffAndOutput() {
    const std::filesystem::path scratch = ScratchDirectory();
    const std::filesystem::path image_path = scratch / "hud.pgm";
    const std::filesystem::path text_path = scratch / "hud.txt";

    // Off: nothing formats, prints or writes, and the cost stays zero.
    {
        hud::DiagnosticHudFeed::Config config;
        config.every_frames = 0;
        config.out = nullptr;
        config.image_path = image_path.string();
        hud::DiagnosticHudFeed off(config);
        SX_REQUIRE(!off.armed());
        hud::DiagnosticHudFrameCounters counters;
        counters.pso_created = 1;
        for (int i = 0; i < 3; ++i) off.NoteFrame(16000, counters);
        const hud::DiagnosticHudSnapshot snapshot = off.Snapshot();
        SX_REQUIRE(!snapshot.armed);
        SX_REQUIRE(snapshot.frames_seen == 0);
        SX_REQUIRE(snapshot.frames_logged == 0);
        SX_REQUIRE(snapshot.images_written == 0);
        SX_REQUIRE(snapshot.total_cost_us == 0);
        SX_REQUIRE(snapshot.last_lines.empty());
        SX_REQUIRE(!std::filesystem::exists(image_path));
    }

    // Armed with a file sink: the lines and the summary reach the sink and the
    // coverage image is written as a binary PGM.
    {
        std::FILE* sink = nullptr;
        SX_REQUIRE(fopen_s(&sink, text_path.string().c_str(), "wb") == 0);
        SX_REQUIRE(sink != nullptr);
        hud::DiagnosticHudFeed::Config config;
        config.every_frames = 1;
        config.out = sink;
        config.image_path = image_path.string();
        hud::DiagnosticHudFeed feed(config);
        hud::DiagnosticHudFrameCounters counters;
        counters.draws = 1;
        feed.NoteFrame(0, counters);
        std::fflush(sink);
        std::fclose(sink);

        const std::string log = ReadFileBytes(text_path);
        SX_REQUIRE(Contains(log, "F0 0.0MS 0.0FPS"));
        SX_REQUIRE(Contains(log, "DRAWS 1 PRESENTS 1"));
        SX_REQUIRE(Contains(log, "[Blackwall][hud] frame=0 lines="));
        SX_REQUIRE(Contains(log, "cost_us="));
        SX_REQUIRE(feed.Snapshot().images_written == 1);

        const std::string image = ReadFileBytes(image_path);
        SX_REQUIRE(image.size() > 16u);
        SX_REQUIRE(image.compare(0, 3, "P5\n") == 0);
        const size_t dims_end = image.find('\n', 3);
        SX_REQUIRE(dims_end != std::string::npos);
        unsigned width = 0;
        unsigned height = 0;
        SX_REQUIRE(std::sscanf(image.substr(3, dims_end - 3).c_str(), "%u %u", &width, &height) == 2);
        const std::string max_value = "255\n";
        const size_t header_end = image.find(max_value, dims_end);
        SX_REQUIRE(header_end != std::string::npos);
        const size_t pixel_offset = header_end + max_value.size();
        SX_REQUIRE(width > 0u && height > 0u);
        SX_REQUIRE(image.size() - pixel_offset == static_cast<size_t>(width) * height);
        bool lit = false;
        bool blank = false;
        for (size_t i = pixel_offset; i < image.size(); ++i) {
            const unsigned char value = static_cast<unsigned char>(image[i]);
            SX_REQUIRE(value == 0u || value == 255u);
            if (value == 255u) lit = true;
            if (value == 0u) blank = true;
        }
        SX_REQUIRE(lit && blank);
    }

    // An empty image or an empty path writes nothing.
    {
        blackwall::HudImage empty;
        SX_REQUIRE(!hud::WriteHudCoveragePgm(empty, (scratch / "empty.pgm").string()));
        blackwall::DiagnosticHud sample;
        sample.Update(blackwall::HudStats{});
        SX_REQUIRE(!hud::WriteHudCoveragePgm(sample.Render(), ""));
    }

    // The process-wide feed follows the environment on ResetForTest.
    {
        SetEnv("BLACKWALL_HUD", "3");
        SetEnv("BLACKWALL_HUD_IMAGE", "");
        hud::DiagnosticHudFeed::Process().ResetForTest();
        hud::DiagnosticHudFrameCounters counters;
        for (int i = 0; i < 3; ++i) hud::DiagnosticHudFeed::Process().NoteFrame(16000, counters);
        const hud::DiagnosticHudSnapshot snapshot = hud::DiagnosticHudFeed::Process().Snapshot();
        SX_REQUIRE(snapshot.armed);
        SX_REQUIRE(snapshot.every_frames == 3u);
        SX_REQUIRE(snapshot.frames_seen == 3);
        SX_REQUIRE(snapshot.frames_logged == 1);
        SX_REQUIRE(snapshot.last_frame_index == 2u);
        SetEnv("BLACKWALL_HUD", "");
        hud::DiagnosticHudFeed::Process().ResetForTest();
        SX_REQUIRE(!hud::DiagnosticHudFeed::Process().armed());
    }

    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
    return 0;
}

#if defined(_WIN32)
// Captures the process's stderr file descriptor into a temp file, so the test
// can check what the shim printed. The shim's stderr writes share fd 2 with
// this executable, so swapping the descriptor catches them.
class StderrCapture {
public:
    explicit StderrCapture(const std::filesystem::path& path) : path_(path) {
        SX_REQUIRE(fopen_s(&file_, path_.string().c_str(), "wb") == 0);
        SX_REQUIRE(file_ != nullptr);
        saved_ = _dup(_fileno(stderr));
        SX_REQUIRE(saved_ >= 0);
        std::fflush(stderr);
        SX_REQUIRE(_dup2(_fileno(file_), _fileno(stderr)) == 0);
    }
    ~StderrCapture() { (void)Stop(); }

    std::string Stop() {
        if (saved_ >= 0) {
            std::fflush(stderr);
            _dup2(saved_, _fileno(stderr));
            _close(saved_);
            saved_ = -1;
        }
        if (file_ != nullptr) {
            std::fclose(file_);
            file_ = nullptr;
        }
        return ReadFileBytes(path_);
    }

private:
    std::filesystem::path path_;
    std::FILE* file_ = nullptr;
    int saved_ = -1;
};

size_t CountOccurrences(const std::string& haystack, const char* needle) {
    size_t count = 0;
    const size_t length = std::strlen(needle);
    for (size_t at = haystack.find(needle); at != std::string::npos;
         at = haystack.find(needle, at + length)) {
        ++count;
    }
    return count;
}

int TestShimPresentPath() {
    const std::filesystem::path scratch = ScratchDirectory();
    const std::filesystem::path image_path = scratch / "shim-hud.pgm";
    const std::filesystem::path off_log = scratch / "stderr-off.txt";
    const std::filesystem::path on_log = scratch / "stderr-on.txt";
    const std::filesystem::path cadence_log = scratch / "stderr-cadence.txt";

    // Switch off: three presented frames print no HUD line and move no counter.
    SetEnv("BLACKWALL_HUD", "0");
    SetEnv("BLACKWALL_HUD_IMAGE", "");
    BlackwallResetDiagnosticHudForTest();

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
    uint64_t device = 0;
    SX_REQUIRE(D3D12XboxCreateSyntheticDevice(&params, &device) == 0);
    SX_REQUIRE(device != 0);

    D3D12XBOX_DIAGNOSTIC_HUD_STATS stats{};
    SX_REQUIRE(BlackwallGetDiagnosticHudStats(&stats) == 0);
    SX_REQUIRE(stats.Armed == 0u);
    {
        StderrCapture capture(off_log);
        for (int f = 0; f < 3; ++f) {
            D3D12XBOX_PRESENT_PARAMETERS present{};
            SX_REQUIRE(D3D12XboxPresentXParams(device, &present) == 0);
        }
        const std::string text = capture.Stop();
        SX_REQUIRE(text.find("[Blackwall][hud]") == std::string::npos);
        SX_REQUIRE(text.find("\nF0 ") == std::string::npos);
        SX_REQUIRE(text.find("PSO CREATED") == std::string::npos);
    }
    SX_REQUIRE(BlackwallGetDiagnosticHudStats(&stats) == 0);
    SX_REQUIRE(stats.Armed == 0u);
    SX_REQUIRE(stats.FramesSeen == 0);
    SX_REQUIRE(stats.FramesLogged == 0);
    SX_REQUIRE(stats.ImagesWritten == 0);
    SX_REQUIRE(stats.TotalCostUs == 0);
    char lines[2048] = {};
    SX_REQUIRE(BlackwallGetDiagnosticHudLines(lines, sizeof(lines)) == 0);
    SX_REQUIRE(lines[0] == '\0');

    // One pipeline state created and one refused, so the HUD carries PSO fields.
    D3D12XBOX_ROOT_SIGNATURE_DESC root_desc{};
    uint64_t root = 0;
    SX_REQUIRE(D3D12XboxCreateRootSignature(device, &root_desc, &root) == 0);
    std::vector<uint8_t> vs_dxbc;
    std::vector<uint8_t> ps_dxbc;
    SX_REQUIRE(blackwall::CompileHlslToDxbc(
                   "float4 main(uint id : SV_VertexID) : SV_Position {"
                   " return float4((float)id, 0.0f, 0.0f, 1.0f); }",
                   "main", "vs_5_0", vs_dxbc)
                   .ok());
    SX_REQUIRE(blackwall::CompileHlslToDxbc(
                   "float4 main(float4 p : SV_Position) : SV_Target0 {"
                   " return float4(1.0f, 0.0f, 0.0f, 1.0f); }",
                   "main", "ps_5_0", ps_dxbc)
                   .ok());
    D3D12XBOX_GRAPHICS_PSO_DESC good{};
    good.RootSignatureHandle = root;
    good.VS = {vs_dxbc.data(), vs_dxbc.size()};
    good.PS = {ps_dxbc.data(), ps_dxbc.size()};
    good.RtvFormat = 28;
    uint64_t pso = 0;
    SX_REQUIRE(D3D12XboxCreateGraphicsPipelineState(device, &good, &pso) == 0);
    SX_REQUIRE(pso != 0);
    D3D12XBOX_GRAPHICS_PSO_DESC refused{};
    refused.RootSignatureHandle = root;
    refused.VS = {nullptr, 0};
    refused.PS = {ps_dxbc.data(), ps_dxbc.size()};
    uint64_t refused_pso = 0;
    SX_REQUIRE(D3D12XboxCreateGraphicsPipelineState(device, &refused, &refused_pso) != 0);

    // Armed: three presented frames, read back after each present.
    SetEnv("BLACKWALL_HUD", "1");
    SetEnv("BLACKWALL_HUD_IMAGE", image_path.string().c_str());
    BlackwallResetDiagnosticHudForTest();
    std::string on_text;
    {
        StderrCapture capture(on_log);
        for (int f = 0; f < 3; ++f) {
            if (f > 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            D3D12XBOX_PRESENT_PARAMETERS present{};
            SX_REQUIRE(D3D12XboxPresentXParams(device, &present) == 0);

            SX_REQUIRE(BlackwallGetDiagnosticHudStats(&stats) == 0);
            SX_REQUIRE(stats.Armed == 1u);
            SX_REQUIRE(stats.EveryFrames == 1u);
            SX_REQUIRE(stats.FramesSeen == static_cast<uint64_t>(f + 1));
            SX_REQUIRE(stats.FramesLogged == static_cast<uint64_t>(f + 1));
            SX_REQUIRE(stats.ImagesWritten == static_cast<uint64_t>(f + 1));
            SX_REQUIRE(stats.LastFrameIndex == static_cast<uint32_t>(f));
            SX_REQUIRE(stats.LastPsoCreated == 1u);
            SX_REQUIRE(stats.LastPsoRefused == 1u);
            SX_REQUIRE(stats.LastLineCount >= 4u);
            SX_REQUIRE(stats.MaxCostUs >= stats.LastCostUs);
            SX_REQUIRE(stats.TotalCostUs >= stats.LastCostUs);

            std::memset(lines, 0, sizeof(lines));
            SX_REQUIRE(BlackwallGetDiagnosticHudLines(lines, sizeof(lines)) > 0);
            const std::string text(lines);
            const std::string frame_prefix = "F" + std::to_string(f) + " ";
            SX_REQUIRE(text.compare(0, frame_prefix.size(), frame_prefix) == 0);
            const size_t first_end = text.find('\n');
            SX_REQUIRE(first_end != std::string::npos);
            const std::string frame_line = text.substr(0, first_end);
            SX_REQUIRE(Contains(frame_line, "MS"));
            SX_REQUIRE(Contains(frame_line, "FPS"));
            if (f > 0) {
                // The frame period between two presented frames was measured.
                SX_REQUIRE(!Contains(frame_line, " 0.0MS"));
                SX_REQUIRE(!Contains(frame_line, " 0.0FPS"));
            }
            SX_REQUIRE(Contains(text, "PRESENTS "));
            SX_REQUIRE(Contains(text, "PSO CREATED 1"));
            SX_REQUIRE(Contains(text, "PSO REFUSED 1 FALLBACKS 0"));
        }
        on_text = capture.Stop();
    }
    // The captured stderr holds one block per frame with its summary line and
    // the measured microsecond cost.
    SX_REQUIRE(CountOccurrences(on_text, "[Blackwall][hud]") == 3);
    SX_REQUIRE(Contains(on_text, "F0 "));
    SX_REQUIRE(Contains(on_text, "F1 "));
    SX_REQUIRE(Contains(on_text, "F2 "));
    SX_REQUIRE(Contains(on_text, "PSO CREATED 1"));
    SX_REQUIRE(Contains(on_text, "PSO REFUSED 1 FALLBACKS 0"));
    SX_REQUIRE(Contains(on_text, "cost_us="));
    SX_REQUIRE(Contains(on_text, "frame=0"));
    SX_REQUIRE(Contains(on_text, "frame=1"));
    SX_REQUIRE(Contains(on_text, "frame=2"));

    // The coverage image was written as a binary PGM.
    const std::string image = ReadFileBytes(image_path);
    SX_REQUIRE(image.size() > 16u);
    SX_REQUIRE(image.compare(0, 3, "P5\n") == 0);

    // Cadence 2: two presented frames, one printed (frame 0) and one not.
    SetEnv("BLACKWALL_HUD", "2");
    SetEnv("BLACKWALL_HUD_IMAGE", "");
    BlackwallResetDiagnosticHudForTest();
    std::string cadence_text;
    {
        StderrCapture capture(cadence_log);
        for (int f = 0; f < 2; ++f) {
            D3D12XBOX_PRESENT_PARAMETERS present{};
            SX_REQUIRE(D3D12XboxPresentXParams(device, &present) == 0);
        }
        cadence_text = capture.Stop();
    }
    SX_REQUIRE(BlackwallGetDiagnosticHudStats(&stats) == 0);
    SX_REQUIRE(stats.Armed == 1u);
    SX_REQUIRE(stats.EveryFrames == 2u);
    SX_REQUIRE(stats.FramesSeen == 2);
    SX_REQUIRE(stats.FramesLogged == 1);
    SX_REQUIRE(stats.ImagesWritten == 0);
    SX_REQUIRE(stats.LastFrameIndex == 1u);
    SX_REQUIRE(CountOccurrences(cadence_text, "[Blackwall][hud]") == 1);
    SX_REQUIRE(Contains(cadence_text, "F0 "));
    SX_REQUIRE(!Contains(cadence_text, "F1 "));
    std::memset(lines, 0, sizeof(lines));
    SX_REQUIRE(BlackwallGetDiagnosticHudLines(lines, sizeof(lines)) > 0);
    SX_REQUIRE(std::strncmp(lines, "F1 ", 3) == 0);

    // Null and truncation behaviour of the lines reader.
    SX_REQUIRE(BlackwallGetDiagnosticHudLines(nullptr, 8) < 0);
    SX_REQUIRE(BlackwallGetDiagnosticHudLines(lines, 0) < 0);
    char tiny[4] = {};
    SX_REQUIRE(BlackwallGetDiagnosticHudLines(tiny, sizeof(tiny)) == 3);
    SX_REQUIRE(std::strncmp(tiny, "F1 ", 3) == 0);
    SX_REQUIRE(BlackwallGetDiagnosticHudStats(nullptr) < 0);

    SetEnv("BLACKWALL_HUD", "");
    SetEnv("BLACKWALL_HUD_IMAGE", "");
    BlackwallResetDiagnosticHudForTest();
    SX_REQUIRE(D3D12XboxDestroyPipelineState(device, pso) == 0);
    SX_REQUIRE(D3D12XboxDestroyRootSignature(device, root) == 0);
    D3D12XboxDestroyDevice(device);
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
    return 0;
}
#endif

}  // namespace

int main() {
    if (TestSwitches() != 0) return 1;
    if (TestFeedCadenceAndLines() != 0) return 1;
    if (TestFeedOffAndOutput() != 0) return 1;
#if defined(_WIN32)
    if (TestShimPresentPath() != 0) return 1;
    std::cout << "[test_diagnostic_hud_feed] switch, feed, image and the shim present path passed\n";
#else
    blackwall::test::ReportSkippedPart("test_diagnostic_hud_feed", "shim-present-path",
                                       "no host D3D12 on this platform");
    blackwall::test::ReportSkipSummary("test_diagnostic_hud_feed", 3u, 1u);
    std::cout << "[test_diagnostic_hud_feed] switch, feed and image cases passed\n";
#endif
    return 0;
}
