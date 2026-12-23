// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lilith_scaffold.hpp"

#include <SDL3/SDL.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include <cmath>
#include <cstdio>
#include <string>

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
    style.FramePadding = ImVec2(12.0f, 8.0f);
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

void DrawCornerBrackets(ImDrawList* draw_list, ImVec2 min, ImVec2 max, float len, float thickness, ImU32 color) {
    // Top-left
    draw_list->AddLine(min, ImVec2(min.x + len, min.y), color, thickness);
    draw_list->AddLine(min, ImVec2(min.x, min.y + len), color, thickness);
    // Top-right
    draw_list->AddLine(ImVec2(max.x - len, min.y), ImVec2(max.x, min.y), color, thickness);
    draw_list->AddLine(ImVec2(max.x, min.y), ImVec2(max.x, min.y + len), color, thickness);
    // Bottom-left
    draw_list->AddLine(ImVec2(min.x, max.y - len), ImVec2(min.x, max.y), color, thickness);
    draw_list->AddLine(ImVec2(min.x, max.y), ImVec2(min.x + len, max.y), color, thickness);
    // Bottom-right
    draw_list->AddLine(ImVec2(max.x - len, max.y), ImVec2(max.x, max.y), color, thickness);
    draw_list->AddLine(ImVec2(max.x, max.y - len), ImVec2(max.x, max.y), color, thickness);
}

}  // namespace

int main(int argc, char** argv) {
    std::string cli_error;
    const lilith::CliAction action = lilith::ParseCliArgs(argc, argv, cli_error);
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

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "lilith: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    constexpr int kBaseWidth = 960;
    constexpr int kBaseHeight = 600;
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

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;

    float active_scale = lilith::ClampDpiScale(SDL_GetWindowDisplayScale(window));
    ApplyBlackwallDesignSystem(ImGui::GetStyle(), active_scale);
    io.FontGlobalScale = active_scale;

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    bool running = true;
    bool show_log_drawer = false;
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
                running = false;
            } else if (event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED &&
                       event.window.windowID == SDL_GetWindowID(window)) {
                const float next_scale = lilith::ClampDpiScale(SDL_GetWindowDisplayScale(window));
                if (std::fabs(next_scale - active_scale) > 0.01f) {
                    active_scale = next_scale;
                    ApplyBlackwallDesignSystem(ImGui::GetStyle(), active_scale);
                    io.FontGlobalScale = active_scale;
                }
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
        draw_list->AddRect(card_min, card_max, ToImU32(lilith::Palette::kBorderCard), lilith::Palette::kRadiusCard * active_scale);
        draw_list->AddRectFilled(
            card_min,
            ImVec2(card_min.x + lilith::Palette::kAccentBarWidth * active_scale, card_max.y),
            ToImU32(lilith::Palette::kAccentPrimary));
        DrawCornerBrackets(
            draw_list,
            card_min,
            card_max,
            12.0f * active_scale,
            1.5f * active_scale,
            ToImU32(lilith::Palette::kBorderFocus));

        ImGui::SetCursorScreenPos(ImVec2(card_min.x + 24.0f * active_scale, card_min.y + 20.0f * active_scale));
        ImGui::BeginGroup();
        ImGui::TextColored(ToImVec4(lilith::Palette::kTextPrimary), "LILITH // BLACKWALL LAUNCHER");
        ImGui::SameLine();
        ImGui::TextColored(ToImVec4(lilith::Palette::kTextMuted), "v%s (%.0f%% DPI)", lilith::kVersionString, active_scale * 100.0f);
        ImGui::Spacing();
        ImGui::TextColored(ToImVec4(lilith::Palette::kTextSecondary), "Select a title package folder to prepare and launch.");
        ImGui::Spacing();

        ImGui::Button("Browse Game Folder");
        ImGui::SameLine();
        ImGui::Button("Recompile");
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, ToImVec4(lilith::Palette::kAccentPrimary));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ToImVec4(lilith::Palette::kAccentHover));
        ImGui::Button("Play");
        ImGui::PopStyleColor(2);

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ToImVec4(lilith::Palette::kProgressTrack));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, lilith::Palette::kRadiusPill * active_scale);
        ImGui::ProgressBar(0.0f, ImVec2(420.0f * active_scale, 18.0f * active_scale), "Idle");
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();

        ImGui::Spacing();
        if (ImGui::Button(show_log_drawer ? "Hide Log Drawer" : "Show Log Drawer")) {
            show_log_drawer = !show_log_drawer;
        }
        if (show_log_drawer) {
            ImGui::BeginChild("LogDrawer", ImVec2(0.0f, 160.0f * active_scale), true);
            ImGui::TextColored(ToImVec4(lilith::Palette::kSignalInfo), "[INFO] Lilith %s initialized.", lilith::kVersionString);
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

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
