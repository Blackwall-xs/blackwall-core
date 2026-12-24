// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lilith_config.hpp"
#include "lilith_diag.hpp"
#include "lilith_env.hpp"
#include "lilith_runner.hpp"
#include "lilith_scaffold.hpp"

#include <SDL3/SDL.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

ImVec4 ToImVec4(std::uint32_t rgba) {
    float c[4] = {};
    lilith::RgbaToFloat4(rgba, c);
    return ImVec4(c[0], c[1], c[2], c[3]);
}

ImU32 ToImU32(std::uint32_t rgba) {
    float c[4] = {};
    lilith::RgbaToFloat4(rgba, c);
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c[0], c[1], c[2], c[3]));
}

ImVec4 SignalToImVec4(lilith::LogSignal sig) {
    switch (sig) {
        case lilith::LogSignal::kInfo: return ToImVec4(lilith::Palette::kSignalInfo);
        case lilith::LogSignal::kWarn: return ToImVec4(lilith::Palette::kSignalWarn);
        case lilith::LogSignal::kStage: return ToImVec4(lilith::Palette::kSignalStage);
        case lilith::LogSignal::kPass: return ToImVec4(lilith::Palette::kSignalPass);
        case lilith::LogSignal::kFail:
        case lilith::LogSignal::kStderr: return ToImVec4(lilith::Palette::kSignalFail);
        case lilith::LogSignal::kStdout: return ToImVec4(lilith::Palette::kTextPrimary);
    }
    return ToImVec4(lilith::Palette::kTextPrimary);
}

void ApplyBlackwallDesignSystem(ImGuiStyle& style, float dpi_scale) {
    style = ImGuiStyle();
    ImGui::StyleColorsDark(&style);

    style.WindowRounding = lilith::Palette::kRadiusCard;
    style.ChildRounding = lilith::Palette::kRadiusPanel;
    style.PopupRounding = lilith::Palette::kRadiusPanel;
    style.FrameRounding = lilith::Palette::kRadiusControl;
    style.GrabRounding = lilith::Palette::kRadiusControl;
    style.ScrollbarRounding = lilith::Palette::kRadiusPill;
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f;
    style.WindowPadding = ImVec2(20.0f, 20.0f);
    style.FramePadding = ImVec2(14.0f, 8.0f);
    style.ItemSpacing = ImVec2(10.0f, 10.0f);

    style.Colors[ImGuiCol_WindowBg] = ToImVec4(lilith::Palette::kBackground);
    style.Colors[ImGuiCol_ChildBg] = ToImVec4(lilith::Palette::kPanel);
    style.Colors[ImGuiCol_PopupBg] = ToImVec4(lilith::Palette::kSurfaceElevated);
    style.Colors[ImGuiCol_Border] = ToImVec4(lilith::Palette::kBorderCard);
    style.Colors[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    style.Colors[ImGuiCol_FrameBg] = ToImVec4(lilith::Palette::kSurfaceElevated);
    style.Colors[ImGuiCol_FrameBgHovered] = ToImVec4(lilith::Palette::kBorderCard);
    style.Colors[ImGuiCol_FrameBgActive] = ToImVec4(lilith::Palette::kBorderFocus);
    style.Colors[ImGuiCol_Text] = ToImVec4(lilith::Palette::kTextPrimary);
    style.Colors[ImGuiCol_TextDisabled] = ToImVec4(lilith::Palette::kTextMuted);
    style.Colors[ImGuiCol_Button] = ToImVec4(lilith::Palette::kSurfaceElevated);
    style.Colors[ImGuiCol_ButtonHovered] = ToImVec4(lilith::Palette::kBorderCard);
    style.Colors[ImGuiCol_ButtonActive] = ToImVec4(lilith::Palette::kBorderFocus);
    style.Colors[ImGuiCol_PlotHistogram] = ToImVec4(lilith::Palette::kAccentPrimary);

    style.ScaleAllSizes(lilith::ClampDpiScale(dpi_scale));
}

void RebuildFontsForDpi(ImGuiIO& io, SDL_Renderer* renderer, float dpi_scale, bool recreate_device_objects) {
    io.Fonts->Clear();
    ImFontConfig font_cfg;
    font_cfg.SizePixels = std::round(15.0f * lilith::ClampDpiScale(dpi_scale));
    font_cfg.OversampleH = 2;
    font_cfg.OversampleV = 2;

    bool loaded_system_font = false;
    std::error_code ec;
#if defined(_WIN32)
    const char* candidates[] = {"C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\arial.ttf"};
#else
    const char* candidates[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
    };
#endif
    for (const char* path : candidates) {
        if (std::filesystem::exists(path, ec) && !ec) {
            if (io.Fonts->AddFontFromFileTTF(path, font_cfg.SizePixels, &font_cfg) != nullptr) {
                loaded_system_font = true;
                break;
            }
        }
    }
    if (!loaded_system_font) {
        io.Fonts->AddFontDefault(&font_cfg);
    }
    io.Fonts->Build();
    io.FontGlobalScale = 1.0f;

    if (recreate_device_objects && renderer != nullptr) {
        ImGui_ImplSDLRenderer3_DestroyDeviceObjects();
        ImGui_ImplSDLRenderer3_CreateDeviceObjects();
    }
}

// Creates a procedural 32x32 Blackwall monolith icon surface for both the native
// window icon and the subtle tiled background motif.
SDL_Surface* CreateBlackwallIconSurface() {
    constexpr int kSize = 32;
    SDL_Surface* surf = SDL_CreateSurface(kSize, kSize, SDL_PIXELFORMAT_RGBA32);
    if (surf == nullptr) {
        return nullptr;
    }
    SDL_FillSurfaceRect(surf, nullptr, 0x00000000U);
    auto* pixels = static_cast<std::uint32_t*>(surf->pixels);
    const int pitch_px = surf->pitch / 4;

    auto put = [&](int x, int y, std::uint32_t abgr) {
        if (x >= 0 && x < kSize && y >= 0 && y < kSize) {
            pixels[y * pitch_px + x] = abgr;
        }
    };

    // Outer frame (#2B2B2F -> ABGR: 0xFF2F2B2B)
    for (int i = 2; i < kSize - 2; ++i) {
        put(i, 2, 0xFF2F2B2BU);
        put(i, kSize - 3, 0xFF2F2B2BU);
        put(2, i, 0xFF2F2B2BU);
        put(kSize - 3, i, 0xFF2F2B2BU);
    }
    // Red monolith bar (#E50914 -> ABGR: 0xFF1409E5)
    for (int y = 7; y < kSize - 7; ++y) {
        for (int x = 7; x < 11; ++x) {
            put(x, y, 0xFF1409E5U);
        }
    }
    // Geometric B-step bars (#F2F2F7 -> ABGR: 0xFFF7F2F2)
    for (int y = 7; y < 10; ++y) {
        for (int x = 13; x < 24; ++x) {
            put(x, y, 0xFFF7F2F2U);
        }
    }
    for (int y = 14; y < 17; ++y) {
        for (int x = 13; x < 21; ++x) {
            put(x, y, 0xFFF7F2F2U);
        }
    }
    for (int y = 21; y < 24; ++y) {
        for (int x = 13; x < 24; ++x) {
            put(x, y, 0xFFF7F2F2U);
        }
    }
    return surf;
}

void DrawCornerBrackets(ImDrawList* draw_list, ImVec2 min, ImVec2 max, float len, float thickness, ImU32 color) {
    draw_list->AddLine(min, ImVec2(min.x + len, min.y), color, thickness);
    draw_list->AddLine(min, ImVec2(min.x, min.y + len), color, thickness);
    draw_list->AddLine(ImVec2(max.x - len, min.y), ImVec2(max.x, min.y), color, thickness);
    draw_list->AddLine(ImVec2(max.x, min.y), ImVec2(max.x, min.y + len), color, thickness);
    draw_list->AddLine(ImVec2(min.x, max.y - len), ImVec2(min.x, max.y), color, thickness);
    draw_list->AddLine(ImVec2(min.x, max.y), ImVec2(min.x + len, max.y), color, thickness);
    draw_list->AddLine(ImVec2(max.x - len, max.y), ImVec2(max.x, max.y), color, thickness);
    draw_list->AddLine(ImVec2(max.x, max.y - len), ImVec2(max.x, max.y), color, thickness);
}

void DrawPillProgressBar(ImDrawList* draw_list, ImVec2 pos, ImVec2 size, float fraction, const char* label, float scale) {
    const float clamped = (std::max)(0.0f, (std::min)(1.0f, fraction));
    const float radius = size.y * 0.5f;
    const ImVec2 max(pos.x + size.x, pos.y + size.y);

    draw_list->AddRectFilled(pos, max, ToImU32(lilith::Palette::kProgressTrack), radius);
    if (clamped > 0.0f) {
        const float fill_w = (std::max)(size.y, size.x * clamped);
        draw_list->AddRectFilled(
            pos,
            ImVec2((std::min)(max.x, pos.x + fill_w), max.y),
            ToImU32(lilith::Palette::kAccentPrimary),
            radius);
    }
    draw_list->AddRect(pos, max, ToImU32(lilith::Palette::kBorderCard), radius, 0, 1.0f * scale);

    if (label != nullptr && label[0] != '\0') {
        const ImVec2 text_sz = ImGui::CalcTextSize(label);
        const ImVec2 text_pos(
            pos.x + (size.x - text_sz.x) * 0.5f,
            pos.y + (size.y - text_sz.y) * 0.5f);
        draw_list->AddText(text_pos, ToImU32(lilith::Palette::kTextPrimary), label);
    }
}

std::filesystem::path DiscoverSiblingRunner(const char* argv0) {
    std::error_code ec;
    if (argv0 != nullptr && argv0[0] != '\0') {
        const std::filesystem::path exe_dir = std::filesystem::absolute(argv0, ec).parent_path();
#if defined(_WIN32)
        const std::filesystem::path candidate = exe_dir / "blackwall.exe";
#else
        const std::filesystem::path candidate = exe_dir / "blackwall";
#endif
        if (std::filesystem::exists(candidate, ec) && std::filesystem::is_regular_file(candidate, ec)) {
            return candidate;
        }
    }
    return {};
}

struct FolderDialogState {
    std::mutex mutex;
    bool has_result = false;
    std::string selected_path;
    std::string error;
};

void SDLCALL OnFolderDialogResult(void* userdata, const char* const* filelist, int filter) {
    (void)filter;
    auto* state = static_cast<FolderDialogState*>(userdata);
    if (state == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (filelist == nullptr) {
        state->error = SDL_GetError();
        state->has_result = true;
        return;
    }
    if (filelist[0] != nullptr && filelist[0][0] != '\0') {
        state->selected_path = filelist[0];
        state->error.clear();
        state->has_result = true;
    }
}

struct DoctorState {
    std::mutex mutex;
    bool queried = false;
    bool ready = false;
    std::string raw_json;
    lilith::DoctorReport report;
    std::string error;
};

}  // namespace

int main(int argc, char** argv) {
    lilith::CliOptions cli_opts;
    std::string cli_error;
    const lilith::CliAction action = lilith::ParseCliArgs(argc, argv, cli_opts, cli_error);
    if (action == lilith::CliAction::kPrintVersion) {
        std::printf("%s\n", lilith::kVersionBanner);
        return 0;
    }
    if (action == lilith::CliAction::kPrintHelp) {
        std::printf("%s", lilith::FormatHelpText().c_str());
        return 0;
    }
    if (action == lilith::CliAction::kError) {
        std::fprintf(stderr, "lilith: %s\n", cli_error.c_str());
        return 1;
    }

    const std::filesystem::path config_path =
        cli_opts.config_path.empty() ? lilith::DefaultConfigPath() : std::filesystem::path(cli_opts.config_path);
    const std::filesystem::path launcher_exe =
        (argc > 0 && argv[0] != nullptr) ? std::filesystem::path(argv[0]) : std::filesystem::path();

    lilith::ConfigValidationOptions val_opts;
    val_opts.launcher_exe_path = launcher_exe;

    lilith::ConfigLoadResult load_res = lilith::LoadConfigFromFile(config_path, val_opts);
    if (!load_res.ok) {
        std::fprintf(stderr, "lilith: %s\n", load_res.error.c_str());
        return 1;
    }
    lilith::LauncherConfig cfg = std::move(load_res.config);
    if (!cli_opts.package_dir.empty()) {
        cfg.package_dir = cli_opts.package_dir;
    }
    if (!cli_opts.runner_path.empty()) {
        cfg.runner_path = cli_opts.runner_path;
    } else if (cfg.runner_path.empty()) {
        const std::filesystem::path sibling = DiscoverSiblingRunner(argc > 0 ? argv[0] : nullptr);
        if (!sibling.empty()) {
            cfg.runner_path = sibling.string();
        }
    }
    if (cfg.data_root.empty()) {
        cfg.data_root = lilith::DefaultLauncherDataDir().string();
    }
    if (cfg.cache_root.empty()) {
        cfg.cache_root = (std::filesystem::path(cfg.data_root) / "cache").string();
    }

    // ENV-7: Headless --dry-run / --print-plan mode.
    if (action == lilith::CliAction::kDryRunPlan) {
        lilith::LaunchStage stage = lilith::LaunchStage::kPlay;
        if (cli_opts.stage == "warmup") {
            stage = lilith::LaunchStage::kWarmup;
        } else if (cli_opts.stage == "doctor") {
            stage = lilith::LaunchStage::kDoctor;
        }
        const std::filesystem::path book_dir = std::filesystem::path(cfg.cache_root) / "pipeline-book";
        const std::filesystem::path unclean_dir = std::filesystem::path(cfg.data_root) / "logs";
        const lilith::EnvBuildResult env_res =
            lilith::BuildChildEnvironment(cfg, lilith::CaptureProcessEnvironment(), unclean_dir);
        const lilith::StageCommand cmd = lilith::BuildStageCommand(stage, cfg, book_dir, true);
        std::printf("%s", lilith::FormatDryRunPlanJson(cfg, cmd, env_res).c_str());
        return 0;
    }

    // PKG-7: Refuse to run elevated.
    if (lilith::IsProcessElevated()) {
        std::fprintf(stderr, "lilith: refusing to run elevated (PKG-7).\n");
        return 1;
    }

    // PKG-6: Single-instance guard.
    lilith::SingleInstanceGuard instance_guard;
    {
        std::string guard_err;
        if (!instance_guard.Acquire(std::filesystem::path(cfg.data_root), guard_err)) {
            std::fprintf(stderr, "lilith: %s\n", guard_err.c_str());
            return 1;
        }
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "lilith: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    constexpr int kBaseWidth = 980;
    constexpr int kBaseHeight = 640;
    SDL_Window* window = SDL_CreateWindow(
        "Lilith - Blackwall Launcher",
        kBaseWidth,
        kBaseHeight,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window == nullptr) {
        std::fprintf(stderr, "lilith: SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    SDL_Renderer* renderer = SDL_CreateRenderer(window, nullptr);
    if (renderer == nullptr) {
        std::fprintf(stderr, "lilith: SDL_CreateRenderer failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(renderer, 1);

    SDL_Surface* icon_surface = CreateBlackwallIconSurface();
    SDL_Texture* motif_texture = nullptr;
    if (icon_surface != nullptr) {
        SDL_SetWindowIcon(window, icon_surface);
        motif_texture = SDL_CreateTextureFromSurface(renderer, icon_surface);
        if (motif_texture != nullptr) {
            SDL_SetTextureBlendMode(motif_texture, SDL_BLENDMODE_BLEND);
            SDL_SetTextureAlphaMod(motif_texture, 14);
        }
        SDL_DestroySurface(icon_surface);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;

    float active_scale = lilith::ClampDpiScale(SDL_GetWindowDisplayScale(window));
    ApplyBlackwallDesignSystem(ImGui::GetStyle(), active_scale);
    RebuildFontsForDpi(io, renderer, active_scale, false);

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    lilith::BoundedLogBuffer log_buffer;
    log_buffer.Push(lilith::LogSignal::kInfo, "lilith",
                    std::string("Lilith ") + lilith::kVersionString + " initialized.");
    for (const auto& w : load_res.warnings) {
        log_buffer.Push(lilith::LogSignal::kWarn, "config", w);
    }

    DoctorState doctor_state;
    std::thread doctor_thread;
    if (!cfg.runner_path.empty()) {
        doctor_state.queried = true;
        doctor_thread = std::thread([&]() {
            const lilith::EnvBuildResult env_res =
                lilith::BuildChildEnvironment(cfg, lilith::CaptureProcessEnvironment());
            const lilith::StageCommand doc_cmd = lilith::BuildStageCommand(lilith::LaunchStage::kDoctor, cfg);
            std::string out;
            std::string err;
            int code = -1;
            std::string spawn_err;
            lilith::DoctorReport parsed;
            std::string parse_err;
            if (lilith::RunCommandCapture(doc_cmd, env_res, out, err, code, spawn_err)) {
                lilith::ParseDoctorReportJson(out, parsed, parse_err);
            } else {
                parse_err = spawn_err;
            }
            {
                std::lock_guard<std::mutex> lock(doctor_state.mutex);
                doctor_state.raw_json = out;
                doctor_state.report = parsed;
                doctor_state.error = parse_err;
                doctor_state.ready = true;
            }
            if (parsed.valid) {
                log_buffer.Push(
                    parsed.overall_pass ? lilith::LogSignal::kPass : lilith::LogSignal::kWarn,
                    "doctor",
                    parsed.adapter_description.empty()
                        ? "Host doctor report loaded."
                        : ("GPU: " + parsed.adapter_description + " (" + parsed.recommended_profile + ")"));
            } else if (!parse_err.empty()) {
                log_buffer.Push(lilith::LogSignal::kWarn, "doctor", parse_err);
            }
        });
    }

    FolderDialogState folder_dialog;
    lilith::ChildProcessRunner child_runner;
    lilith::SafeModeRetryState safe_retry_state;
    bool active_run_is_play = false;
    bool unclean_prev_banner = false;
    lilith::CrashClassificationResult crash_banner;
    std::string retry_logs_banner;
    std::mutex win_events_mutex;
    std::vector<lilith::WindowsEventRecord> last_win_events;
    std::thread win_events_thread;

    {
        const std::filesystem::path startup_logs_dir = std::filesystem::path(cfg.data_root) / "logs";
        const lilith::UncleanEndMarkerInfo prev_marker = lilith::ReadUncleanEndMarker(startup_logs_dir);
        if (prev_marker.present) {
            unclean_prev_banner = true;
            lilith::ClearUncleanEndMarker(startup_logs_dir);
            log_buffer.Push(lilith::LogSignal::kWarn, "crash",
                            "Previous session ended uncleanly (boot_id=" + prev_marker.boot_id +
                            "). Safe Mode is recommended.");
        }
    }

    float progress_fraction = 0.0f;
    std::string progress_label = "Idle";
    bool show_log_drawer = false;
    bool running = true;
    float clear_rgba[4] = {};
    lilith::RgbaToFloat4(lilith::Palette::kBackground, clear_rgba);

    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT) {
                running = false;
            } else if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                       event.window.windowID == SDL_GetWindowID(window)) {
                if (!child_runner.IsRunning()) {
                    running = false;
                } else {
                    log_buffer.Push(lilith::LogSignal::kWarn, "lilith",
                                    "Stop the active run before closing the launcher.");
                }
            } else if (event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED &&
                       event.window.windowID == SDL_GetWindowID(window)) {
                const float next_scale = lilith::ClampDpiScale(SDL_GetWindowDisplayScale(window));
                if (std::fabs(next_scale - active_scale) > 0.01f) {
                    active_scale = next_scale;
                    ApplyBlackwallDesignSystem(ImGui::GetStyle(), active_scale);
                    RebuildFontsForDpi(io, renderer, active_scale, true);
                }
            }
        }

        // Poll native folder picker result.
        {
            std::lock_guard<std::mutex> lock(folder_dialog.mutex);
            if (folder_dialog.has_result) {
                folder_dialog.has_result = false;
                if (!folder_dialog.error.empty()) {
                    log_buffer.Push(lilith::LogSignal::kWarn, "browse", folder_dialog.error);
                } else if (!folder_dialog.selected_path.empty()) {
                    std::string pkg_err;
                    if (lilith::ValidatePackageDirectory(folder_dialog.selected_path, pkg_err)) {
                        cfg.package_dir = folder_dialog.selected_path;
                        std::vector<std::string> save_errs;
                        if (lilith::SaveConfigToFile(config_path, cfg, val_opts, save_errs)) {
                            log_buffer.Push(lilith::LogSignal::kPass, "config",
                                            "Selected package: " + cfg.package_dir);
                        } else {
                            for (const auto& se : save_errs) {
                                log_buffer.Push(lilith::LogSignal::kFail, "config", se);
                            }
                        }
                    } else {
                        log_buffer.Push(lilith::LogSignal::kFail, "browse", pkg_err);
                    }
                }
            }
        }

        // Poll child runner completion.
        if (!child_runner.IsRunning()) {
            lilith::RunResult run_res;
            if (child_runner.PollResult(run_res) && run_res.finished &&
                (progress_label == "Running..." || progress_label == "Running (Safe Mode)...")) {
                const std::filesystem::path logs_dir = std::filesystem::path(cfg.data_root) / "logs";
                if (active_run_is_play) {
                    lilith::ClearUncleanEndMarker(logs_dir);
                    bool should_retry_safe_mode = false;
                    safe_retry_state.OnPlayExited(run_res, should_retry_safe_mode);

                    if (should_retry_safe_mode) {
                        log_buffer.Push(lilith::LogSignal::kWarn, "safe-mode",
                                        "Play exited non-zero (exit " + std::to_string(run_res.exit_code) +
                                        "); retrying once with Safe Mode...");
                        lilith::LauncherConfig retry_cfg = cfg;
                        retry_cfg.safe_mode = true;
                        std::string marker_err;
                        lilith::WriteUncleanEndMarker(
                            logs_dir, lilith::CurrentUtcTimestampCompact(), true, marker_err);
                        const lilith::EnvBuildResult retry_env =
                            lilith::BuildChildEnvironment(retry_cfg, lilith::CaptureProcessEnvironment(), logs_dir);
                        const lilith::StageCommand retry_cmd =
                            lilith::BuildStageCommand(lilith::LaunchStage::kPlay, retry_cfg);
                        std::string spawn_err;
                        if (child_runner.Start(retry_cmd, retry_env, logs_dir, log_buffer, false, spawn_err)) {
                            progress_fraction = 0.25f;
                            progress_label = "Running (Safe Mode)...";
                        } else {
                            active_run_is_play = false;
                            progress_fraction = 1.0f;
                            progress_label = "Safe-mode retry failed to start";
                            log_buffer.Push(lilith::LogSignal::kFail, "safe-mode", spawn_err);
                        }
                    } else {
                        active_run_is_play = false;
                        lilith::CrashEvidenceRecord ev_rec;
                        lilith::BootReportSummary br_sum;
                        lilith::CollectLatestCrashEvidence(logs_dir, ev_rec, br_sum);

                        lilith::CrashClassificationInput cls_in;
                        cls_in.record_present = ev_rec.present;
                        cls_in.record_phase = ev_rec.phase;
                        cls_in.record_address_class = ev_rec.address_class;
                        cls_in.record_exception_code = ev_rec.exc_code;
                        cls_in.boot_exit_class = br_sum.exit_class;
                        cls_in.fault_class = br_sum.fault_class;
                        cls_in.fault_code = br_sum.fault_code;
                        cls_in.exit_code = run_res.exit_code >= 0
                                               ? static_cast<std::uint64_t>(run_res.exit_code)
                                               : 0ULL;
                        cls_in.memory_class = br_sum.memory_class;
                        cls_in.device_lost = br_sum.device_lost;
                        cls_in.device_lost_reason = br_sum.device_lost_reason;
                        cls_in.unclean_previous_end = safe_retry_state.UncleanPreviousEnd();

                        const lilith::CrashClassificationResult cls = lilith::ClassifyCrashEvidence(cls_in);
                        if (lilith::ApplyDredPolicy(cfg, cls, run_res.outcome)) {
                            std::vector<std::string> save_errs;
                            lilith::SaveConfigToFile(config_path, cfg, val_opts, save_errs);
                        }

                        if (run_res.outcome == lilith::RunOutcome::kClean) {
                            progress_fraction = 1.0f;
                            progress_label = safe_retry_state.RetryAttempted()
                                                 ? "Complete (Safe Mode)"
                                                 : "Complete (100%)";
                            crash_banner = {};
                            retry_logs_banner.clear();
                        } else if (run_res.outcome == lilith::RunOutcome::kStoppedByUser) {
                            progress_fraction = 0.0f;
                            progress_label = "Stopped";
                        } else {
                            progress_fraction = 1.0f;
                            progress_label = run_res.named_failure.empty()
                                                 ? ("Failed (exit " + std::to_string(run_res.exit_code) + ")")
                                                 : run_res.named_failure;
                            crash_banner = cls;
                            retry_logs_banner = safe_retry_state.FormatFailureSummary();
                            log_buffer.Push(lilith::LogSignal::kFail, "crash", retry_logs_banner);
                            if (!cls.actionable_warning.empty()) {
                                log_buffer.Push(lilith::LogSignal::kWarn, "crash", cls.actionable_warning);
                            }
                            if (win_events_thread.joinable()) {
                                win_events_thread.join();
                            }
                            win_events_thread = std::thread([&]() {
                                auto evs = lilith::QueryRecentDisplayEventsBounded(1500);
                                std::lock_guard<std::mutex> lock(win_events_mutex);
                                last_win_events = std::move(evs);
                            });
                        }
                    }
                } else {
                    if (run_res.outcome == lilith::RunOutcome::kClean) {
                        progress_fraction = 1.0f;
                        progress_label = "Complete (100%)";
                    } else if (run_res.outcome == lilith::RunOutcome::kStoppedByUser) {
                        progress_fraction = 0.0f;
                        progress_label = "Stopped";
                    } else {
                        progress_fraction = 1.0f;
                        progress_label = run_res.named_failure.empty()
                                             ? ("Failed (exit " + std::to_string(run_res.exit_code) + ")")
                                             : run_res.named_failure;
                    }
                }
            }
        } else {
            progress_fraction = 0.5f + 0.45f * (0.5f + 0.5f * std::sin(static_cast<float>(SDL_GetTicks()) * 0.003f));
            if (progress_label != "Running (Safe Mode)...") {
                progress_label = "Running...";
            }
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);
        ImGui::Begin(
            "LilithRoot",
            nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);

        ImDrawList* draw_list = ImGui::GetWindowDrawList();

        // Subtle tiled Blackwall icon background motif.
        if (motif_texture != nullptr) {
            const float tile_step = 72.0f * active_scale;
            const float tile_size = 28.0f * active_scale;
            for (float y = viewport->WorkPos.y + 12.0f; y < viewport->WorkPos.y + viewport->WorkSize.y; y += tile_step) {
                for (float x = viewport->WorkPos.x + 12.0f; x < viewport->WorkPos.x + viewport->WorkSize.x; x += tile_step) {
                    draw_list->AddImage(
                        reinterpret_cast<ImTextureID>(motif_texture),
                        ImVec2(x, y),
                        ImVec2(x + tile_size, y + tile_size));
                }
            }
        }

        const ImVec2 card_min(viewport->WorkPos.x + 24.0f * active_scale,
                              viewport->WorkPos.y + 24.0f * active_scale);
        const ImVec2 card_max(viewport->WorkPos.x + viewport->WorkSize.x - 24.0f * active_scale,
                              viewport->WorkPos.y + viewport->WorkSize.y - 24.0f * active_scale);
        draw_list->AddRectFilledMultiColor(
            card_min,
            card_max,
            ToImU32(lilith::Palette::kCardGradientTop),
            ToImU32(lilith::Palette::kCardGradientTop),
            ToImU32(lilith::Palette::kCardGradientBottom),
            ToImU32(lilith::Palette::kCardGradientBottom));
        draw_list->AddRect(card_min, card_max, ToImU32(lilith::Palette::kBorderCard),
                           lilith::Palette::kRadiusCard * active_scale);
        draw_list->AddRectFilled(
            card_min,
            ImVec2(card_min.x + lilith::Palette::kAccentBarWidth * active_scale, card_max.y),
            ToImU32(lilith::Palette::kAccentPrimary));
        DrawCornerBrackets(
            draw_list,
            card_min,
            card_max,
            14.0f * active_scale,
            1.5f * active_scale,
            ToImU32(lilith::Palette::kBorderFocus));

        ImGui::SetCursorScreenPos(ImVec2(card_min.x + 24.0f * active_scale, card_min.y + 20.0f * active_scale));
        ImGui::BeginGroup();

        ImGui::TextColored(ToImVec4(lilith::Palette::kTextPrimary), "LILITH // BLACKWALL LAUNCHER");
        ImGui::SameLine();
        ImGui::TextColored(ToImVec4(lilith::Palette::kTextMuted), "v%s (%.0f%% DPI)",
                           lilith::kVersionString, active_scale * 100.0f);

        // Non-gating Doctor status line (FAC-1..FAC-3).
        {
            std::lock_guard<std::mutex> lock(doctor_state.mutex);
            if (doctor_state.ready && doctor_state.report.valid) {
                const auto& dr = doctor_state.report;
                const ImVec4 badge_col = dr.overall_pass
                                             ? ToImVec4(lilith::Palette::kSignalPass)
                                             : ToImVec4(lilith::Palette::kSignalWarn);
                const std::uint64_t vram_mib = dr.dedicated_vram_bytes / (1024ULL * 1024ULL);
                ImGui::TextColored(badge_col, "[DOCTOR %s]", dr.overall_pass ? "PASS" : "WARN");
                ImGui::SameLine();
                ImGui::TextColored(ToImVec4(lilith::Palette::kTextSecondary),
                                   "%s | %llu MiB VRAM | Profile: %s",
                                   dr.adapter_description.c_str(),
                                   static_cast<unsigned long long>(vram_mib),
                                   dr.recommended_profile.c_str());
            } else {
                ImGui::TextColored(ToImVec4(lilith::Palette::kTextSecondary),
                                   "Select a title package folder to prepare and launch.");
            }
        }

        ImGui::Spacing();
        if (cfg.package_dir.empty()) {
            ImGui::TextColored(ToImVec4(lilith::Palette::kTextMuted), "Package: (none selected)");
        } else {
            std::string pkg_err;
            const bool pkg_ok = lilith::ValidatePackageDirectory(cfg.package_dir, pkg_err);
            ImGui::TextColored(
                pkg_ok ? ToImVec4(lilith::Palette::kSignalPass) : ToImVec4(lilith::Palette::kSignalFail),
                pkg_ok ? "[VALID]" : "[INVALID]");
            ImGui::SameLine();
            ImGui::TextColored(ToImVec4(lilith::Palette::kTextSecondary), "%s", cfg.package_dir.c_str());
        }

        ImGui::Spacing();
        const bool is_running = child_runner.IsRunning();

        // Control 1: Browse Game Folder
        ImGui::BeginDisabled(is_running);
        if (ImGui::Button("Browse Game Folder")) {
            SDL_ShowOpenFolderDialog(OnFolderDialogResult, &folder_dialog, window,
                                     cfg.package_dir.empty() ? nullptr : cfg.package_dir.c_str(), false);
        }
        ImGui::SameLine();

        // Control 2: Recompile (warm-pipeline-cache)
        if (ImGui::Button("Recompile")) {
            const std::filesystem::path book_dir = std::filesystem::path(cfg.cache_root) / "pipeline-book";
            std::error_code ec;
            if (!std::filesystem::exists(book_dir, ec)) {
                progress_fraction = 0.0f;
                progress_label = "no-book";
                log_buffer.Push(lilith::LogSignal::kWarn, "warmup",
                                "no-book: no recorded pipeline book at " + book_dir.string());
            } else {
                const std::filesystem::path logs_dir = std::filesystem::path(cfg.data_root) / "logs";
                const lilith::EnvBuildResult env_res =
                    lilith::BuildChildEnvironment(cfg, lilith::CaptureProcessEnvironment(), logs_dir);
                const lilith::StageCommand cmd =
                    lilith::BuildStageCommand(lilith::LaunchStage::kWarmup, cfg, book_dir, false);
                std::string spawn_err;
                if (child_runner.Start(cmd, env_res, logs_dir, log_buffer, false, spawn_err)) {
                    progress_fraction = 0.2f;
                    progress_label = "Running...";
                    cfg.last_warmup_env_hash = env_res.env_hash;
                    cfg.last_warmup_utc = lilith::CurrentUtcTimestampIso();
                } else {
                    log_buffer.Push(lilith::LogSignal::kFail, "warmup", spawn_err);
                }
            }
        }
        ImGui::EndDisabled();

        ImGui::SameLine();
        // Control 4: Play / Stop
        ImGui::PushStyleColor(ImGuiCol_Button, ToImVec4(lilith::Palette::kAccentPrimary));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ToImVec4(lilith::Palette::kAccentHover));
        if (!is_running) {
            if (ImGui::Button("Play")) {
                std::vector<std::string> errs;
                lilith::ConfigValidationOptions play_opts = val_opts;
                play_opts.require_runner_path = true;
                play_opts.require_package_dir = true;
                if (!lilith::ValidateConfigForSave(cfg, play_opts, errs)) {
                    for (const auto& e : errs) {
                        log_buffer.Push(lilith::LogSignal::kFail, "play", e);
                    }
                    progress_label = "Validation failed";
                } else {
                    const std::filesystem::path logs_dir = std::filesystem::path(cfg.data_root) / "logs";
                    crash_banner = {};
                    retry_logs_banner.clear();
                    {
                        std::lock_guard<std::mutex> lock(win_events_mutex);
                        last_win_events.clear();
                    }
                    safe_retry_state.BeginPlaySession(cfg.safe_mode, cfg.auto_safe_mode_retry, unclean_prev_banner);
                    unclean_prev_banner = false;
                    std::string marker_err;
                    lilith::WriteUncleanEndMarker(
                        logs_dir, lilith::CurrentUtcTimestampCompact(), cfg.safe_mode, marker_err);
                    const lilith::EnvBuildResult env_res =
                        lilith::BuildChildEnvironment(cfg, lilith::CaptureProcessEnvironment(), logs_dir);
                    const lilith::StageCommand cmd =
                        lilith::BuildStageCommand(lilith::LaunchStage::kPlay, cfg);
                    std::string spawn_err;
                    if (child_runner.Start(cmd, env_res, logs_dir, log_buffer, false, spawn_err)) {
                        active_run_is_play = true;
                        progress_fraction = 0.25f;
                        progress_label = cfg.safe_mode ? "Running (Safe Mode)..." : "Running...";
                    } else {
                        lilith::ClearUncleanEndMarker(logs_dir);
                        log_buffer.Push(lilith::LogSignal::kFail, "play", spawn_err);
                    }
                }
            }
        } else {
            if (ImGui::Button("Stop")) {
                log_buffer.Push(lilith::LogSignal::kWarn, "lilith", "Stop requested by user...");
                child_runner.RequestStop(2000);
            }
        }
        ImGui::PopStyleColor(2);

        ImGui::Spacing();
        // Control 3: 999px Pill Progress Bar
        {
            const ImVec2 bar_pos = ImGui::GetCursorScreenPos();
            const ImVec2 bar_size(460.0f * active_scale, 22.0f * active_scale);
            DrawPillProgressBar(draw_list, bar_pos, bar_size, progress_fraction, progress_label.c_str(), active_scale);
            ImGui::Dummy(bar_size);
        }

        ImGui::Spacing();
        // Safe-Mode toggles (SAFE-1..SAFE-4, CRASH-3)
        ImGui::BeginDisabled(is_running);
        bool cfg_toggled = false;
        if (ImGui::Checkbox("Safe Mode", &cfg.safe_mode)) {
            cfg_toggled = true;
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Auto-Retry Safe Mode", &cfg.auto_safe_mode_retry)) {
            cfg_toggled = true;
        }
        if (cfg.dred_enabled) {
            ImGui::SameLine();
            ImGui::TextColored(ToImVec4(lilith::Palette::kSignalWarn),
                               "[DRED ARMED: %d]", cfg.dred_countdown);
        }
        if (cfg_toggled) {
            std::vector<std::string> save_errs;
            lilith::SaveConfigToFile(config_path, cfg, val_opts, save_errs);
        }
        ImGui::EndDisabled();

        // Crash / Unclean-End Status Banner (CRASH-1, CRASH-5, CRASH-6, SAFE-2)
        if (unclean_prev_banner) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ToImVec4(lilith::Palette::kSurfaceElevated));
            ImGui::BeginChild("CrashBanner", ImVec2(card_max.x - card_min.x - 48.0f * active_scale, 46.0f * active_scale), true);
            ImGui::TextColored(ToImVec4(lilith::Palette::kSignalWarn),
                               "[UNCLEAN END] Previous session ended uncleanly. Safe Mode is recommended.");
            ImGui::SameLine();
            if (ImGui::SmallButton("Enable Safe Mode")) {
                cfg.safe_mode = true;
                unclean_prev_banner = false;
                std::vector<std::string> save_errs;
                lilith::SaveConfigToFile(config_path, cfg, val_opts, save_errs);
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
        } else if (crash_banner.matched && crash_banner.crash_class != "clean-exit") {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ToImVec4(lilith::Palette::kSurfaceElevated));
            ImGui::BeginChild("CrashBanner", ImVec2(card_max.x - card_min.x - 48.0f * active_scale, 76.0f * active_scale), true);
            ImGui::TextColored(ToImVec4(lilith::Palette::kSignalFail),
                               "[CRASH: %s (%s)] %s",
                               crash_banner.crash_class.c_str(),
                               crash_banner.confidence.c_str(),
                               crash_banner.evidence_line.c_str());
            if (!crash_banner.actionable_warning.empty()) {
                ImGui::TextColored(ToImVec4(lilith::Palette::kSignalWarn), "%s",
                                   crash_banner.actionable_warning.c_str());
            }
            if (!retry_logs_banner.empty()) {
                ImGui::TextColored(ToImVec4(lilith::Palette::kTextSecondary), "%s",
                                   retry_logs_banner.c_str());
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
        }

        ImGui::Spacing();
        if (ImGui::Button(show_log_drawer ? "Hide Log Drawer" : "Show Log Drawer")) {
            show_log_drawer = !show_log_drawer;
        }
        ImGui::SameLine();
        if (ImGui::Button("Export Support Zip")) {
            std::filesystem::path zip_path;
            std::filesystem::path bundle_dir;
            std::string export_err;
            std::string doc_raw;
            {
                std::lock_guard<std::mutex> lock(doctor_state.mutex);
                doc_raw = doctor_state.raw_json;
            }
            std::vector<lilith::WindowsEventRecord> win_evs;
            {
                std::lock_guard<std::mutex> lock(win_events_mutex);
                win_evs = last_win_events;
            }
            if (lilith::ExportSupportBundleZip(
                    cfg.data_root, cfg, log_buffer.Snapshot(), doc_raw, win_evs,
                    zip_path, bundle_dir, export_err)) {
                log_buffer.Push(lilith::LogSignal::kPass, "diagnostics",
                                "Exported local support zip: " + zip_path.string() +
                                " (manifest: " + (bundle_dir / "manifest.json").string() + ")");
            } else {
                log_buffer.Push(lilith::LogSignal::kFail, "diagnostics", export_err);
            }
        }

        if (show_log_drawer) {
            const float avail_h = (std::max)(120.0f * active_scale, card_max.y - ImGui::GetCursorScreenPos().y - 24.0f * active_scale);
            const float avail_w = (std::max)(240.0f * active_scale, card_max.x - card_min.x - 48.0f * active_scale);
            ImGui::BeginChild("LogDrawer", ImVec2(avail_w, avail_h), true);
            const auto entries = log_buffer.Snapshot();
            for (const auto& entry : entries) {
                ImGui::TextColored(SignalToImVec4(entry.signal), "[%s]", lilith::LogSignalTag(entry.signal));
                ImGui::SameLine();
                ImGui::TextUnformatted(entry.text.c_str());
            }
            if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) {
                ImGui::SetScrollHereY(1.0f);
            }
            ImGui::EndChild();
        }

        ImGui::EndGroup();
        ImGui::End();
        ImGui::Render();

        SDL_SetRenderDrawColorFloat(renderer, clear_rgba[0], clear_rgba[1], clear_rgba[2], clear_rgba[3]);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }

    if (doctor_thread.joinable()) {
        doctor_thread.join();
    }
    if (win_events_thread.joinable()) {
        win_events_thread.join();
    }
    if (motif_texture != nullptr) {
        SDL_DestroyTexture(motif_texture);
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
