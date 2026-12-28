// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "blackwall/runtime/boot_status.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>

#if defined(_WIN32)
#include <windows.h>

#include "blackwall/gpu/d3d12_xs_abi.h"
#include "blackwall/gpu/dred_forensics.h"
#include "boot_status_logo_data.h"
#endif

namespace blackwall::runtime {

namespace {

std::atomic<uint32_t> g_boot_status_phase{static_cast<uint32_t>(BootStatusPhase::Boot)};

std::string FormatStatusBody(const BootStatusSnapshot& snapshot) {
    if (snapshot.first_frame_presented) return {};
    std::string line = BootStatusPhaseName(snapshot.phase);
    line += " | pipeline created/refused ";
    line += std::to_string(snapshot.pipelines_created);
    line += "/";
    line += std::to_string(snapshot.pipelines_refused);
    line += " | com reuse/sweep ";
    line += std::to_string(snapshot.com_reused);
    line += "/";
    line += std::to_string(snapshot.com_swept);
    if (snapshot.removal_reason != 0) {
        char reason[40] = {};
        std::snprintf(reason, sizeof(reason), "0x%08X",
                      static_cast<unsigned>(static_cast<uint32_t>(snapshot.removal_reason)));
        line += " | removed ";
        line += reason;
    }
    return line;
}

#if defined(_WIN32)
constexpr UINT_PTR kBootStatusTimerId = 0xB007;
constexpr UINT_PTR kBootStatusAnimationTimerId = 0xB008;
constexpr UINT kBootStatusTimerMs = 1000;
constexpr UINT kBootStatusAnimationMs = 40;

// The shim export is resolved per tick because the d3d12_xs module may not be
// loaded when the guest creates its window: a short-lived window sees zeroes
// and a later tick picks up the counters once the shim is in the process.
struct ShimCounters {
    uint64_t presented_frames = 0;
    D3D12XBOX_PIPELINE_CACHE_DESC_STATS stats = {};
};

ShimCounters ReadShimCounters() {
    ShimCounters out;
    const HMODULE shim = GetModuleHandleA("d3d12_xs.dll");
    if (shim == nullptr) return out;
    using GetStatsFn = int32_t (*)(D3D12XBOX_PIPELINE_CACHE_DESC_STATS*);
    using PresentedFn = uint64_t (*)();
    const auto get_stats = reinterpret_cast<GetStatsFn>(
        GetProcAddress(shim, "BlackwallGetPipelineCacheDescStats"));
    const auto presented = reinterpret_cast<PresentedFn>(
        GetProcAddress(shim, "BlackwallPresentedFrameCount"));
    if (get_stats != nullptr) {
        (void)get_stats(&out.stats);
    }
    if (presented != nullptr) {
        out.presented_frames = presented();
    }
    return out;
}

BootStatusSnapshot CollectBootStatusSnapshot() {
    BootStatusSnapshot snapshot;
    snapshot.phase = CurrentBootStatusPhase();
    const ShimCounters shim = ReadShimCounters();
    snapshot.pipelines_created = shim.stats.Created;
    snapshot.pipelines_refused = shim.stats.Refused;
    snapshot.com_created = shim.stats.ComCreated;
    snapshot.com_reused = shim.stats.ComReused;
    snapshot.com_swept = shim.stats.ComSwept;
    snapshot.com_ceiling_refused = shim.stats.ComCeilingRefused;
    snapshot.com_resident = shim.stats.ComResident;
    snapshot.first_frame_presented = shim.presented_frames != 0;
    blackwall::gpu::DeviceRemovalStateFixed removal;
    blackwall::gpu::ReadDeviceRemovalStateFixed(&removal);
    if (removal.readable && removal.removed) snapshot.removal_reason = removal.hresult;
    return snapshot;
}

struct BootStatusWindowState {
    WNDPROC old_proc = nullptr;
    BootStatusSnapshot snapshot;
};

std::mutex g_boot_status_windows_mutex;
std::unordered_map<HWND, BootStatusWindowState> g_boot_status_windows;

struct FacetAnimation {
    float dx = 0.0f;
    float dy = 0.0f;
    float rot = 0.0f;
    float scale = 1.0f;
    float opacity = 1.0f;
};

float SmoothStep(float value) {
    if (value < 0.0f) value = 0.0f;
    if (value > 1.0f) value = 1.0f;
    return value * value * (3.0f - 2.0f * value);
}

float Lerp(float from, float to, float amount) {
    return from + (to - from) * amount;
}

FacetAnimation SampleFacet(const boot_status_logo::LogoPolygon& polygon, double seconds) {
    const float period = boot_status_logo::kLogoAnimationSeconds;
    const double local = seconds - static_cast<double>(polygon.delay);
    if (local <= 0.0) return FacetAnimation{};
    const float t = static_cast<float>(
        std::fmod(local, static_cast<double>(period)) / static_cast<double>(period));
    if (t <= 0.08f || t >= 0.72f) return FacetAnimation{};
    FacetAnimation result;
    auto blend_to = [&](float amount, float dx, float dy, float rot, float scale,
                        float opacity) {
        const float u = SmoothStep(amount);
        result.dx = Lerp(0.0f, dx, u);
        result.dy = Lerp(0.0f, dy, u);
        result.rot = Lerp(0.0f, rot, u);
        result.scale = Lerp(1.0f, scale, u);
        result.opacity = Lerp(1.0f, opacity, u);
    };
    if (t < 0.36f) {
        blend_to((t - 0.08f) / 0.28f, polygon.dx, polygon.dy, polygon.rot, polygon.scale,
                 0.32f);
    } else if (t < 0.46f) {
        const float u = SmoothStep((t - 0.36f) / 0.10f);
        result.dx = Lerp(polygon.dx, polygon.dx2, u);
        result.dy = Lerp(polygon.dy, polygon.dy2, u);
        result.rot = Lerp(polygon.rot, polygon.rot2, u);
        result.scale = polygon.scale;
        result.opacity = Lerp(0.32f, 0.22f, u);
    } else {
        const float u = SmoothStep((t - 0.46f) / 0.26f);
        result.dx = Lerp(polygon.dx2, 0.0f, u);
        result.dy = Lerp(polygon.dy2, 0.0f, u);
        result.rot = Lerp(polygon.rot2, 0.0f, u);
        result.scale = Lerp(polygon.scale, 1.0f, u);
        result.opacity = Lerp(0.22f, 1.0f, u);
    }
    return result;
}

COLORREF BlendToBlack(unsigned char r, unsigned char g, unsigned char b, float opacity) {
    if (opacity < 0.0f) opacity = 0.0f;
    if (opacity > 1.0f) opacity = 1.0f;
    return RGB(static_cast<int>(r * opacity), static_cast<int>(g * opacity),
               static_cast<int>(b * opacity));
}

void PaintBootStatusWindow(int width, int height, HDC target_dc,
                           const BootStatusSnapshot& snapshot) {
    if (width <= 0 || height <= 0) return;
    RECT client = {0, 0, width, height};

    HDC memory = CreateCompatibleDC(target_dc);
    if (memory == nullptr) return;
    HBITMAP bitmap = CreateCompatibleBitmap(target_dc, width, height);
    if (bitmap == nullptr) {
        DeleteDC(memory);
        return;
    }
    const HGDIOBJ old_bitmap = SelectObject(memory, bitmap);

    HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(memory, &client, black);
    DeleteObject(black);

    const float scale = static_cast<float>(std::min(width, height)) * 0.62f / 512.0f;
    const float offset_x = (static_cast<float>(width) - 512.0f * scale) * 0.5f;
    const float offset_y = (static_cast<float>(height) - 512.0f * scale) * 0.5f -
                           static_cast<float>(height) * 0.05f;

    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now.time_since_epoch()).count();
    constexpr float kPi = 3.14159265358979323846f;
    for (const auto& polygon : boot_status_logo::kLogoPolygons) {
        const FacetAnimation animation = SampleFacet(polygon, seconds);
        const float center_x = (polygon.x0 + polygon.x1 + polygon.x2) / 3.0f;
        const float center_y = (polygon.y0 + polygon.y1 + polygon.y2) / 3.0f;
        const float angle = animation.rot * kPi / 180.0f;
        const float cosine = std::cos(angle);
        const float sine = std::sin(angle);
        const float xs[3] = {polygon.x0, polygon.x1, polygon.x2};
        const float ys[3] = {polygon.y0, polygon.y1, polygon.y2};
        POINT points[3] = {};
        for (int i = 0; i < 3; ++i) {
            const float local_x = (xs[i] - center_x) * animation.scale;
            const float local_y = (ys[i] - center_y) * animation.scale;
            const float rotated_x = local_x * cosine - local_y * sine;
            const float rotated_y = local_x * sine + local_y * cosine;
            const float source_x = center_x + rotated_x + animation.dx;
            const float source_y = center_y + rotated_y + animation.dy;
            points[i].x = static_cast<LONG>(std::lround(offset_x + source_x * scale));
            points[i].y = static_cast<LONG>(std::lround(offset_y + source_y * scale));
        }
        const HBRUSH brush = CreateSolidBrush(
            BlendToBlack(polygon.r, polygon.g, polygon.b, animation.opacity));
        const int stroke_width = std::max(
            1, static_cast<int>(std::lround((polygon.red_group ? 1.6f : 0.6f) * scale)));
        const COLORREF stroke_color =
            polygon.red_group ? RGB(255, 30, 56) : RGB(226, 232, 240);
        const HPEN pen = CreatePen(PS_SOLID, stroke_width, stroke_color);
        const HGDIOBJ old_brush = SelectObject(memory, brush);
        const HGDIOBJ old_pen = SelectObject(memory, pen);
        Polygon(memory, points, 3);
        SelectObject(memory, old_pen);
        SelectObject(memory, old_brush);
        DeleteObject(pen);
        DeleteObject(brush);
    }

    const std::string status_line = FormatBootStatusLine(snapshot);
    if (!status_line.empty()) {
        const int text_top = static_cast<int>(offset_y + 472.0f * scale) + 24;
        RECT text_rect = {16, text_top, width - 16, text_top + 30};
        if (text_rect.bottom > height - 6) {
            text_rect.top = height - 36;
            text_rect.bottom = height - 6;
        }
        HFONT font = CreateFontA(-16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
        const HGDIOBJ old_font = SelectObject(memory, font);
        SetBkMode(memory, TRANSPARENT);
        SetTextColor(memory, RGB(203, 213, 225));
        DrawTextA(memory, status_line.c_str(), -1, &text_rect,
                  DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        SelectObject(memory, old_font);
        DeleteObject(font);
    }

    BitBlt(target_dc, 0, 0, width, height, memory, 0, 0, SRCCOPY);
    SelectObject(memory, old_bitmap);
    DeleteObject(bitmap);
    DeleteDC(memory);
}

void StopBootStatusWindow(HWND hwnd, WNDPROC old_proc) {
    KillTimer(hwnd, kBootStatusTimerId);
    KillTimer(hwnd, kBootStatusAnimationTimerId);
    SetWindowTextA(hwnd, kBootStatusBaseTitle);
    if (old_proc != nullptr) {
        SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(old_proc));
    }
    InvalidateRect(hwnd, nullptr, TRUE);
}

void RefreshBootStatusWindow(HWND hwnd) {
    const BootStatusSnapshot snapshot = CollectBootStatusSnapshot();
    WNDPROC old_proc = nullptr;
    bool missing = false;
    {
        std::lock_guard<std::mutex> lock(g_boot_status_windows_mutex);
        auto it = g_boot_status_windows.find(hwnd);
        if (it == g_boot_status_windows.end()) {
            missing = true;
        } else {
            old_proc = it->second.old_proc;
            it->second.snapshot = snapshot;
            if (snapshot.first_frame_presented) g_boot_status_windows.erase(it);
        }
    }
    if (missing) return;
    if (snapshot.first_frame_presented) {
        StopBootStatusWindow(hwnd, old_proc);
        return;
    }
    SetWindowTextA(hwnd, FormatBootStatusTitle(snapshot).c_str());
    InvalidateRect(hwnd, nullptr, FALSE);
}

LRESULT ForwardWindowProc(WNDPROC proc, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (proc == nullptr) {
        return IsWindowUnicode(hwnd) ? DefWindowProcW(hwnd, msg, wp, lp)
                                     : DefWindowProcA(hwnd, msg, wp, lp);
    }
    return IsWindowUnicode(hwnd) ? CallWindowProcW(proc, hwnd, msg, wp, lp)
                                 : CallWindowProcA(proc, hwnd, msg, wp, lp);
}

LRESULT CALLBACK BootStatusWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC old_proc = nullptr;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(g_boot_status_windows_mutex);
        auto it = g_boot_status_windows.find(hwnd);
        if (it != g_boot_status_windows.end()) {
            old_proc = it->second.old_proc;
            found = true;
        }
    }
    if (!found) return ForwardWindowProc(nullptr, hwnd, msg, wp, lp);
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint = {};
            HDC dc = BeginPaint(hwnd, &paint);
            BootStatusSnapshot snapshot;
            {
                std::lock_guard<std::mutex> lock(g_boot_status_windows_mutex);
                auto it = g_boot_status_windows.find(hwnd);
                if (it != g_boot_status_windows.end()) snapshot = it->second.snapshot;
            }
            RECT client = {};
            GetClientRect(hwnd, &client);
            PaintBootStatusWindow(client.right - client.left, client.bottom - client.top, dc,
                                  snapshot);
            EndPaint(hwnd, &paint);
            return 0;
        }
        case WM_TIMER:
            if (wp == kBootStatusTimerId) {
                RefreshBootStatusWindow(hwnd);
                return 0;
            }
            if (wp == kBootStatusAnimationTimerId) {
                if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            break;
        case WM_NCDESTROY: {
            {
                std::lock_guard<std::mutex> lock(g_boot_status_windows_mutex);
                auto it = g_boot_status_windows.find(hwnd);
                if (it != g_boot_status_windows.end()) {
                    old_proc = it->second.old_proc;
                    g_boot_status_windows.erase(it);
                }
            }
            KillTimer(hwnd, kBootStatusTimerId);
            KillTimer(hwnd, kBootStatusAnimationTimerId);
            return ForwardWindowProc(old_proc, hwnd, msg, wp, lp);
        }
        default:
            break;
    }
    return ForwardWindowProc(old_proc, hwnd, msg, wp, lp);
}
#endif

}  // namespace

const char* BootStatusPhaseName(BootStatusPhase phase) noexcept {
    switch (phase) {
        case BootStatusPhase::Boot: return "boot";
        case BootStatusPhase::Inspect: return "inspect";
        case BootStatusPhase::Prepare: return "prepare";
        case BootStatusPhase::Map: return "map";
        case BootStatusPhase::Guest: return "guest";
        case BootStatusPhase::Spawn: return "spawn";
        case BootStatusPhase::Wait: return "wait";
        case BootStatusPhase::FirstFrame: return "first frame";
    }
    return "boot";
}

BootStatusPhase BootStatusPhaseFromName(const char* name) noexcept {
    if (name == nullptr) return BootStatusPhase::Boot;
    const std::string text(name);
    if (text == "inspect") return BootStatusPhase::Inspect;
    if (text == "prepare") return BootStatusPhase::Prepare;
    if (text == "map") return BootStatusPhase::Map;
    if (text == "guest") return BootStatusPhase::Guest;
    if (text == "spawn") return BootStatusPhase::Spawn;
    if (text == "wait") return BootStatusPhase::Wait;
    if (text == "first frame") return BootStatusPhase::FirstFrame;
    return BootStatusPhase::Boot;
}

void SetBootStatusPhase(BootStatusPhase phase) noexcept {
    g_boot_status_phase.store(static_cast<uint32_t>(phase), std::memory_order_relaxed);
}

BootStatusPhase CurrentBootStatusPhase() noexcept {
    return static_cast<BootStatusPhase>(g_boot_status_phase.load(std::memory_order_relaxed));
}

bool BootStatusEnabled() {
    const char* value = std::getenv("BLACKWALL_BOOT_STATUS");
    if (value == nullptr || value[0] == '\0') return true;
    return !(value[0] == '0' && value[1] == '\0');
}

std::string FormatBootStatusLine(const BootStatusSnapshot& snapshot) {
    return FormatStatusBody(snapshot);
}

std::string FormatBootStatusTitle(const BootStatusSnapshot& snapshot) {
    if (snapshot.first_frame_presented) return kBootStatusBaseTitle;
    std::string title = kBootStatusBaseTitle;
    title += " - ";
    title += FormatStatusBody(snapshot);
    return title;
}

void AttachBootStatusToWindow(void* native_window) {
#if defined(_WIN32)
    if (native_window == nullptr || !BootStatusEnabled()) return;
    HWND hwnd = static_cast<HWND>(native_window);
    const BootStatusSnapshot snapshot = CollectBootStatusSnapshot();
    if (snapshot.first_frame_presented) return;
    WNDPROC old_proc = reinterpret_cast<WNDPROC>(GetWindowLongPtrA(hwnd, GWLP_WNDPROC));
    if (old_proc == nullptr) return;
    {
        std::lock_guard<std::mutex> lock(g_boot_status_windows_mutex);
        if (g_boot_status_windows.find(hwnd) != g_boot_status_windows.end()) return;
        g_boot_status_windows[hwnd] = BootStatusWindowState{old_proc, snapshot};
    }
    if (SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&BootStatusWindowProc)) == 0 &&
        GetLastError() != 0) {
        std::lock_guard<std::mutex> lock(g_boot_status_windows_mutex);
        g_boot_status_windows.erase(hwnd);
        return;
    }
    SetTimer(hwnd, kBootStatusTimerId, kBootStatusTimerMs, nullptr);
    SetTimer(hwnd, kBootStatusAnimationTimerId, kBootStatusAnimationMs, nullptr);
    // Issue #1245: force the first black paint synchronously so the window is
    // never left showing a white default surface before the first tick.
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
    UpdateWindow(hwnd);
#else
    (void)native_window;
#endif
}

bool BootStatusSurfaceActive() {
#if defined(_WIN32)
    if (!BootStatusEnabled()) return false;
    return !CollectBootStatusSnapshot().first_frame_presented;
#else
    return false;
#endif
}

bool PaintBootStatusSurface(void* native_dc, int width, int height) {
#if defined(_WIN32)
    if (native_dc == nullptr || width <= 0 || height <= 0) return false;
    if (!BootStatusEnabled()) return false;
    const BootStatusSnapshot snapshot = CollectBootStatusSnapshot();
    if (snapshot.first_frame_presented) return false;
    PaintBootStatusWindow(width, height, static_cast<HDC>(native_dc), snapshot);
    return true;
#else
    (void)native_dc;
    (void)width;
    (void)height;
    return false;
#endif
}

std::string CurrentBootStatusTitle() {
#if defined(_WIN32)
    if (!BootStatusEnabled()) return kBootStatusBaseTitle;
    const BootStatusSnapshot snapshot = CollectBootStatusSnapshot();
    if (snapshot.first_frame_presented) return kBootStatusBaseTitle;
    return FormatBootStatusTitle(snapshot);
#else
    return kBootStatusBaseTitle;
#endif
}

}  // namespace blackwall::runtime
