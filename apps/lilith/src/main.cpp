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

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

constexpr int kDefaultBaseWidth = 1160;
constexpr int kDefaultBaseHeight = 720;
constexpr int kMinBaseWidth = 960;
constexpr int kMinBaseHeight = 620;

// Blackwall Obsidian & Crimson glass palette.
constexpr std::uint32_t kColBg = 0x060608FFU;
constexpr std::uint32_t kColSurfaceGlass = 0x101015FFU;
constexpr std::uint32_t kColTrack = 0x0C0C10FFU;
constexpr std::uint32_t kColRowHover = 0x1C1C23FFU;
constexpr std::uint32_t kColInputBg = 0x16161DFFU;
constexpr std::uint32_t kColBorderSoft = 0x262630FFU;
constexpr std::uint32_t kColWhite = 0xF2F2F7FFU;
constexpr std::uint32_t kColInkDark = 0x0A0A0DFFU;
constexpr std::uint32_t kColTextMuted = 0x90909BFFU;
constexpr std::uint32_t kColTextSub = 0xC6C6D0FFU;
constexpr std::uint32_t kColCrimson = 0xE50914FFU;
constexpr std::uint32_t kColCrimsonHot = 0xFF2430FFU;
constexpr std::uint32_t kColCrimsonDeep = 0x5E0B13FFU;
constexpr std::uint32_t kColOk = 0x4ADE80FFU;
constexpr std::uint32_t kColWarn = 0xFBBF24FFU;
constexpr std::uint32_t kColInfo = 0x22D3EEFFU;
constexpr std::uint32_t kColFail = 0xF87171FFU;
constexpr std::uint32_t kColStage = 0xE879F9FFU;

enum class TopTab {
    kPlay = 0,
    kSettings = 1,
    kEngines = 2,
    kSystem = 3,
    kTools = 4,
};

enum class SettingsSubTab {
    kGraphics = 0,
    kPaths = 1,
    kSafety = 2,
};

enum class SystemSubTab {
    kHealth = 0,
    kConsole = 1,
};

enum class ConsoleFilter {
    kAll = 0,
    kWarnings = 1,
    kErrors = 2,
};

struct FontSet {
    ImFont* body = nullptr;
    ImFont* body_bold = nullptr;
    ImFont* small = nullptr;
    ImFont* title = nullptr;
    ImFont* page = nullptr;
    ImFont* hero = nullptr;
    ImFont* mono = nullptr;
};

ImVec4 Rgba(std::uint32_t rgba, float alpha_mul = 1.0f) {
    float c[4] = {};
    lilith::RgbaToFloat4(rgba, c);
    c[3] *= alpha_mul;
    return ImVec4(c[0], c[1], c[2], c[3]);
}

ImU32 Col(std::uint32_t rgba, float alpha_mul = 1.0f) {
    return ImGui::ColorConvertFloat4ToU32(Rgba(rgba, alpha_mul));
}

ImVec4 SignalVec4(lilith::LogSignal sig) {
    switch (sig) {
        case lilith::LogSignal::kInfo: return Rgba(kColInfo);
        case lilith::LogSignal::kWarn: return Rgba(kColWarn);
        case lilith::LogSignal::kStage: return Rgba(kColStage);
        case lilith::LogSignal::kPass: return Rgba(kColOk);
        case lilith::LogSignal::kFail:
        case lilith::LogSignal::kStderr: return Rgba(kColFail);
        case lilith::LogSignal::kStdout: return Rgba(kColWhite);
    }
    return Rgba(kColWhite);
}

void ApplyBlackwallStyle(ImGuiStyle& style, float scale) {
    style = ImGuiStyle();
    ImGui::StyleColorsDark(&style);
    style.WindowRounding = 0.0f;
    style.ChildRounding = 16.0f;
    style.PopupRounding = 14.0f;
    style.FrameRounding = 10.0f;
    style.GrabRounding = 999.0f;
    style.ScrollbarRounding = 999.0f;
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f;
    style.WindowPadding = ImVec2(0.0f, 0.0f);
    style.FramePadding = ImVec2(14.0f, 9.0f);
    style.ItemSpacing = ImVec2(10.0f, 8.0f);
    style.ScrollbarSize = 6.0f;

    style.Colors[ImGuiCol_WindowBg] = Rgba(kColBg);
    style.Colors[ImGuiCol_ChildBg] = Rgba(kColSurfaceGlass, 0.86f);
    style.Colors[ImGuiCol_PopupBg] = Rgba(0x14141AFFU, 0.96f);
    style.Colors[ImGuiCol_Border] = Rgba(0xFFFFFF20U);
    style.Colors[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    style.Colors[ImGuiCol_FrameBg] = Rgba(kColInputBg);
    style.Colors[ImGuiCol_FrameBgHovered] = Rgba(0x1E1E27FFU);
    style.Colors[ImGuiCol_FrameBgActive] = Rgba(0x262630FFU);
    style.Colors[ImGuiCol_Text] = Rgba(kColWhite);
    style.Colors[ImGuiCol_TextDisabled] = Rgba(kColTextMuted);
    style.Colors[ImGuiCol_Button] = Rgba(kColInputBg);
    style.Colors[ImGuiCol_ButtonHovered] = Rgba(0x23232DFFU);
    style.Colors[ImGuiCol_ButtonActive] = Rgba(0x2E2E3AFFU);
    style.Colors[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    style.Colors[ImGuiCol_ScrollbarGrab] = Rgba(0xFFFFFF28U);
    style.Colors[ImGuiCol_ScrollbarGrabHovered] = Rgba(0xFFFFFF44U);
    style.Colors[ImGuiCol_ScrollbarGrabActive] = Rgba(kColCrimson);
    style.Colors[ImGuiCol_Header] = Rgba(0x202029FFU);
    style.Colors[ImGuiCol_HeaderHovered] = Rgba(0x2A2A36FFU);
    style.Colors[ImGuiCol_HeaderActive] = Rgba(kColCrimson, 0.35f);
    style.Colors[ImGuiCol_NavHighlight] = Rgba(kColCrimson);
    style.Colors[ImGuiCol_TextSelectedBg] = Rgba(kColCrimson, 0.35f);

    style.ScaleAllSizes(lilith::ClampDpiScale(scale));
}

ImFont* LoadFont(ImGuiIO& io, const char* const* list, std::size_t n, float px) {
    std::error_code ec;
    for (std::size_t i = 0; i < n; ++i) {
        if (std::filesystem::exists(list[i], ec) && !ec) {
            ImFontConfig fc;
            fc.SizePixels = px;
            fc.OversampleH = 2;
            fc.OversampleV = 2;
            if (ImFont* f = io.Fonts->AddFontFromFileTTF(list[i], px, &fc)) {
                return f;
            }
        }
    }
    return nullptr;
}

FontSet RebuildFonts(ImGuiIO& io, SDL_Renderer* renderer, float layout_scale, float density, bool recreate) {
    io.Fonts->Clear();
    const float rs = lilith::ClampDpiScale(layout_scale * density);
#if defined(_WIN32)
    const char* reg[] = {"C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\arial.ttf"};
    const char* semi[] = {"C:\\Windows\\Fonts\\seguisb.ttf", "C:\\Windows\\Fonts\\segoeuib.ttf", "C:\\Windows\\Fonts\\arialbd.ttf"};
    const char* bold[] = {"C:\\Windows\\Fonts\\segoeuib.ttf", "C:\\Windows\\Fonts\\seguisb.ttf", "C:\\Windows\\Fonts\\arialbd.ttf"};
    const char* mono[] = {"C:\\Windows\\Fonts\\consola.ttf", "C:\\Windows\\Fonts\\lucon.ttf"};
#else
    const char* reg[] = {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf"};
    const char* semi[] = {"/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf"};
    const char* bold[] = {"/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf"};
    const char* mono[] = {"/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", "/usr/share/fonts/TTF/DejaVuSansMono.ttf"};
#endif

    FontSet f;
    f.body = LoadFont(io, reg, std::size(reg), std::round(14.5f * rs));
    if (f.body == nullptr) {
        ImFontConfig fc;
        fc.SizePixels = std::round(14.5f * rs);
        f.body = io.Fonts->AddFontDefault(&fc);
    }
    f.body_bold = LoadFont(io, semi, std::size(semi), std::round(14.5f * rs));
    if (f.body_bold == nullptr) f.body_bold = f.body;
    f.small = LoadFont(io, reg, std::size(reg), std::round(12.2f * rs));
    if (f.small == nullptr) f.small = f.body;
    f.title = LoadFont(io, bold, std::size(bold), std::round(17.5f * rs));
    if (f.title == nullptr) f.title = f.body_bold;
    f.page = LoadFont(io, bold, std::size(bold), std::round(30.0f * rs));
    if (f.page == nullptr) f.page = f.title;
    f.hero = LoadFont(io, bold, std::size(bold), std::round(40.0f * rs));
    if (f.hero == nullptr) f.hero = f.page;
    f.mono = LoadFont(io, mono, std::size(mono), std::round(12.5f * rs));
    if (f.mono == nullptr) f.mono = f.body;

    io.Fonts->Build();
    io.FontGlobalScale = 1.0f / lilith::ClampDpiScale(density);
    if (recreate && renderer != nullptr) {
        ImGui_ImplSDLRenderer3_DestroyDeviceObjects();
        ImGui_ImplSDLRenderer3_CreateDeviceObjects();
    }
    return f;
}

void EnableDarkTitleBar(SDL_Window* window) {
#if defined(_WIN32)
    if (window == nullptr) return;
    HWND hwnd = static_cast<HWND>(
        SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (hwnd == nullptr) return;
    HMODULE dwmapi = LoadLibraryA("dwmapi.dll");
    if (dwmapi == nullptr) return;
    using Fn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    if (auto fn = reinterpret_cast<Fn>(GetProcAddress(dwmapi, "DwmSetWindowAttribute"))) {
        const BOOL on = TRUE;
        fn(hwnd, 20, &on, sizeof(on));
        const DWORD round_pref = 2; // DWMWCP_ROUND
        fn(hwnd, 33, &round_pref, sizeof(round_pref));
    }
    FreeLibrary(dwmapi);
#else
    (void)window;
#endif
}

struct HitRect {
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    bool Contains(float x, float y) const { return x >= x0 && x <= x1 && y >= y0 && y <= y1; }
};

struct HitTestState {
    float drag_bar_h = 68.0f;
    float resize_margin = 6.0f;
    bool maximized = false;
    HitRect nav_rect{};
    HitRect eng_rect{};
    HitRect win_btns_rect{};
};

SDL_HitTestResult SDLCALL LilithHitTest(SDL_Window* win, const SDL_Point* pt, void* data) {
    const auto* st = static_cast<const HitTestState*>(data);
    if (win == nullptr || pt == nullptr || st == nullptr) return SDL_HITTEST_NORMAL;
    int w = 0, h = 0;
    SDL_GetWindowSize(win, &w, &h);
    const float x = static_cast<float>(pt->x);
    const float y = static_cast<float>(pt->y);

    if (!st->maximized && w > 0 && h > 0) {
        const float m = st->resize_margin;
        const bool left = x < m;
        const bool right = x >= static_cast<float>(w) - m;
        const bool top = y < m;
        const bool bottom = y >= static_cast<float>(h) - m;
        if (top && left) return SDL_HITTEST_RESIZE_TOPLEFT;
        if (top && right) return SDL_HITTEST_RESIZE_TOPRIGHT;
        if (bottom && left) return SDL_HITTEST_RESIZE_BOTTOMLEFT;
        if (bottom && right) return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
        if (top) return SDL_HITTEST_RESIZE_TOP;
        if (bottom) return SDL_HITTEST_RESIZE_BOTTOM;
        if (left) return SDL_HITTEST_RESIZE_LEFT;
        if (right) return SDL_HITTEST_RESIZE_RIGHT;
    }

    if (y < st->drag_bar_h) {
        if (st->nav_rect.Contains(x, y) || st->eng_rect.Contains(x, y) || st->win_btns_rect.Contains(x, y)) {
            return SDL_HITTEST_NORMAL;
        }
        return SDL_HITTEST_DRAGGABLE;
    }
    return SDL_HITTEST_NORMAL;
}

bool DrawWindowControlButton(const char* id, int kind, bool maximized, ImVec2 pos, ImVec2 sz, float s) {
    // kind: 0 = minimize, 1 = maximize/restore, 2 = close
    ImGui::SetCursorScreenPos(pos);
    ImGui::PushID(id);
    const bool clicked = ImGui::InvisibleButton("wbtn", sz);
    const bool hov = ImGui::IsItemHovered();
    const bool act = ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(pos.x + sz.x, pos.y + sz.y);
    if (hov || act) {
        const std::uint32_t bg_col = (kind == 2) ? (act ? 0x9E0810FFU : kColCrimson) : kColWhite;
        const float bg_a = (kind == 2) ? 0.90f : (act ? 0.18f : 0.11f);
        dl->AddRectFilled(pos, p1, Col(bg_col, bg_a), 8.0f * s);
    }
    const ImU32 fg = Col(hov ? kColWhite : kColTextSub, hov ? 1.0f : 0.90f);
    const ImVec2 c(pos.x + sz.x * 0.5f, pos.y + sz.y * 0.5f);
    const float r = 4.6f * s;
    const float sw = (std::max)(1.0f, 1.25f * s);
    if (kind == 0) {
        dl->AddLine(ImVec2(c.x - r, c.y + 0.5f * s), ImVec2(c.x + r, c.y + 0.5f * s), fg, sw);
    } else if (kind == 1) {
        if (maximized) {
            dl->AddRect(ImVec2(c.x - r + 2.0f * s, c.y - r), ImVec2(c.x + r, c.y + r - 2.0f * s), fg, 1.0f * s, 0, sw);
            dl->AddRectFilled(ImVec2(c.x - r, c.y - r + 2.0f * s), ImVec2(c.x + r - 2.0f * s, c.y + r), Col(kColBg, 0.55f), 1.0f * s);
            dl->AddRect(ImVec2(c.x - r, c.y - r + 2.0f * s), ImVec2(c.x + r - 2.0f * s, c.y + r), fg, 1.0f * s, 0, sw);
        } else {
            dl->AddRect(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), fg, 1.0f * s, 0, sw);
        }
    } else {
        dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), fg, sw);
        dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), fg, sw);
    }
    ImGui::PopID();
    return clicked;
}

SDL_Surface* CreateIcon() {
    constexpr int kS = 32;
    SDL_Surface* surf = SDL_CreateSurface(kS, kS, SDL_PIXELFORMAT_RGBA32);
    if (surf == nullptr) return nullptr;
    SDL_FillSurfaceRect(surf, nullptr, 0xFF100E0DU);
    auto* px = static_cast<std::uint32_t*>(surf->pixels);
    const int p = surf->pitch / 4;
    auto put = [&](int x, int y, std::uint32_t c) {
        if (x >= 0 && x < kS && y >= 0 && y < kS) px[y * p + x] = c;
    };
    for (int i = 1; i < kS - 1; ++i) {
        put(i, 1, 0xFF342C2AU);
        put(i, kS - 2, 0xFF342C2AU);
        put(1, i, 0xFF342C2AU);
        put(kS - 2, i, 0xFF342C2AU);
    }
    for (int y = 6; y < 26; ++y)
        for (int x = 7; x < 11; ++x) put(x, y, 0xFF1409E5U);
    for (int y = 6; y < 10; ++y)
        for (int x = 14; x < 25; ++x) put(x, y, 0xFFF7F2F2U);
    for (int y = 14; y < 18; ++y)
        for (int x = 14; x < 22; ++x) put(x, y, 0xFFF7F2F2U);
    for (int y = 22; y < 26; ++y)
        for (int x = 14; x < 25; ++x) put(x, y, 0xFFF7F2F2U);
    return surf;
}

void DrawSmallBrandMark(ImDrawList* dl, ImVec2 pos, float sz) {
    const float r = sz * 0.28f;
    dl->AddRectFilled(pos, ImVec2(pos.x + sz, pos.y + sz), Col(kColCrimson), r);
    dl->AddRectFilledMultiColor(pos, ImVec2(pos.x + sz, pos.y + sz),
                                Col(kColCrimsonHot, 0.45f), Col(kColCrimson, 0.0f),
                                Col(0x00000000U), Col(0x00000000U));
    dl->AddRectFilled(ImVec2(pos.x + sz * 0.25f, pos.y + sz * 0.22f),
                      ImVec2(pos.x + sz * 0.38f, pos.y + sz * 0.78f), Col(kColWhite), 1.5f);
    dl->AddRectFilled(ImVec2(pos.x + sz * 0.46f, pos.y + sz * 0.22f),
                      ImVec2(pos.x + sz * 0.77f, pos.y + sz * 0.33f), Col(kColWhite), 1.5f);
    dl->AddRectFilled(ImVec2(pos.x + sz * 0.46f, pos.y + sz * 0.44f),
                      ImVec2(pos.x + sz * 0.69f, pos.y + sz * 0.55f), Col(kColWhite), 1.5f);
    dl->AddRectFilled(ImVec2(pos.x + sz * 0.46f, pos.y + sz * 0.67f),
                      ImVec2(pos.x + sz * 0.77f, pos.y + sz * 0.78f), Col(kColWhite), 1.5f);
}

void DrawAmbientBackdrop(ImDrawList* dl, ImVec2 w0, ImVec2 w1, float s, bool hero_mode, float time_s) {
    const float w = w1.x - w0.x;
    const float h = w1.y - w0.y;
    const float pulse = 0.92f + 0.08f * std::sin(time_s * 1.15f);

    // Rich obsidian -> deep crimson horizon base gradient.
    const std::uint32_t top_l = 0x050508FFU;
    const std::uint32_t top_r = 0x120609FFU;
    const std::uint32_t bot_l = 0x0B0507FFU;
    const std::uint32_t bot_r = hero_mode ? 0x26080EFFU : 0x12060AFFU;
    dl->AddRectFilledMultiColor(w0, w1, Col(top_l), Col(top_r), Col(bot_r), Col(bot_l));

    // Smooth radial crimson glow centered behind the monolith mark.
    const ImVec2 cx(w0.x + w * (hero_mode ? 0.33f : 0.25f),
                    w0.y + h * (hero_mode ? 0.47f : 0.44f));
    const float max_r = (std::min)(w, h) * (hero_mode ? 0.66f : 0.52f);
    const int rings = 14;
    for (int i = rings; i >= 1; --i) {
        const float t = static_cast<float>(i) / static_cast<float>(rings);
        const float a = (hero_mode ? 0.048f : 0.022f) * (1.0f - t * 0.75f) * pulse;
        dl->AddCircleFilled(cx, max_r * t, Col(kColCrimson, a), 64);
    }

    // Subtle specular cool-white core behind center beam.
    for (int i = 5; i >= 1; --i) {
        const float t = static_cast<float>(i) / 5.0f;
        const float a = (hero_mode ? 0.032f : 0.012f) * (1.0f - t * 0.7f);
        dl->AddCircleFilled(cx, max_r * 0.26f * t, Col(kColWhite, a), 48);
    }

    // Subtle starfield / obsidian dust dots (deterministic, zero RNG overhead).
    const int dust = 42;
    for (int i = 0; i < dust; ++i) {
        const float u = std::fmod(static_cast<float>(i) * 0.6180339f + 0.13f, 1.0f);
        const float v = std::fmod(static_cast<float>(i) * 0.3819660f + 0.07f, 0.78f);
        const float a = (0.08f + 0.10f * std::sin(time_s * 0.7f + static_cast<float>(i))) *
                        (hero_mode ? 1.0f : 0.4f);
        dl->AddCircleFilled(ImVec2(w0.x + u * w, w0.y + v * h), (i % 5 == 0 ? 1.8f : 1.0f) * s,
                            Col(i % 7 == 0 ? kColCrimsonHot : kColWhite, a), 8);
    }

    // Razor horizontal crimson light flare across the emblem horizon.
    const float beam_y = cx.y + 8.0f * s;
    const float ba = hero_mode ? 1.0f : 0.32f;
    dl->AddRectFilledMultiColor(
        ImVec2(w0.x, beam_y - 26.0f * s), ImVec2(w1.x, beam_y),
        Col(kColCrimson, 0.0f), Col(kColCrimson, 0.0f),
        Col(kColCrimson, 0.13f * ba * pulse), Col(kColCrimson, 0.06f * ba * pulse));
    dl->AddRectFilledMultiColor(
        ImVec2(w0.x, beam_y), ImVec2(w1.x, beam_y + 26.0f * s),
        Col(kColCrimson, 0.06f * ba * pulse), Col(kColCrimson, 0.13f * ba * pulse),
        Col(kColCrimson, 0.0f), Col(kColCrimson, 0.0f));
    dl->AddLine(ImVec2(w0.x + 20.0f * s, beam_y), ImVec2(w1.x - 20.0f * s, beam_y),
                Col(kColCrimsonHot, 0.40f * ba * pulse), 1.4f * s);
    dl->AddLine(ImVec2(cx.x - 220.0f * s, beam_y), ImVec2(cx.x + 220.0f * s, beam_y),
                Col(kColWhite, 0.48f * ba * pulse), 1.0f * s);

    // Monumental glass monolith "B" silhouette (original Blackwall art).
    const float eh = std::clamp(h * (hero_mode ? 0.50f : 0.39f), 260.0f * s, (hero_mode ? 460.0f : 340.0f) * s);
    const float ew = eh * 0.78f;
    const ImVec2 e0(cx.x - ew * 0.52f, cx.y - eh * 0.52f);
    const ImVec2 e1(e0.x + ew, e0.y + eh);
    const float er = 36.0f * s;
    const float glass_a = hero_mode ? 1.0f : 0.36f;

    // Outer smoked-glass shield frame with subtle specular rim.
    dl->AddRectFilledMultiColor(e0, e1,
                                Col(0x1E181CFFU, 0.56f * glass_a),
                                Col(0x3D1219FFU, 0.46f * glass_a),
                                Col(0x120A0DFFU, 0.60f * glass_a),
                                Col(0x121218FFU, 0.64f * glass_a));
    dl->AddRect(e0, e1, Col(kColWhite, 0.18f * glass_a), er, 0, 1.5f * s);
    dl->AddRect(ImVec2(e0.x + 4.0f * s, e0.y + 4.0f * s), ImVec2(e1.x - 4.0f * s, e1.y - 4.0f * s),
                Col(kColCrimsonHot, 0.18f * glass_a), er - 3.0f * s, 0, 1.0f * s);

    // Inner luminous crimson monolith spine.
    const float spine_x0 = e0.x + ew * 0.18f;
    const float spine_x1 = e0.x + ew * 0.34f;
    const float spine_y0 = e0.y + eh * 0.16f;
    const float spine_y1 = e0.y + eh * 0.84f;
    dl->AddRectFilled(ImVec2(spine_x0 - 6.0f * s, spine_y0 - 6.0f * s),
                      ImVec2(spine_x1 + 6.0f * s, spine_y1 + 6.0f * s),
                      Col(kColCrimson, 0.20f * glass_a * pulse), 14.0f * s);
    dl->AddRectFilledMultiColor(ImVec2(spine_x0, spine_y0), ImVec2(spine_x1, spine_y1),
                                Col(kColCrimsonHot, 0.92f * glass_a),
                                Col(kColCrimson, 0.85f * glass_a),
                                Col(kColCrimsonDeep, 0.90f * glass_a),
                                Col(kColCrimson, 0.95f * glass_a));
    dl->AddRect(ImVec2(spine_x0, spine_y0), ImVec2(spine_x1, spine_y1),
                Col(kColWhite, 0.32f * glass_a), 8.0f * s, 0, 1.0f * s);

    // Three stepped frosted-glass horizontal slabs.
    auto draw_slab = [&](float y0_frac, float y1_frac, float x1_frac, float tint_a) {
        const ImVec2 s0(e0.x + ew * 0.42f, e0.y + eh * y0_frac);
        const ImVec2 s1(e0.x + ew * x1_frac, e0.y + eh * y1_frac);
        dl->AddRectFilledMultiColor(s0, s1,
                                    Col(kColWhite, (0.28f + tint_a) * glass_a),
                                    Col(0xFFD6DAFFU, 0.14f * glass_a),
                                    Col(0x6E6E7EFFU, 0.08f * glass_a),
                                    Col(kColWhite, 0.18f * glass_a));
        dl->AddRect(s0, s1, Col(kColWhite, 0.34f * glass_a), 10.0f * s, 0, 1.2f * s);
    };
    draw_slab(0.16f, 0.32f, 0.84f, 0.04f);
    draw_slab(0.42f, 0.58f, 0.72f, 0.07f);
    draw_slab(0.68f, 0.84f, 0.84f, 0.02f);

    // Quiet bottom horizon reflection bars on the Play page.
    if (hero_mode) {
        const float base_y = e1.y + 34.0f * s;
        for (int i = 0; i < 5; ++i) {
            const float ry = base_y + static_cast<float>(i) * 14.0f * s;
            const float hw = (125.0f - static_cast<float>(i) * 19.0f) * s;
            const float rx_off = static_cast<float>((i % 2 == 0) ? -12 : 14) * s;
            dl->AddRectFilled(
                ImVec2(cx.x - hw + rx_off, ry),
                ImVec2(cx.x + hw + rx_off, ry + 4.0f * s),
                Col(i < 2 ? kColCrimsonHot : kColWhite, 0.16f - static_cast<float>(i) * 0.026f),
                3.0f * s);
        }
    }
}

bool DrawCapsuleToggle(const char* id, bool* value, float scale) {
    ImGui::PushID(id);
    const float w = 46.0f * scale;
    const float h = 25.0f * scale;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("tgl", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    if (clicked) *value = !(*value);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(p0.x + w, p0.y + h);
    const float r = h * 0.5f;
    const std::uint32_t track = *value ? (hovered ? kColCrimsonHot : kColCrimson)
                                       : (hovered ? 0x2F2F3BFFU : 0x23232DFFU);
    dl->AddRectFilled(p0, p1, Col(track), r);
    dl->AddRect(p0, p1, Col(*value ? kColCrimsonHot : kColWhite, *value ? 0.45f : 0.16f), r, 0, 1.0f);
    const float knob_r = (h - 6.0f * scale) * 0.5f;
    const float knob_x = *value ? (p1.x - 3.0f * scale - knob_r) : (p0.x + 3.0f * scale + knob_r);
    dl->AddCircleFilled(ImVec2(knob_x, p0.y + r), knob_r, Col(kColWhite), 24);
    ImGui::PopID();
    return clicked;
}

int DrawSegmentedControl(const char* id, const char* const* labels, int count, int current, float width, float height, float scale, ImFont* font) {
    ImGui::PushID(id);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + width, p0.y + height);
    const float r = height * 0.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, Col(kColTrack, 0.92f), r);
    dl->AddRect(p0, p1, Col(kColWhite, 0.12f), r, 0, 1.0f);

    const float pad = 3.5f * scale;
    const float seg_w = (width - pad * 2.0f) / static_cast<float>(count);
    int next = current;

    for (int i = 0; i < count; ++i) {
        const ImVec2 s0(p0.x + pad + seg_w * static_cast<float>(i), p0.y + pad);
        const ImVec2 s1(s0.x + seg_w, p1.y - pad);
        ImGui::SetCursorScreenPos(s0);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("seg", ImVec2(seg_w, height - pad * 2.0f))) {
            next = i;
        }
        const bool hov = ImGui::IsItemHovered();
        const bool sel = (i == current);
        if (sel) {
            dl->AddRectFilled(s0, s1, Col(kColWhite), (height - pad * 2.0f) * 0.5f);
        } else if (hov) {
            dl->AddRectFilled(s0, s1, Col(kColWhite, 0.08f), (height - pad * 2.0f) * 0.5f);
        }
        ImGui::PushFont(font);
        const ImVec2 ts = ImGui::CalcTextSize(labels[i]);
        dl->AddText(ImVec2(s0.x + (seg_w - ts.x) * 0.5f, s0.y + ((s1.y - s0.y) - ts.y) * 0.5f),
                    Col(sel ? kColInkDark : (hov ? kColWhite : kColTextSub)), labels[i]);
        ImGui::PopFont();
        ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y));
    ImGui::PopID();
    return next;
}

bool DrawBigPlayButton(const char* id, const char* label, ImVec2 sz, bool danger_stop, ImFont* font, float scale, bool white_style, bool show_icon = true) {
    ImGui::PushID(id);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("play_cta", sz);
    const bool hov = ImGui::IsItemHovered();
    const bool act = ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(p0.x + sz.x, p0.y + sz.y);
    const float r = sz.y * 0.5f;

    if (danger_stop) {
        dl->AddRectFilled(p0, p1, Col(act ? 0x9E0810FFU : hov ? kColCrimsonHot : kColCrimson), r);
        dl->AddRect(p0, p1, Col(kColWhite, 0.25f), r, 0, 1.0f);
    } else if (white_style) {
        if (hov) {
            dl->AddRectFilled(ImVec2(p0.x - 4.0f * scale, p0.y - 3.0f * scale),
                              ImVec2(p1.x + 4.0f * scale, p1.y + 4.0f * scale),
                              Col(kColCrimson, 0.28f), r + 4.0f * scale);
        }
        dl->AddRectFilled(p0, p1, Col(act ? 0xD8D8E2FFU : hov ? 0xFFFFFFFFU : kColWhite), r);
    } else {
        if (hov) {
            dl->AddRectFilled(ImVec2(p0.x - 3.0f * scale, p0.y - 2.0f * scale),
                              ImVec2(p1.x + 3.0f * scale, p1.y + 3.0f * scale),
                              Col(kColCrimson, 0.30f), r + 3.0f * scale);
        }
        dl->AddRectFilled(p0, p1, Col(act ? 0x9E0810FFU : hov ? kColCrimsonHot : kColCrimson), r);
    }

    const ImU32 fg = white_style && !danger_stop ? Col(kColInkDark) : Col(kColWhite);
    ImGui::PushFont(font);
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float icon_gap = show_icon ? (16.0f * scale) : 0.0f;
    const float sx = p0.x + (sz.x - (icon_gap + ts.x)) * 0.5f;
    const float cy = p0.y + sz.y * 0.5f;
    if (show_icon) {
        if (danger_stop) {
            dl->AddRectFilled(ImVec2(sx, cy - 5.0f * scale), ImVec2(sx + 10.0f * scale, cy + 5.0f * scale), fg, 2.0f * scale);
        } else {
            dl->AddTriangleFilled(ImVec2(sx, cy - 6.0f * scale), ImVec2(sx, cy + 6.0f * scale), ImVec2(sx + 10.5f * scale, cy), fg);
        }
    }
    dl->AddText(ImVec2(sx + icon_gap, cy - ts.y * 0.5f), fg, label);
    ImGui::PopFont();
    ImGui::PopID();
    return clicked;
}

bool DrawGhostPillButton(const char* id, const char* label, ImVec2 sz, bool active, float scale, ImFont* font) {
    (void)scale;
    ImGui::PushID(id);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("gb", sz);
    const bool hov = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(p0.x + sz.x, p0.y + sz.y);
    const float r = sz.y * 0.5f;
    dl->AddRectFilled(p0, p1, Col(active ? kColWhite : (hov ? 0x262632FFU : 0x16161DFFU), active ? 1.0f : 0.90f), r);
    dl->AddRect(p0, p1, Col(active ? kColWhite : (hov ? kColWhite : kColWhite), active ? 0.9f : (hov ? 0.28f : 0.14f)), r, 0, 1.0f);
    ImGui::PushFont(font);
    const ImVec2 ts = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(p0.x + (sz.x - ts.x) * 0.5f, p0.y + (sz.y - ts.y) * 0.5f),
                Col(active ? kColInkDark : (hov ? kColWhite : kColTextSub)), label);
    ImGui::PopFont();
    ImGui::PopID();
    return clicked;
}

void DrawChip(ImDrawList* dl, ImVec2 pos, const char* text, std::uint32_t col, ImFont* font, float scale, float* out_w = nullptr) {
    ImGui::PushFont(font);
    const ImVec2 ts = ImGui::CalcTextSize(text);
    const float px = 10.0f * scale;
    const float py = 4.0f * scale;
    const float w = ts.x + px * 2.0f;
    const float h = ts.y + py * 2.0f;
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), Col(col, 0.16f), h * 0.5f);
    dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), Col(col, 0.48f), h * 0.5f, 0, 1.0f);
    dl->AddText(ImVec2(pos.x + px, pos.y + py), Col(col), text);
    ImGui::PopFont();
    if (out_w != nullptr) *out_w = w;
}

void DrawSettingRowHeader(const char* title, const char* desc, float wrap_w, FontSet& fonts, float s) {
    ImGui::PushFont(fonts.body_bold);
    ImGui::TextColored(Rgba(kColWhite), "%s", title);
    ImGui::PopFont();
    if (desc != nullptr && desc[0] != '\0') {
        ImGui::PushFont(fonts.small);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap_w);
        ImGui::TextColored(Rgba(kColTextMuted), "%s", desc);
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
    }
    (void)s;
}

void DrawHairlineDivider(float width, float s) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + width, p.y), Col(kColWhite, 0.09f), 1.0f);
    ImGui::Dummy(ImVec2(0.0f, 12.0f * s));
}

std::string DerivePackageTitle(const std::string& package_dir) {
    if (package_dir.empty()) return "Blackwall";
    std::filesystem::path p(package_dir);
    std::string leaf = p.filename().string();
    if (leaf.empty()) leaf = p.parent_path().filename().string();
    if (leaf.empty()) return "Blackwall";
    return leaf;
}

std::filesystem::path DiscoverSiblingRunner(const char* argv0, std::string_view engine = "blackwall") {
    std::error_code ec;
    std::filesystem::path exe_dir;
#if defined(_WIN32)
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) { buf.clear(); break; }
        if (len < buf.size() - 1) { buf.resize(len); break; }
        if (buf.size() >= 32768) { buf.clear(); break; }
        buf.resize(buf.size() * 2, L'\0');
    }
    if (!buf.empty()) exe_dir = std::filesystem::path(buf).parent_path();
#else
    const std::filesystem::path self_exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !self_exe.empty()) exe_dir = self_exe.parent_path();
#endif
    if (exe_dir.empty() && argv0 != nullptr && argv0[0] != '\0') {
        exe_dir = std::filesystem::absolute(argv0, ec).parent_path();
    }
    if (!exe_dir.empty()) {
        const bool is_compat = (engine == "compatibility");
#if defined(_WIN32)
        const std::filesystem::path cand = exe_dir / (is_compat ? "bwcompat.exe" : "blackwall.exe");
#else
        const std::filesystem::path cand = exe_dir / (is_compat ? "bwcompat" : "blackwall");
#endif
        if (std::filesystem::exists(cand, ec) && std::filesystem::is_regular_file(cand, ec)) {
            return cand;
        }
    }
    return {};
}

bool FileExistsSafe(const std::string& path) {
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(path, ec) && std::filesystem::is_regular_file(path, ec);
}

void OpenDirectoryInExplorer(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
#if defined(_WIN32)
    ShellExecuteW(nullptr, L"open", dir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    const std::string url = "file://" + dir.string();
    SDL_OpenURL(url.c_str());
#endif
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
    if (state == nullptr) return;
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

void StartWarmup(
    const lilith::LauncherConfig& cfg,
    lilith::ChildProcessRunner& child_runner,
    lilith::BoundedLogBuffer& log_buffer,
    bool& active_run_is_play,
    float& progress_fraction,
    std::string& progress_label,
    std::string& inline_error_banner,
    TopTab& active_tab,
    SystemSubTab& sys_sub) {
    const std::filesystem::path book_dir =
        (cfg.engine == "compatibility")
            ? std::filesystem::path()
            : (std::filesystem::path(cfg.cache_root) / "pipeline-book");
    const std::filesystem::path logs_dir = std::filesystem::path(cfg.data_root) / "logs";
    const lilith::EnvBuildResult env_res =
        lilith::BuildChildEnvironment(cfg, lilith::CaptureProcessEnvironment(), logs_dir);
    const lilith::StageCommand cmd =
        lilith::BuildStageCommand(lilith::LaunchStage::kWarmup, cfg, book_dir, false, logs_dir);
    std::string spawn_err;
    if (child_runner.Start(cmd, env_res, logs_dir, log_buffer, false, spawn_err)) {
        active_run_is_play = false;
        progress_fraction = 0.22f;
        progress_label = "Preparing shaders...";
        inline_error_banner.clear();
    } else {
        inline_error_banner = spawn_err;
        progress_label = "Warm-up failed to start";
        active_tab = TopTab::kSystem;
        sys_sub = SystemSubTab::kConsole;
        log_buffer.Push(lilith::LogSignal::kFail, "warm-up", spawn_err);
    }
}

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
    if (!cli_opts.engine.empty()) cfg.engine = cli_opts.engine;
    if (!cli_opts.compat_renderer.empty()) cfg.compat_renderer = cli_opts.compat_renderer;
    if (!cli_opts.compat_exe_path.empty()) cfg.compat_exe_path = cli_opts.compat_exe_path;
    if (!cli_opts.package_dir.empty()) cfg.package_dir = cli_opts.package_dir;
    if (!cli_opts.runner_path.empty()) {
        cfg.runner_path = cli_opts.runner_path;
    } else {
        const std::string cur_leaf = std::filesystem::path(cfg.runner_path).filename().string();
        std::string cur_low = cur_leaf;
        std::transform(cur_low.begin(), cur_low.end(), cur_low.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        const bool is_compat = (cfg.engine == "compatibility");
        const bool wrong_engine_bin =
            (is_compat && (cur_low == "blackwall.exe" || cur_low == "blackwall")) ||
            (!is_compat && (cur_low == "bwcompat.exe" || cur_low == "bwcompat"));
        if (cfg.runner_path.empty() || wrong_engine_bin) {
            const std::filesystem::path sibling = DiscoverSiblingRunner(argc > 0 ? argv[0] : nullptr, cfg.engine);
            if (!sibling.empty()) cfg.runner_path = sibling.string();
        }
    }
    if (cfg.data_root.empty()) cfg.data_root = lilith::DefaultLauncherDataDir().string();
    if (cfg.cache_root.empty()) cfg.cache_root = (std::filesystem::path(cfg.data_root) / "cache").string();

    // ENV-7: Headless --dry-run / --print-plan mode.
    if (action == lilith::CliAction::kDryRunPlan) {
        lilith::LaunchStage stage = lilith::LaunchStage::kPlay;
        if (cli_opts.stage == "warmup") stage = lilith::LaunchStage::kWarmup;
        else if (cli_opts.stage == "doctor") stage = lilith::LaunchStage::kDoctor;
        const std::filesystem::path book_dir =
            (cfg.engine == "compatibility")
                ? std::filesystem::path()
                : (std::filesystem::path(cfg.cache_root) / "pipeline-book");
        const std::filesystem::path logs_dir = std::filesystem::path(cfg.data_root) / "logs";
        const lilith::EnvBuildResult env_res =
            lilith::BuildChildEnvironment(cfg, lilith::CaptureProcessEnvironment(), logs_dir);
        const lilith::StageCommand cmd = lilith::BuildStageCommand(stage, cfg, book_dir, true, logs_dir);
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

    SDL_Window* window = SDL_CreateWindow(
        "Blackwall",
        kDefaultBaseWidth,
        kDefaultBaseHeight,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_BORDERLESS);
    if (window == nullptr) {
        std::fprintf(stderr, "lilith: SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    EnableDarkTitleBar(window);

    float display_scale = lilith::ClampDpiScale(SDL_GetWindowDisplayScale(window));
    float pixel_density = lilith::ClampDpiScale(SDL_GetWindowPixelDensity(window));
    float layout_scale = lilith::ClampDpiScale(display_scale / pixel_density);

    HitTestState hit_state;
    hit_state.drag_bar_h = 68.0f * layout_scale;
    hit_state.resize_margin = 6.0f * layout_scale;
    SDL_SetWindowHitTest(window, LilithHitTest, &hit_state);

    SDL_SetWindowSize(
        window,
        static_cast<int>(std::lround(static_cast<float>(kDefaultBaseWidth) * layout_scale)),
        static_cast<int>(std::lround(static_cast<float>(kDefaultBaseHeight) * layout_scale)));
    SDL_SetWindowMinimumSize(
        window,
        static_cast<int>(std::lround(static_cast<float>(kMinBaseWidth) * layout_scale)),
        static_cast<int>(std::lround(static_cast<float>(kMinBaseHeight) * layout_scale)));
    SDL_MaximizeWindow(window);

    SDL_Renderer* renderer = SDL_CreateRenderer(window, nullptr);
    if (renderer == nullptr) {
        std::fprintf(stderr, "lilith: SDL_CreateRenderer failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(renderer, 1);

    if (SDL_Surface* icon = CreateIcon()) {
        SDL_SetWindowIcon(window, icon);
        SDL_DestroySurface(icon);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ApplyBlackwallStyle(ImGui::GetStyle(), layout_scale);
    FontSet fonts = RebuildFonts(io, renderer, layout_scale, pixel_density, false);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    lilith::BoundedLogBuffer log_buffer;
    log_buffer.Push(lilith::LogSignal::kInfo, "lilith",
                    std::string("Blackwall Lilith ") + lilith::kVersionString + " ready.");
    for (const auto& w : load_res.warnings) {
        log_buffer.Push(lilith::LogSignal::kWarn, "config", w);
    }

    std::string inline_error_banner;
    if (cfg.runner_path.empty()) {
        inline_error_banner =
            "No runner executable found beside Lilith. Place blackwall.exe or bwcompat.exe here, or pass --runner.";
        log_buffer.Push(lilith::LogSignal::kWarn, "lilith", inline_error_banner);
    }

    // Query host GPU doctor JSON even when Compatibility mode is active (prefer blackwall.exe if present).
    DoctorState doctor_state;
    std::thread doctor_thread;
    {
        const std::filesystem::path bw_sibling = DiscoverSiblingRunner(argc > 0 ? argv[0] : nullptr, "blackwall");
        const bool have_bw = !bw_sibling.empty();
        if (have_bw || !cfg.runner_path.empty()) {
            doctor_state.queried = true;
            lilith::LauncherConfig doc_cfg = cfg;
            if (have_bw && doc_cfg.engine == "compatibility") {
                doc_cfg.engine = "blackwall";
                doc_cfg.runner_path = bw_sibling.string();
            }
            doctor_thread = std::thread([&doctor_state, &log_buffer, doc_cfg]() {
                const lilith::EnvBuildResult env_res =
                    lilith::BuildChildEnvironment(doc_cfg, lilith::CaptureProcessEnvironment());
                const lilith::StageCommand doc_cmd =
                    lilith::BuildStageCommand(lilith::LaunchStage::kDoctor, doc_cfg);
                std::string out;
                std::string err;
                int code = -1;
                std::string spawn_err;
                lilith::DoctorReport parsed;
                std::string parse_err;
                const bool is_compat_doc = (doc_cfg.engine == "compatibility");
                if (lilith::RunCommandCapture(doc_cmd, env_res, out, err, code, spawn_err)) {
                    if (is_compat_doc) {
                        if (code != 0) parse_err = "bwcompat config exited with code " + std::to_string(code);
                    } else {
                        lilith::ParseDoctorReportJson(out, parsed, parse_err);
                    }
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
                if (is_compat_doc && parse_err.empty()) {
                    log_buffer.Push(lilith::LogSignal::kPass, "doctor", "Blackwall Compatibility config checked.");
                } else if (parsed.valid) {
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
                            "Previous session ended uncleanly (boot_id=" + prev_marker.boot_id + ").");
        }
    }

    TopTab active_tab = TopTab::kPlay;
    SettingsSubTab settings_sub = SettingsSubTab::kGraphics;
    SystemSubTab sys_sub = SystemSubTab::kHealth;
    ConsoleFilter console_filter = ConsoleFilter::kAll;
    float progress_fraction = 0.0f;
    std::string progress_label = "Ready to play";
    std::string toast_text;
    std::uint32_t toast_col = kColOk;
    Uint64 toast_until_ms = 0;

    auto show_toast = [&](const std::string& msg, std::uint32_t c) {
        toast_text = msg;
        toast_col = c;
        toast_until_ms = SDL_GetTicks() + 2600ULL;
    };

    int edit_compat_renderer_idx =
        (cfg.compat_renderer == "translated") ? 1 : (cfg.compat_renderer == "native") ? 2 : 0;
    char edit_compat_exe[512] = {};
    std::snprintf(edit_compat_exe, sizeof(edit_compat_exe), "%s", cfg.compat_exe_path.c_str());
    int edit_gpu_idx = (cfg.gpu_backend == "vulkan") ? 1 : 0;
    int edit_frame_cap = cfg.frame_cap;
    int edit_pipeline_workers = cfg.pipeline_workers;
    char edit_save_root[512] = {};
    std::snprintf(edit_save_root, sizeof(edit_save_root), "%s", cfg.save_root.c_str());

    auto save_candidate = [&](lilith::LauncherConfig cand, const char* msg) {
        std::vector<std::string> errs;
        if (lilith::SaveConfigToFile(config_path, cand, val_opts, errs)) {
            cfg = std::move(cand);
            inline_error_banner.clear();
            log_buffer.Push(lilith::LogSignal::kPass, "config", msg);
            show_toast(msg, kColOk);
            return true;
        }
        inline_error_banner = errs.empty() ? "Failed to save settings." : errs.front();
        for (const auto& se : errs) log_buffer.Push(lilith::LogSignal::kFail, "config", se);
        show_toast("Save failed", kColFail);
        return false;
    };

    auto apply_engine = [&](int idx) {
        if (child_runner.IsRunning()) return;
        const char* eng_id = (idx == 1) ? "compatibility" : "blackwall";
        if (cfg.engine == eng_id) return;
        lilith::LauncherConfig cand = cfg;
        cand.engine = eng_id;
        const std::filesystem::path sib = DiscoverSiblingRunner(argc > 0 ? argv[0] : nullptr, cand.engine);
        if (!sib.empty()) cand.runner_path = sib.string();
        save_candidate(std::move(cand),
                       idx == 1 ? "Engine: Blackwall Compatibility" : "Engine: Blackwall Core");
    };

    auto trigger_play = [&]() {
        inline_error_banner.clear();
        std::vector<std::string> errs;
        lilith::ConfigValidationOptions play_opts = val_opts;
        play_opts.require_runner_path = true;
        play_opts.require_package_dir = true;
        if (!lilith::ValidateConfigForSave(cfg, play_opts, errs)) {
            inline_error_banner = errs.empty() ? "Configuration validation failed." : errs.front();
            for (const auto& e : errs) log_buffer.Push(lilith::LogSignal::kFail, "play", e);
            progress_label = "Check configuration";
            active_tab = TopTab::kPlay;
            return;
        }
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
        lilith::WriteUncleanEndMarker(logs_dir, lilith::CurrentUtcTimestampCompact(), cfg.safe_mode, marker_err);
        const lilith::EnvBuildResult env_res =
            lilith::BuildChildEnvironment(cfg, lilith::CaptureProcessEnvironment(), logs_dir);
        const lilith::StageCommand cmd =
            lilith::BuildStageCommand(lilith::LaunchStage::kPlay, cfg, {}, false, logs_dir);
        std::string spawn_err;
        if (child_runner.Start(cmd, env_res, logs_dir, log_buffer, false, spawn_err)) {
            active_run_is_play = true;
            progress_fraction = 0.25f;
            progress_label = cfg.safe_mode ? "Running (Safe Mode)..." : "Running...";
        } else {
            lilith::ClearUncleanEndMarker(logs_dir);
            inline_error_banner = spawn_err;
            progress_label = "Failed to start";
            active_tab = TopTab::kSystem;
            sys_sub = SystemSubTab::kConsole;
            log_buffer.Push(lilith::LogSignal::kFail, "play", spawn_err);
        }
    };

    bool running = true;
    float clear_rgba[4] = {};
    lilith::RgbaToFloat4(kColBg, clear_rgba);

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
                    active_tab = TopTab::kSystem;
                    sys_sub = SystemSubTab::kConsole;
                }
            } else if ((event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED ||
                        event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) &&
                       event.window.windowID == SDL_GetWindowID(window)) {
                const float next_d = lilith::ClampDpiScale(SDL_GetWindowDisplayScale(window));
                const float next_p = lilith::ClampDpiScale(SDL_GetWindowPixelDensity(window));
                const float next_l = lilith::ClampDpiScale(next_d / next_p);
                if (std::fabs(next_l - layout_scale) > 0.01f || std::fabs(next_p - pixel_density) > 0.01f) {
                    const float ratio = next_l / layout_scale;
                    layout_scale = next_l;
                    display_scale = next_d;
                    pixel_density = next_p;
                    int cw = 0, ch = 0;
                    SDL_GetWindowSize(window, &cw, &ch);
                    SDL_SetWindowMinimumSize(
                        window,
                        static_cast<int>(std::lround(static_cast<float>(kMinBaseWidth) * layout_scale)),
                        static_cast<int>(std::lround(static_cast<float>(kMinBaseHeight) * layout_scale)));
                    if (cw > 0 && ch > 0) {
                        SDL_SetWindowSize(
                            window,
                            static_cast<int>(std::lround(static_cast<float>(cw) * ratio)),
                            static_cast<int>(std::lround(static_cast<float>(ch) * ratio)));
                    }
                    ApplyBlackwallStyle(ImGui::GetStyle(), layout_scale);
                    fonts = RebuildFonts(io, renderer, layout_scale, pixel_density, true);
                }
            }
        }

        // Poll folder dialog.
        {
            std::lock_guard<std::mutex> lock(folder_dialog.mutex);
            if (folder_dialog.has_result) {
                folder_dialog.has_result = false;
                if (!folder_dialog.error.empty()) {
                    inline_error_banner = folder_dialog.error;
                    log_buffer.Push(lilith::LogSignal::kWarn, "browse", folder_dialog.error);
                } else if (!folder_dialog.selected_path.empty()) {
                    std::string pkg_err;
                    if (lilith::ValidatePackageDirectory(folder_dialog.selected_path, pkg_err)) {
                        lilith::LauncherConfig cand = cfg;
                        cand.package_dir = folder_dialog.selected_path;
                        save_candidate(std::move(cand), "Game folder updated");
                    } else {
                        inline_error_banner = pkg_err;
                        log_buffer.Push(lilith::LogSignal::kFail, "browse", pkg_err);
                    }
                }
            }
        }

        // Poll child process completion.
        if (!child_runner.IsRunning()) {
            lilith::RunResult rr;
            if (child_runner.PollResult(rr) && rr.finished &&
                (progress_label == "Running..." || progress_label == "Running (Safe Mode)..." ||
                 progress_label == "Preparing shaders...")) {
                const std::filesystem::path logs_dir = std::filesystem::path(cfg.data_root) / "logs";
                if (active_run_is_play) {
                    lilith::ClearUncleanEndMarker(logs_dir);
                    bool retry = false;
                    safe_retry_state.OnPlayExited(rr, retry);
                    if (retry) {
                        log_buffer.Push(lilith::LogSignal::kWarn, "safe-mode",
                                        "Exited non-zero; retrying once with Safe Mode...");
                        lilith::LauncherConfig rcfg = cfg;
                        rcfg.safe_mode = true;
                        std::string me;
                        lilith::WriteUncleanEndMarker(logs_dir, lilith::CurrentUtcTimestampCompact(), true, me);
                        const lilith::EnvBuildResult renv =
                            lilith::BuildChildEnvironment(rcfg, lilith::CaptureProcessEnvironment(), logs_dir);
                        const lilith::StageCommand rcmd =
                            lilith::BuildStageCommand(lilith::LaunchStage::kPlay, rcfg, {}, false, logs_dir);
                        std::string se;
                        if (child_runner.Start(rcmd, renv, logs_dir, log_buffer, false, se)) {
                            progress_fraction = 0.25f;
                            progress_label = "Running (Safe Mode)...";
                        } else {
                            active_run_is_play = false;
                            progress_fraction = 1.0f;
                            progress_label = "Retry failed";
                            inline_error_banner = se;
                            log_buffer.Push(lilith::LogSignal::kFail, "safe-mode", se);
                        }
                    } else {
                        active_run_is_play = false;
                        lilith::CrashEvidenceRecord ev;
                        lilith::BootReportSummary br;
                        lilith::CollectLatestCrashEvidence(logs_dir, ev, br);
                        lilith::CrashClassificationInput cin;
                        cin.record_present = ev.present;
                        cin.record_phase = ev.phase;
                        cin.record_address_class = ev.address_class;
                        cin.record_exception_code = ev.exc_code;
                        cin.boot_exit_class = br.exit_class;
                        cin.fault_class = br.fault_class;
                        cin.fault_code = br.fault_code;
                        cin.exit_code = rr.exit_code >= 0 ? static_cast<std::uint64_t>(rr.exit_code) : 0ULL;
                        cin.memory_class = br.memory_class;
                        cin.device_lost = br.device_lost;
                        cin.device_lost_reason = br.device_lost_reason;
                        cin.unclean_previous_end = safe_retry_state.UncleanPreviousEnd();
                        const lilith::CrashClassificationResult cls = lilith::ClassifyCrashEvidence(cin);
                        if (lilith::ApplyDredPolicy(cfg, cls, rr.outcome)) {
                            std::vector<std::string> se;
                            lilith::SaveConfigToFile(config_path, cfg, val_opts, se);
                        }
                        if (rr.outcome == lilith::RunOutcome::kClean) {
                            progress_fraction = 1.0f;
                            progress_label = "Ready to play";
                            crash_banner = {};
                            retry_logs_banner.clear();
                            inline_error_banner.clear();
                        } else if (rr.outcome == lilith::RunOutcome::kStoppedByUser) {
                            progress_fraction = 0.0f;
                            progress_label = "Stopped";
                        } else {
                            progress_fraction = 1.0f;
                            progress_label = "Last run exited (" + std::to_string(rr.exit_code) + ")";
                            crash_banner = cls;
                            retry_logs_banner = safe_retry_state.FormatFailureSummary();
                            log_buffer.Push(lilith::LogSignal::kFail, "crash", retry_logs_banner);
                            if (win_events_thread.joinable()) win_events_thread.join();
                            win_events_thread = std::thread([&]() {
                                auto evs = lilith::QueryRecentDisplayEventsBounded(1500);
                                std::lock_guard<std::mutex> lock(win_events_mutex);
                                last_win_events = std::move(evs);
                            });
                        }
                    }
                } else {
                    if (rr.outcome == lilith::RunOutcome::kClean) {
                        progress_fraction = 1.0f;
                        progress_label = "Shaders prepared";
                        show_toast("Shader warm-up complete", kColOk);
                    } else if (rr.outcome == lilith::RunOutcome::kStoppedByUser) {
                        progress_fraction = 0.0f;
                        progress_label = "Stopped";
                    } else {
                        progress_fraction = 1.0f;
                        progress_label = "Warm-up exited (" + std::to_string(rr.exit_code) + ")";
                        active_tab = TopTab::kSystem;
                        sys_sub = SystemSubTab::kConsole;
                    }
                }
            }
        } else {
            progress_fraction = 0.45f + 0.40f * (0.5f + 0.5f * std::sin(static_cast<float>(SDL_GetTicks()) * 0.0032f));
        }

        const bool is_running = child_runner.IsRunning();
        const bool is_compat = (cfg.engine == "compatibility");
        const bool runner_ok = FileExistsSafe(cfg.runner_path);
        const std::filesystem::path profile_dir = lilith::EngineProfileDir(cfg.data_root, cfg.engine);
        std::string pkg_err_live;
        const bool pkg_ok = !cfg.package_dir.empty() && lilith::ValidatePackageDirectory(cfg.package_dir, pkg_err_live);
        const float time_s = static_cast<float>(SDL_GetTicks()) * 0.001f;

        std::string gpu_label = is_compat ? "Compatibility Runtime" : "Detecting GPU...";
        std::string gpu_vram = "";
        bool doc_pass = false;
        bool doc_ready = false;
        {
            std::lock_guard<std::mutex> lock(doctor_state.mutex);
            if (doctor_state.ready && doctor_state.report.valid) {
                doc_ready = true;
                doc_pass = doctor_state.report.overall_pass;
                gpu_label = doctor_state.report.adapter_description.empty()
                                ? "Direct3D 12 GPU"
                                : doctor_state.report.adapter_description;
                const double gib = static_cast<double>(doctor_state.report.dedicated_vram_bytes) / (1024.0 * 1024.0 * 1024.0);
                char vb[48];
                std::snprintf(vb, sizeof(vb), "%.0f GiB VRAM", gib);
                gpu_vram = vb;
            }
        }

        const bool ready_to_play = runner_ok && pkg_ok;
        const std::string status_headline = is_running
                                                ? progress_label
                                                : ready_to_play ? "Ready to play"
                                                                : (!pkg_ok ? "Choose game folder" : "Runner missing");
        const std::uint32_t status_dot = is_running ? kColCrimsonHot : ready_to_play ? kColInfo : kColWarn;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("LilithCanvas", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        ImDrawList* bg = ImGui::GetWindowDrawList();
        const ImVec2 w0 = vp->WorkPos;
        const ImVec2 w1(vp->WorkPos.x + vp->WorkSize.x, vp->WorkPos.y + vp->WorkSize.y);
        const float W = w1.x - w0.x;
        const float H = w1.y - w0.y;
        const float s = layout_scale;

        DrawAmbientBackdrop(bg, w0, w1, s, active_tab == TopTab::kPlay, time_s);

        // -----------------------------------------------------------------
        // TOP FLOATING HEADER BAR (brand | capsule nav | engine pill | window controls)
        // -----------------------------------------------------------------
        const bool is_maximized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0;
        const float top_h = 68.0f * s;
        const float edge_x = 30.0f * s;
        DrawSmallBrandMark(bg, ImVec2(w0.x + edge_x, w0.y + 20.0f * s), 28.0f * s);
        ImGui::PushFont(fonts.title);
        const ImVec2 bw_sz = ImGui::CalcTextSize("Blackwall");
        bg->AddText(ImVec2(w0.x + edge_x + 38.0f * s, w0.y + 23.0f * s), Col(kColWhite), "Blackwall");
        ImGui::PopFont();
        ImGui::PushFont(fonts.small);
        bg->AddText(ImVec2(w0.x + edge_x + 38.0f * s + bw_sz.x + 10.0f * s, w0.y + 28.0f * s), Col(kColTextMuted), lilith::kVersionString);
        ImGui::PopFont();

        // Centered capsule navigation bar.
        const char* nav_labels[] = {"Play", "Settings", "Engines", "System", "Tools"};
        const float pill_h = 40.0f * s;
        const float pill_w = 472.0f * s;
        const float pill_x = w0.x + (W - pill_w) * 0.5f;
        const float pill_y = w0.y + 16.0f * s;
        ImGui::SetCursorScreenPos(ImVec2(pill_x, pill_y));
        const int picked_tab = DrawSegmentedControl("top_nav", nav_labels, 5, static_cast<int>(active_tab),
                                                    pill_w, pill_h, s, fonts.body_bold);
        if (picked_tab != static_cast<int>(active_tab)) {
            active_tab = static_cast<TopTab>(picked_tab);
        }

        // Right-side floating window controls (minimize, maximize/restore, close).
        const float wb_w = 38.0f * s;
        const float wb_h = 30.0f * s;
        const float wb_y = w0.y + 10.0f * s;
        const float wb_x0 = w1.x - 12.0f * s - wb_w * 3.0f;
        if (DrawWindowControlButton("wb_min", 0, is_maximized, ImVec2(wb_x0, wb_y), ImVec2(wb_w, wb_h), s)) {
            SDL_MinimizeWindow(window);
        }
        if (DrawWindowControlButton("wb_max", 1, is_maximized, ImVec2(wb_x0 + wb_w, wb_y), ImVec2(wb_w, wb_h), s)) {
            if (is_maximized) SDL_RestoreWindow(window);
            else SDL_MaximizeWindow(window);
        }
        if (DrawWindowControlButton("wb_cls", 2, is_maximized, ImVec2(wb_x0 + wb_w * 2.0f, wb_y), ImVec2(wb_w, wb_h), s)) {
            if (!child_runner.IsRunning()) {
                running = false;
            } else {
                log_buffer.Push(lilith::LogSignal::kWarn, "lilith",
                                "Stop the active run before closing the launcher.");
                active_tab = TopTab::kSystem;
                sys_sub = SystemSubTab::kConsole;
            }
        }

        // Right-side active engine quick pill tucked cleanly left of window buttons.
        const char* eng_pill_txt = is_compat ? "Compatibility" : "Core Engine";
        const float ep_w = 138.0f * s;
        const ImVec2 ep0(wb_x0 - 16.0f * s - ep_w, w0.y + 18.0f * s);
        ImGui::SetCursorScreenPos(ep0);
        if (DrawGhostPillButton("top_eng", eng_pill_txt, ImVec2(ep_w, 36.0f * s), false, s, fonts.small)) {
            active_tab = TopTab::kEngines;
        }
        bg->AddCircleFilled(ImVec2(ep0.x + 14.0f * s, ep0.y + 18.0f * s), 3.6f * s,
                            Col(is_compat ? kColCrimsonHot : kColOk));

        // Refresh native frameless drag/resize hit-test rectangles.
        hit_state.drag_bar_h = top_h;
        hit_state.resize_margin = 6.0f * s;
        hit_state.maximized = is_maximized;
        hit_state.nav_rect = {pill_x - w0.x, pill_y - w0.y, pill_x - w0.x + pill_w, pill_y - w0.y + pill_h};
        hit_state.eng_rect = {ep0.x - w0.x, ep0.y - w0.y, ep0.x - w0.x + ep_w, ep0.y - w0.y + 36.0f * s};
        hit_state.win_btns_rect = {wb_x0 - w0.x, wb_y - w0.y, wb_x0 - w0.x + wb_w * 3.0f, wb_y - w0.y + wb_h};

        // -----------------------------------------------------------------
        // BODY AREA
        // -----------------------------------------------------------------
        const float bottom_bar_h = (active_tab == TopTab::kPlay) ? 88.0f * s : 72.0f * s;
        const float body_y = w0.y + top_h;
        const float body_h = H - top_h - bottom_bar_h;

        if (active_tab == TopTab::kPlay) {
            // Right floating frosted glass launch card.
            const float cw = std::clamp(W * 0.30f, 430.0f * s, 500.0f * s);
            const float ch = (std::min)(432.0f * s, body_h - 32.0f * s);
            const float right_margin = (std::max)(edge_x + 8.0f * s, W * 0.055f);
            const ImVec2 c0(w1.x - right_margin - cw, body_y + (body_h - ch) * 0.48f);
            const ImVec2 c1(c0.x + cw, c0.y + ch);
            const float cr = 24.0f * s;

            // Soft drop shadow behind floating card.
            bg->AddRectFilled(ImVec2(c0.x - 4.0f * s, c0.y + 8.0f * s),
                              ImVec2(c1.x + 4.0f * s, c1.y + 12.0f * s),
                              Col(0x000000FFU, 0.45f), cr + 4.0f * s);
            bg->AddRectFilled(c0, c1, Col(0x13131BFFU, 0.88f), cr);
            bg->AddRect(c0, c1, Col(kColWhite, 0.16f), cr, 0, 1.1f);
            // Crisp top specular edge.
            bg->AddLine(ImVec2(c0.x + cr, c0.y + 1.0f), ImVec2(c1.x - cr, c0.y + 1.0f),
                        Col(kColWhite, 0.34f), 1.0f);

            const float cp = 28.0f * s;
            const float inner_w = cw - cp * 2.0f;

            // Status dot + label.
            bg->AddCircleFilled(ImVec2(c0.x + cp + 5.0f * s, c0.y + cp + 8.0f * s), 4.5f * s, Col(status_dot));
            ImGui::PushFont(fonts.body);
            bg->AddText(ImVec2(c0.x + cp + 18.0f * s, c0.y + cp), Col(kColTextSub), status_headline.c_str());
            ImGui::PopFont();

            // Big game title (derived from folder leaf).
            const std::string title_txt = DerivePackageTitle(cfg.package_dir);
            ImGui::PushFont(fonts.hero);
            bg->AddText(ImVec2(c0.x + cp, c0.y + cp + 30.0f * s), Col(kColWhite), title_txt.c_str());
            ImGui::PopFont();

            // Engine micro-label + capsule segmented switch.
            ImGui::PushFont(fonts.small);
            bg->AddText(ImVec2(c0.x + cp, c0.y + cp + 94.0f * s), Col(kColTextMuted), "ENGINE");
            ImGui::PopFont();
            const char* eng_opts[] = {"Core", "Compatibility"};
            ImGui::SetCursorScreenPos(ImVec2(c0.x + cp, c0.y + cp + 116.0f * s));
            ImGui::BeginDisabled(is_running);
            const int chosen_eng = DrawSegmentedControl("play_eng_seg", eng_opts, 2, is_compat ? 1 : 0,
                                                        inner_w, 42.0f * s, s, fonts.body_bold);
            if (chosen_eng != (is_compat ? 1 : 0)) apply_engine(chosen_eng);
            ImGui::EndDisabled();

            // Mode / Backend row.
            const float mode_y = c0.y + cp + 174.0f * s;
            const float mode_h = 34.0f * s;
            if (is_compat) {
                ImGui::PushFont(fonts.small);
                const float l_h = ImGui::CalcTextSize("MODE").y;
                bg->AddText(ImVec2(c0.x + cp, mode_y + (mode_h - l_h) * 0.5f), Col(kColTextMuted), "MODE");
                ImGui::PopFont();
                const char* r_opts[] = {"Auto", "Translated", "Native"};
                const float rw = inner_w - 64.0f * s;
                ImGui::SetCursorScreenPos(ImVec2(c0.x + cp + 64.0f * s, mode_y));
                ImGui::BeginDisabled(is_running);
                const int next_r = DrawSegmentedControl("play_mode_seg", r_opts, 3, edit_compat_renderer_idx,
                                                        rw, mode_h, s, fonts.small);
                if (next_r != edit_compat_renderer_idx) {
                    edit_compat_renderer_idx = next_r;
                    const char* vals[] = {"auto", "translated", "native"};
                    lilith::LauncherConfig cand = cfg;
                    cand.compat_renderer = vals[next_r];
                    save_candidate(std::move(cand), "Renderer updated");
                }
                ImGui::EndDisabled();
            } else {
                ImGui::PushFont(fonts.small);
                const float l_h = ImGui::CalcTextSize("API").y;
                bg->AddText(ImVec2(c0.x + cp, mode_y + (mode_h - l_h) * 0.5f), Col(kColTextMuted), "API");
                ImGui::PopFont();
                const char* b_opts[] = {"D3D12", "Vulkan"};
                const float bw = inner_w - 64.0f * s;
                ImGui::SetCursorScreenPos(ImVec2(c0.x + cp + 64.0f * s, mode_y));
                ImGui::BeginDisabled(is_running);
                const int next_b = DrawSegmentedControl("play_api_seg", b_opts, 2, edit_gpu_idx,
                                                        bw, mode_h, s, fonts.small);
                if (next_b != edit_gpu_idx) {
                    edit_gpu_idx = next_b;
                    const char* vals[] = {"d3d12", "vulkan"};
                    lilith::LauncherConfig cand = cfg;
                    cand.gpu_backend = vals[next_b];
                    save_candidate(std::move(cand), "Backend updated");
                }
                ImGui::EndDisabled();
            }

            // GPU info hairline row.
            const float gpu_y = c0.y + cp + 228.0f * s;
            bg->AddLine(ImVec2(c0.x + cp, gpu_y), ImVec2(c1.x - cp, gpu_y), Col(kColWhite, 0.08f), 1.0f);
            ImGui::PushFont(fonts.body);
            std::string short_gpu = gpu_label;
            if (!gpu_vram.empty()) short_gpu += "  ·  " + gpu_vram;
            bg->AddText(ImVec2(c0.x + cp, gpu_y + 11.0f * s), Col(kColTextSub), short_gpu.c_str());
            ImGui::PopFont();
            ImGui::SetCursorScreenPos(ImVec2(c0.x + cp, gpu_y));
            if (ImGui::InvisibleButton("gpu_row_jump", ImVec2(inner_w, 38.0f * s))) {
                active_tab = TopTab::kSystem;
                sys_sub = SystemSubTab::kHealth;
            }

            // Massive high-contrast PLAY pill button.
            ImGui::SetCursorScreenPos(ImVec2(c0.x + cp, c1.y - cp - 84.0f * s));
            if (!is_running) {
                if (DrawBigPlayButton("hero_play", "Play", ImVec2(inner_w, 54.0f * s), false, fonts.title, s, true)) {
                    trigger_play();
                }
            } else {
                if (DrawBigPlayButton("hero_stop", "Stop", ImVec2(inner_w, 54.0f * s), true, fonts.title, s, false)) {
                    log_buffer.Push(lilith::LogSignal::kWarn, "lilith", "Stop requested by user...");
                    child_runner.RequestStop(2000);
                }
            }

            // Footer micro links inside card.
            const float fl_y = c1.y - cp - 18.0f * s;
            ImGui::SetCursorScreenPos(ImVec2(c0.x + cp, fl_y));
            ImGui::PushFont(fonts.small);
            ImGui::PushStyleColor(ImGuiCol_Text, Rgba(kColTextMuted));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.06f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1, 1, 1, 0.12f));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f * s, 2.0f * s));
            ImGui::BeginDisabled(is_running);
            if (ImGui::Button("Choose folder")) {
                SDL_ShowOpenFolderDialog(OnFolderDialogResult, &folder_dialog, window,
                                         cfg.package_dir.empty() ? nullptr : cfg.package_dir.c_str(), false);
            }
            const float ps_w = ImGui::CalcTextSize("Prepare shaders").x + 8.0f * s;
            ImGui::SetCursorScreenPos(ImVec2(c1.x - cp - ps_w, fl_y));
            if (ImGui::Button("Prepare shaders")) {
                StartWarmup(cfg, child_runner, log_buffer, active_run_is_play,
                            progress_fraction, progress_label, inline_error_banner, active_tab, sys_sub);
            }
            ImGui::EndDisabled();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(4);
            ImGui::PopFont();

            // Left-bottom subtle inline error/crash pill if any.
            if (!inline_error_banner.empty() || unclean_prev_banner || (crash_banner.matched && crash_banner.crash_class != "clean-exit")) {
                const ImVec2 a0(w0.x + edge_x, body_y + body_h - 68.0f * s);
                const float aw = (std::min)(520.0f * s, c0.x - w0.x - edge_x - 24.0f * s);
                const ImVec2 a1(a0.x + aw, a0.y + 52.0f * s);
                const std::uint32_t ac = !inline_error_banner.empty() ? kColFail : (unclean_prev_banner ? kColWarn : kColFail);
                bg->AddRectFilled(a0, a1, Col(0x160D0FFFU, 0.92f), 12.0f * s);
                bg->AddRect(a0, a1, Col(ac, 0.50f), 12.0f * s, 0, 1.0f);
                const std::string atxt = !inline_error_banner.empty()
                                             ? inline_error_banner
                                             : (unclean_prev_banner ? "Previous session ended uncleanly. Open Settings > Safety."
                                                                    : ("Crash: " + crash_banner.crash_class));
                ImGui::PushFont(fonts.small);
                bg->AddText(ImVec2(a0.x + 14.0f * s, a0.y + 18.0f * s), Col(ac), atxt.substr(0, 70).c_str());
                ImGui::PopFont();
            }

            // Bottom 4-column spec strip.
            const float strip_y = w1.y - bottom_bar_h;
            bg->AddRectFilled(ImVec2(w0.x, strip_y), w1, Col(0x060609FFU, 0.88f));
            bg->AddLine(ImVec2(w0.x, strip_y), ImVec2(w1.x, strip_y), Col(kColWhite, 0.08f), 1.0f);
            if (is_running) {
                const float bw = (W - edge_x * 2.0f) * (std::max)(0.05f, progress_fraction);
                bg->AddLine(ImVec2(w0.x, strip_y), ImVec2(w0.x + bw, strip_y), Col(kColCrimsonHot, 0.95f), 2.5f * s);
            }

            const float col_w = (W - edge_x * 2.0f) / 4.0f;
            auto spec_col = [&](int i, const char* k, const std::string& v) {
                const float x = w0.x + edge_x + col_w * static_cast<float>(i);
                ImGui::PushFont(fonts.small);
                bg->AddText(ImVec2(x, strip_y + 16.0f * s), Col(kColTextMuted), k);
                ImGui::PopFont();
                ImGui::PushFont(fonts.body_bold);
                bg->AddText(ImVec2(x, strip_y + 34.0f * s), Col(kColWhite), v.c_str());
                ImGui::PopFont();
            };
            spec_col(0, "Engine", is_compat ? "Blackwall Compatibility" : "Blackwall Core");
            spec_col(1, is_compat ? "Renderer" : "Backend",
                     is_compat ? cfg.compat_renderer : (cfg.gpu_backend == "vulkan" ? "Vulkan" : "Direct3D 12"));
            spec_col(2, "Package", pkg_ok ? DerivePackageTitle(cfg.package_dir) : "Not selected");
            spec_col(3, "Safety", cfg.safe_mode ? "Safe Mode ON" : (cfg.auto_safe_mode_retry ? "Auto-retry ON" : "Standard"));

            ImGui::PushFont(fonts.small);
            const std::string ver_foot = std::string("v") + lilith::kVersionString + "  ·  " + (runner_ok ? "Runner ready" : "Runner missing");
            bg->AddText(ImVec2(w0.x + edge_x, w1.y - 24.0f * s), Col(kColTextMuted), ver_foot.c_str());
            const char* right_hint = is_compat ? "F1 opens the in-game overlay" : "Isolated profile under profiles/blackwall";
            const ImVec2 hsz = ImGui::CalcTextSize(right_hint);
            bg->AddText(ImVec2(w1.x - edge_x - hsz.x, w1.y - 24.0f * s), Col(kColTextMuted), right_hint);
            ImGui::PopFont();
        } else {
            // Secondary Pages inside one sleek frosted dark-glass container.
            const float pw = (std::min)(W - 76.0f * s, 1380.0f * s);
            const float px = (W - pw) * 0.5f;
            const float ph = (std::min)(body_h - 24.0f * s, 740.0f * s);
            const float py = body_y + (body_h - ph) * 0.5f;
            const ImVec2 p0(w0.x + px, py);
            const ImVec2 p1(p0.x + pw, p0.y + ph);

            bg->AddRectFilled(p0, p1, Col(0x0D0D12FFU, 0.88f), 22.0f * s);
            bg->AddRect(p0, p1, Col(kColWhite, 0.13f), 22.0f * s, 0, 1.0f);

            const float pad = 30.0f * s;
            const float cw = pw - pad * 2.0f;
            const float ch = ph - pad * 2.0f;
            ImGui::SetCursorScreenPos(ImVec2(p0.x + pad, p0.y + pad));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
            ImGui::BeginChild("PageBody", ImVec2(cw, ch), ImGuiChildFlags_None);

            if (active_tab == TopTab::kSettings) {
                ImGui::PushFont(fonts.page);
                ImGui::TextColored(Rgba(kColWhite), "Settings");
                ImGui::PopFont();
                if (!gpu_label.empty()) {
                    const std::string gshort = gpu_label.substr(0, 32);
                    const float gw = ImGui::CalcTextSize(gshort.c_str()).x;
                    ImGui::SameLine(cw - gw);
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10.0f * s);
                    ImGui::TextColored(Rgba(kColTextSub), "%s", gshort.c_str());
                }
                ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
                const char* subs[] = {"Graphics", "Paths", "Safety"};
                const int next_s = DrawSegmentedControl("set_sub", subs, 3, static_cast<int>(settings_sub),
                                                        310.0f * s, 36.0f * s, s, fonts.body_bold);
                settings_sub = static_cast<SettingsSubTab>(next_s);
                ImGui::Dummy(ImVec2(0.0f, 16.0f * s));

                const float right_w = 276.0f * s;
                const float left_w = cw - right_w - 28.0f * s;
                const ImVec2 cols_start = ImGui::GetCursorScreenPos();

                ImGui::BeginGroup();
                auto begin_row = [&](const char* title, const char* desc, float ctrl_w, float ctrl_h, float& out_ctrl_x, float& out_ctrl_y, float& out_next_y) {
                    const ImVec2 r0 = ImGui::GetCursorPos();
                    DrawSettingRowHeader(title, desc, left_w - ctrl_w - 22.0f * s, fonts, s);
                    const float hdr_end_y = ImGui::GetCursorPosY();
                    out_ctrl_x = r0.x + left_w - ctrl_w;
                    out_ctrl_y = r0.y + 4.0f * s;
                    out_next_y = (std::max)(hdr_end_y, out_ctrl_y + ctrl_h) + 10.0f * s;
                };
                if (settings_sub == SettingsSubTab::kGraphics) {
                    float cx = 0.0f, cy = 0.0f, ny = 0.0f;
                    begin_row("GPU Backend", "Select D3D12 or Vulkan for Blackwall Core.", 190.0f * s, 34.0f * s, cx, cy, ny);
                    ImGui::SetCursorPos(ImVec2(cx, cy));
                    const char* bs[] = {"D3D12", "Vulkan"};
                    edit_gpu_idx = DrawSegmentedControl("s_gpu", bs, 2, edit_gpu_idx, 190.0f * s, 34.0f * s, s, fonts.small);
                    ImGui::SetCursorPos(ImVec2(0.0f, ny));
                    DrawHairlineDivider(left_w, s);

                    begin_row("Frame Cap", "-1 leaves frame rate uncapped.", 150.0f * s, 32.0f * s, cx, cy, ny);
                    ImGui::SetCursorPos(ImVec2(cx, cy));
                    ImGui::SetNextItemWidth(150.0f * s);
                    if (ImGui::InputInt("##s_fcap", &edit_frame_cap)) edit_frame_cap = std::clamp(edit_frame_cap, -1, 1000);
                    ImGui::SetCursorPos(ImVec2(0.0f, ny));
                    DrawHairlineDivider(left_w, s);

                    begin_row("Pipeline Workers", "0 chooses an automatic thread count.", 150.0f * s, 32.0f * s, cx, cy, ny);
                    ImGui::SetCursorPos(ImVec2(cx, cy));
                    ImGui::SetNextItemWidth(150.0f * s);
                    if (ImGui::InputInt("##s_pw", &edit_pipeline_workers)) edit_pipeline_workers = std::clamp(edit_pipeline_workers, 0, 128);
                    ImGui::SetCursorPos(ImVec2(0.0f, ny));
                    DrawHairlineDivider(left_w, s);

                    begin_row("Compatibility Renderer", "Used when Engine is set to Blackwall Compatibility.", 240.0f * s, 34.0f * s, cx, cy, ny);
                    ImGui::SetCursorPos(ImVec2(cx, cy));
                    const char* rs[] = {"Auto", "Translated", "Native"};
                    edit_compat_renderer_idx = DrawSegmentedControl("s_cr", rs, 3, edit_compat_renderer_idx, 240.0f * s, 34.0f * s, s, fonts.small);
                    ImGui::SetCursorPos(ImVec2(0.0f, ny));
                } else if (settings_sub == SettingsSubTab::kPaths) {
                    float cx = 0.0f, cy = 0.0f, ny = 0.0f;
                    begin_row("Game Folder", cfg.package_dir.empty() ? "No package selected yet." : cfg.package_dir.c_str(), 124.0f * s, 34.0f * s, cx, cy, ny);
                    ImGui::SetCursorPos(ImVec2(cx, cy));
                    if (DrawGhostPillButton("s_browse", "Choose...", ImVec2(124.0f * s, 34.0f * s), false, s, fonts.small)) {
                        SDL_ShowOpenFolderDialog(OnFolderDialogResult, &folder_dialog, window,
                                                 cfg.package_dir.empty() ? nullptr : cfg.package_dir.c_str(), false);
                    }
                    ImGui::SetCursorPos(ImVec2(0.0f, ny));
                    DrawHairlineDivider(left_w, s);

                    DrawSettingRowHeader("Compatibility Title Exe", "Direct path to the game executable for bwcompat run.", left_w, fonts, s);
                    ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
                    ImGui::SetNextItemWidth(left_w);
                    ImGui::InputText("##s_cexe", edit_compat_exe, sizeof(edit_compat_exe));
                    ImGui::Dummy(ImVec2(0.0f, 10.0f * s));
                    DrawHairlineDivider(left_w, s);

                    DrawSettingRowHeader("Save Root (optional)", "Override default save folder location.", left_w, fonts, s);
                    ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
                    ImGui::SetNextItemWidth(left_w);
                    ImGui::InputText("##s_save", edit_save_root, sizeof(edit_save_root));
                } else {
                    float cx = 0.0f, cy = 0.0f, ny = 0.0f;
                    begin_row("Safe Mode", "Launch with conservative runtime settings.", 50.0f * s, 26.0f * s, cx, cy, ny);
                    ImGui::SetCursorPos(ImVec2(cx, cy));
                    DrawCapsuleToggle("s_sm", &cfg.safe_mode, s);
                    ImGui::SetCursorPos(ImVec2(0.0f, ny));
                    DrawHairlineDivider(left_w, s);

                    begin_row("Auto-Retry Safe Mode", "Automatically retry once in Safe Mode after a crash exit.", 50.0f * s, 26.0f * s, cx, cy, ny);
                    ImGui::SetCursorPos(ImVec2(cx, cy));
                    DrawCapsuleToggle("s_asr", &cfg.auto_safe_mode_retry, s);
                    ImGui::SetCursorPos(ImVec2(0.0f, ny));
                    DrawHairlineDivider(left_w, s);

                    DrawSettingRowHeader("DRED Diagnostics", cfg.dred_enabled ? "Armed for next runs after a GPU removal." : "Automatically arms after a GPU removal event.", left_w, fonts, s);
                }
                ImGui::EndGroup();

                // Right summary card.
                ImGui::SetCursorScreenPos(ImVec2(cols_start.x + left_w + 28.0f * s, cols_start.y));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, Rgba(0x14141CFFU, 0.90f));
                ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
                ImGui::BeginChild("SumCard", ImVec2(right_w, 260.0f * s), ImGuiChildFlags_Borders);
                ImGui::SetCursorPos(ImVec2(20.0f * s, 18.0f * s));
                ImGui::BeginGroup();
                ImGui::PushFont(fonts.title);
                ImGui::TextColored(Rgba(kColWhite), "Summary");
                ImGui::PopFont();
                ImGui::PushFont(fonts.small);
                ImGui::TextColored(Rgba(kColTextMuted), "Changes write to lilith_config.json");
                ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
                auto srow = [&](const char* k, const std::string& v) {
                    ImGui::TextColored(Rgba(kColTextMuted), "%s", k);
                    ImGui::SameLine(right_w - 135.0f * s);
                    ImGui::TextColored(Rgba(kColWhite), "%s", v.c_str());
                };
                srow("Engine", is_compat ? "Compat" : "Core");
                srow("Renderer", is_compat ? (edit_compat_renderer_idx == 2 ? "Native" : edit_compat_renderer_idx == 1 ? "Translated" : "Auto")
                                           : (edit_gpu_idx == 1 ? "Vulkan" : "D3D12"));
                srow("Frame cap", edit_frame_cap < 0 ? "Uncapped" : std::to_string(edit_frame_cap));
                srow("Workers", edit_pipeline_workers == 0 ? "Auto" : std::to_string(edit_pipeline_workers));
                srow("Safe mode", cfg.safe_mode ? "On" : "Off");
                ImGui::PopFont();
                ImGui::Dummy(ImVec2(0.0f, 16.0f * s));
                ImGui::BeginDisabled(is_running);
                if (DrawBigPlayButton("s_apply", "Save", ImVec2(right_w - 40.0f * s, 40.0f * s), false, fonts.body_bold, s, true, false)) {
                    const char* bs[] = {"d3d12", "vulkan"};
                    const char* rs[] = {"auto", "translated", "native"};
                    lilith::LauncherConfig cand = cfg;
                    cand.gpu_backend = bs[std::clamp(edit_gpu_idx, 0, 1)];
                    cand.compat_renderer = rs[std::clamp(edit_compat_renderer_idx, 0, 2)];
                    cand.compat_exe_path = edit_compat_exe;
                    cand.frame_cap = std::clamp(edit_frame_cap, -1, 1000);
                    cand.pipeline_workers = std::clamp(edit_pipeline_workers, 0, 128);
                    cand.save_root = edit_save_root;
                    save_candidate(std::move(cand), "Settings saved");
                }
                ImGui::EndDisabled();
                ImGui::EndGroup();
                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
            } else if (active_tab == TopTab::kEngines) {
                ImGui::PushFont(fonts.page);
                ImGui::TextColored(Rgba(kColWhite), "Engines");
                ImGui::PopFont();
                ImGui::TextColored(Rgba(kColTextMuted),
                                   "Switch between Blackwall Core and Blackwall Compatibility. Saves, shader cache, and logs stay isolated per engine.");
                ImGui::Dummy(ImVec2(0.0f, 18.0f * s));

                const float gap = 20.0f * s;
                const float ecw = (cw - gap) * 0.5f;
                const float ech = 230.0f * s;
                auto ecard = [&](int idx, const char* title, const char* sub, const char* desc, const char* exe_name) {
                    const bool active = (cfg.engine == (idx == 1 ? "compatibility" : "blackwall"));
                    const bool installed = !DiscoverSiblingRunner(argc > 0 ? argv[0] : nullptr,
                                                                  idx == 1 ? "compatibility" : "blackwall").empty();
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, Rgba(active ? 0x1D1014FFU : 0x14141BFFU, 0.94f));
                    ImGui::PushStyleColor(ImGuiCol_Border, Rgba(active ? kColCrimson : 0xFFFFFF18U, active ? 0.80f : 1.0f));
                    ImGui::BeginChild(idx == 0 ? "ec_bw" : "ec_cp", ImVec2(ecw, ech), ImGuiChildFlags_Borders);
                    ImDrawList* cdl = ImGui::GetWindowDrawList();
                    const ImVec2 cp = ImGui::GetWindowPos();
                    DrawChip(cdl, ImVec2(cp.x + 22.0f * s, cp.y + 20.0f * s),
                             active ? "ACTIVE" : sub, active ? kColCrimsonHot : kColInfo, fonts.small, s);
                    const char* inst_txt = installed ? "INSTALLED" : "MISSING";
                    ImGui::PushFont(fonts.small);
                    const float inst_w = ImGui::CalcTextSize(inst_txt).x + 20.0f * s;
                    ImGui::PopFont();
                    DrawChip(cdl, ImVec2(cp.x + ecw - 22.0f * s - inst_w, cp.y + 20.0f * s),
                             inst_txt, installed ? kColOk : kColWarn, fonts.small, s);

                    ImGui::SetCursorPos(ImVec2(22.0f * s, 60.0f * s));
                    ImGui::PushFont(fonts.title);
                    ImGui::TextColored(Rgba(kColWhite), "%s", title);
                    ImGui::PopFont();
                    ImGui::SetCursorPos(ImVec2(22.0f * s, 92.0f * s));
                    ImGui::PushTextWrapPos(ecw - 22.0f * s);
                    ImGui::TextColored(Rgba(kColTextSub), "%s", desc);
                    ImGui::PopTextWrapPos();
                    ImGui::SetCursorPos(ImVec2(22.0f * s, ech - 54.0f * s));
                    ImGui::BeginDisabled(is_running);
                    if (active) {
                        DrawGhostPillButton(idx == 0 ? "ec_act0" : "ec_act1", "Selected",
                                            ImVec2(126.0f * s, 36.0f * s), true, s, fonts.small);
                    } else if (DrawBigPlayButton(idx == 0 ? "ec_use0" : "ec_use1", "Use Engine",
                                                 ImVec2(148.0f * s, 36.0f * s), false, fonts.small, s, false, false)) {
                        apply_engine(idx);
                    }
                    ImGui::EndDisabled();
                    ImGui::PushFont(fonts.mono);
                    const float ex_w = ImGui::CalcTextSize(exe_name).x;
                    cdl->AddText(ImVec2(cp.x + ecw - 22.0f * s - ex_w, cp.y + ech - 43.0f * s), Col(kColTextMuted), exe_name);
                    ImGui::PopFont();
                    ImGui::EndChild();
                    ImGui::PopStyleColor(2);
                };

                ecard(0, "Blackwall Core", "PRIMARY",
                      "Original C++20 title runner with D3D12 / Vulkan backends, doctor diagnostics, and pipeline warm-up.",
                      "blackwall.exe");
                ImGui::SameLine(0.0f, gap);
                ecard(1, "Blackwall Compatibility", "SECOND ENGINE",
                      "Windows D3D12 compatibility runtime with translated and native paths, F1 overlay, and isolated shader cache.",
                      "bwcompat.exe");

                ImGui::Dummy(ImVec2(0.0f, 20.0f * s));
                DrawHairlineDivider(cw, s);
                ImGui::PushFont(fonts.mono);
                ImGui::TextColored(Rgba(kColTextMuted), "Active profile folder: %s", profile_dir.string().c_str());
                ImGui::TextColored(Rgba(kColTextMuted), "Active runner binary : %s",
                                   cfg.runner_path.empty() ? "(not found)" : cfg.runner_path.c_str());
                ImGui::PopFont();
            } else if (active_tab == TopTab::kSystem) {
                ImGui::PushFont(fonts.page);
                ImGui::TextColored(Rgba(kColWhite), "System");
                ImGui::PopFont();
                ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
                const char* ssubs[] = {"Health", "Console"};
                sys_sub = static_cast<SystemSubTab>(DrawSegmentedControl("sys_sub", ssubs, 2, static_cast<int>(sys_sub),
                                                                         220.0f * s, 36.0f * s, s, fonts.body_bold));
                ImGui::Dummy(ImVec2(0.0f, 16.0f * s));

                if (sys_sub == SystemSubTab::kHealth) {
                    const float hw = cw - 300.0f * s;
                    auto hrow = [&](const char* label, const std::string& val, std::uint32_t c) {
                        const float ry = ImGui::GetCursorPosY();
                        ImGui::PushFont(fonts.body_bold);
                        ImGui::TextColored(Rgba(kColWhite), "%s", label);
                        ImGui::PopFont();
                        ImGui::SetCursorPos(ImVec2(170.0f * s, ry));
                        ImGui::PushTextWrapPos(hw - 6.0f * s);
                        ImGui::TextColored(Rgba(c), "%s", val.c_str());
                        ImGui::PopTextWrapPos();
                        ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
                        DrawHairlineDivider(hw, s);
                    };
                    hrow("GPU Adapter", gpu_label + (gpu_vram.empty() ? "" : ("  (" + gpu_vram + ")")), kColTextSub);
                    hrow("Host Check", doc_ready ? (doc_pass ? "PASS" : "WARN") : "Running...", doc_pass ? kColOk : kColWarn);
                    hrow("Game Folder", pkg_ok ? cfg.package_dir : "Not selected", pkg_ok ? kColOk : kColWarn);
                    hrow("Runner Binary", runner_ok ? cfg.runner_path : "Missing", runner_ok ? kColOk : kColFail);
                    hrow("Profile Isolation", profile_dir.filename().string(), kColInfo);

                    ImGui::SetCursorPos(ImVec2(hw + 28.0f * s, 108.0f * s));
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, Rgba(0x14141CFFU, 0.90f));
                    ImGui::BeginChild("HelpBox", ImVec2(272.0f * s, 224.0f * s), ImGuiChildFlags_Borders);
                    ImGui::SetCursorPos(ImVec2(20.0f * s, 18.0f * s));
                    ImGui::BeginGroup();
                    ImGui::PushFont(fonts.title);
                    ImGui::TextColored(Rgba(kColWhite), "Diagnostics");
                    ImGui::PopFont();
                    ImGui::PushTextWrapPos(250.0f * s);
                    ImGui::TextColored(Rgba(kColTextMuted), "Export a redacted local zip containing logs, config, and doctor output.");
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0.0f, 12.0f * s));
                    if (DrawGhostPillButton("sys_zip", "Export Support Zip", ImVec2(228.0f * s, 36.0f * s), false, s, fonts.small)) {
                        std::filesystem::path zp, bd;
                        std::string err, doc_raw;
                        { std::lock_guard<std::mutex> lock(doctor_state.mutex); doc_raw = doctor_state.raw_json; }
                        std::vector<lilith::WindowsEventRecord> we;
                        { std::lock_guard<std::mutex> lock(win_events_mutex); we = last_win_events; }
                        if (lilith::ExportSupportBundleZip(cfg.data_root, cfg, log_buffer.Snapshot(), doc_raw, we, zp, bd, err)) {
                            log_buffer.Push(lilith::LogSignal::kPass, "diagnostics", "Exported: " + zp.string());
                            show_toast("Support zip exported", kColOk);
                        } else {
                            inline_error_banner = err;
                            show_toast("Export failed", kColFail);
                        }
                    }
                    ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
                    if (DrawGhostPillButton("sys_logs", "Open Logs Folder", ImVec2(228.0f * s, 36.0f * s), false, s, fonts.small)) {
                        OpenDirectoryInExplorer(std::filesystem::path(cfg.data_root) / "logs");
                    }
                    ImGui::EndGroup();
                    ImGui::EndChild();
                    ImGui::PopStyleColor();
                } else {
                    const char* flt[] = {"All", "Warnings", "Errors"};
                    console_filter = static_cast<ConsoleFilter>(DrawSegmentedControl("con_flt", flt, 3, static_cast<int>(console_filter),
                                                                                      260.0f * s, 32.0f * s, s, fonts.small));
                    ImGui::SameLine(cw - 196.0f * s);
                    if (DrawGhostPillButton("con_clr", "Clear", ImVec2(80.0f * s, 32.0f * s), false, s, fonts.small)) log_buffer.Clear();
                    ImGui::SameLine(0.0f, 8.0f * s);
                    if (DrawGhostPillButton("con_op", "Open Logs", ImVec2(104.0f * s, 32.0f * s), false, s, fonts.small)) {
                        OpenDirectoryInExplorer(std::filesystem::path(cfg.data_root) / "logs");
                    }
                    ImGui::Dummy(ImVec2(0.0f, 10.0f * s));
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, Rgba(0x09090DFFU, 0.94f));
                    ImGui::BeginChild("LogPane", ImVec2(cw, ch - 142.0f * s), ImGuiChildFlags_Borders);
                    ImGui::PushFont(fonts.mono);
                    const auto entries = log_buffer.Snapshot();
                    for (const auto& e : entries) {
                        if (console_filter == ConsoleFilter::kWarnings &&
                            e.signal != lilith::LogSignal::kWarn && e.signal != lilith::LogSignal::kFail && e.signal != lilith::LogSignal::kStderr) continue;
                        if (console_filter == ConsoleFilter::kErrors &&
                            e.signal != lilith::LogSignal::kFail && e.signal != lilith::LogSignal::kStderr) continue;
                        ImGui::SetCursorPosX(12.0f * s);
                        ImGui::TextColored(SignalVec4(e.signal), "[%-6s]", lilith::LogSignalTag(e.signal));
                        ImGui::SameLine();
                        ImGui::TextWrapped("%s", e.text.c_str());
                    }
                    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
                    ImGui::PopFont();
                    ImGui::EndChild();
                    ImGui::PopStyleColor();
                }
            } else {
                // Tools tab
                ImGui::PushFont(fonts.page);
                ImGui::TextColored(Rgba(kColWhite), "Tools");
                ImGui::PopFont();
                ImGui::TextColored(Rgba(kColTextMuted), "Shader preparation, folders, and resolved command preview.");
                ImGui::Dummy(ImVec2(0.0f, 16.0f * s));

                const float gap = 18.0f * s;
                const float tw = (cw - gap) * 0.5f;
                const float th = 128.0f * s;
                auto tcard = [&](const char* cid, const char* title, const char* desc, const char* btn, auto fn) {
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, Rgba(0x14141CFFU, 0.90f));
                    ImGui::BeginChild(cid, ImVec2(tw, th), ImGuiChildFlags_Borders);
                    ImGui::SetCursorPos(ImVec2(20.0f * s, 16.0f * s));
                    ImGui::BeginGroup();
                    ImGui::PushFont(fonts.title);
                    ImGui::TextColored(Rgba(kColWhite), "%s", title);
                    ImGui::PopFont();
                    ImGui::PushTextWrapPos(tw - 20.0f * s);
                    ImGui::TextColored(Rgba(kColTextMuted), "%s", desc);
                    ImGui::PopTextWrapPos();
                    ImGui::SetCursorPos(ImVec2(20.0f * s, th - 48.0f * s));
                    if (DrawGhostPillButton(btn, btn, ImVec2(168.0f * s, 32.0f * s), false, s, fonts.small)) fn();
                    ImGui::EndGroup();
                    ImGui::EndChild();
                    ImGui::PopStyleColor();
                };

                ImGui::BeginDisabled(is_running);
                tcard("t_warm", "Prepare Shaders", "Pre-compile shaders and pipelines for the active engine.", "Run Warm-up", [&]() {
                    StartWarmup(cfg, child_runner, log_buffer, active_run_is_play,
                                progress_fraction, progress_label, inline_error_banner, active_tab, sys_sub);
                });
                ImGui::EndDisabled();
                ImGui::SameLine(0.0f, gap);
                tcard("t_prof", "Profile Folder", "Open isolated saves, shader cache, and data for this engine.", "Open Profile", [&]() {
                    OpenDirectoryInExplorer(profile_dir);
                });

                ImGui::Dummy(ImVec2(0.0f, gap));
                const std::filesystem::path logs_dir = std::filesystem::path(cfg.data_root) / "logs";
                const lilith::StageCommand prev = lilith::BuildStageCommand(lilith::LaunchStage::kPlay, cfg, {}, false, logs_dir);
                ImGui::PushStyleColor(ImGuiCol_ChildBg, Rgba(0x09090DFFU, 0.94f));
                ImGui::BeginChild("t_cmd", ImVec2(cw, 136.0f * s), ImGuiChildFlags_Borders);
                ImGui::SetCursorPos(ImVec2(20.0f * s, 16.0f * s));
                ImGui::BeginGroup();
                ImGui::PushFont(fonts.small);
                ImGui::TextColored(Rgba(kColTextMuted), "RESOLVED PLAY COMMAND");
                ImGui::PopFont();
                ImGui::PushFont(fonts.mono);
                ImGui::PushTextWrapPos(cw - 24.0f * s);
                ImGui::TextColored(Rgba(kColWhite), "%s", prev.command_line.c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopFont();
                ImGui::SetCursorPos(ImVec2(20.0f * s, 88.0f * s));
                if (DrawGhostPillButton("t_copy", "Copy Command", ImVec2(148.0f * s, 32.0f * s), false, s, fonts.small)) {
                    SDL_SetClipboardText(prev.command_line.c_str());
                    show_toast("Command copied", kColInfo);
                }
                ImGui::EndGroup();
                ImGui::EndChild();
                ImGui::PopStyleColor();
            }

            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();

            // Docked bottom Play bar across all secondary pages.
            const float bar_y = w1.y - bottom_bar_h;
            bg->AddRectFilled(ImVec2(w0.x, bar_y), w1, Col(0x08080CFFU, 0.95f));
            bg->AddLine(ImVec2(w0.x, bar_y), ImVec2(w1.x, bar_y), Col(kColWhite, 0.10f), 1.0f);
            ImGui::PushFont(fonts.small);
            bg->AddText(ImVec2(w0.x + edge_x, bar_y + 20.0f * s), Col(kColWhite), ("v" + std::string(lilith::kVersionString)).c_str());
            bg->AddText(ImVec2(w0.x + edge_x, bar_y + 38.0f * s), Col(kColTextMuted), status_headline.c_str());
            const std::string sum_str = std::string(is_compat ? "Blackwall Compatibility" : "Blackwall Core") +
                                        "  ·  " + (is_compat ? cfg.compat_renderer : cfg.gpu_backend) +
                                        (pkg_ok ? ("  ·  " + DerivePackageTitle(cfg.package_dir)) : "");
            bg->AddText(ImVec2(w0.x + edge_x + 150.0f * s, bar_y + 28.0f * s), Col(kColTextSub), sum_str.c_str());
            ImGui::PopFont();
            ImGui::SetCursorScreenPos(ImVec2(w1.x - edge_x - 166.0f * s, bar_y + 15.0f * s));
            if (!is_running) {
                if (DrawBigPlayButton("dock_play", "Play", ImVec2(166.0f * s, 42.0f * s), false, fonts.body_bold, s, false)) {
                    trigger_play();
                }
            } else {
                if (DrawBigPlayButton("dock_stop", "Stop", ImVec2(166.0f * s, 42.0f * s), true, fonts.body_bold, s, false)) {
                    child_runner.RequestStop(2000);
                }
            }
        }

        // Toast pill top-right under nav.
        if (!toast_text.empty() && SDL_GetTicks() < toast_until_ms) {
            ImDrawList* fdl = ImGui::GetForegroundDrawList();
            ImGui::PushFont(fonts.small);
            const ImVec2 ts = ImGui::CalcTextSize(toast_text.c_str());
            const float tw = ts.x + 30.0f * s;
            const float th = ts.y + 14.0f * s;
            const ImVec2 t0(w1.x - edge_x - tw, w0.y + 68.0f * s);
            fdl->AddRectFilled(t0, ImVec2(t0.x + tw, t0.y + th), Col(0x16161EFFU, 0.96f), th * 0.5f);
            fdl->AddRect(t0, ImVec2(t0.x + tw, t0.y + th), Col(toast_col, 0.72f), th * 0.5f, 0, 1.0f);
            fdl->AddText(ImVec2(t0.x + 15.0f * s, t0.y + 7.0f * s), Col(toast_col), toast_text.c_str());
            ImGui::PopFont();
        }

        ImGui::End();
        ImGui::Render();

        SDL_SetRenderDrawColorFloat(renderer, clear_rgba[0], clear_rgba[1], clear_rgba[2], clear_rgba[3]);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }

    if (doctor_thread.joinable()) doctor_thread.join();
    if (win_events_thread.joinable()) win_events_thread.join();

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
