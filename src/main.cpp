// PixelTrigger v2 - Dear ImGui 1.91.8 (Win32 + DX11)
// Build: MSVC, C++17, link d3d11 / dxgi / dwmapi (pragmas below).
// Use only where automated input is permitted.

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define IMGUI_DEFINE_MATH_OPERATORS
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <objidl.h>
#include <winhttp.h>
#include <unknwn.h>
#include <d3d11.h>
#include <tchar.h>
#include <atomic>
#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
using std::min;     // GDI+ headers call min/max unqualified (NOMINMAX is set)
using std::max;
#include <gdiplus.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>
#include "imgui.h"
#include "backends/imgui_impl_win32.h"
#include "backends/imgui_impl_dx11.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "windowsapp.lib")

// ============================================================================
//  Settings
// ============================================================================
struct ColorRule {
    bool enabled = true;
    char name[24] = "Color";
    int r = 255, g = 0, b = 0;
    int mode = 0;                       // 0 = RGB box, 1 = HSV
    int tol = 18;                       // RGB tolerance (+/-)
    int hTol = 10, sTol = 35, vTol = 35; // HSV tolerances (deg, %, %)
    int minPixels = 1;                  // sampled pixels needed for a match
};

struct Settings {
    // capture
    int regionW = 80, regionH = 80, offX = 0, offY = 0, stride = 1;
    // timing
    int intervalMs = 20, preMin = 35, preMax = 90, holdMs = 45, cooldownMs = 250;
    // keys
    int outVk = 'F';
    int hotkeyVk = VK_F8;
    int holdVk = VK_RBUTTON;
    int activation = 0;                 // 0 = toggle, 1 = only while hold key is down
    // safety
    int maxHits = 0;                    // 0 = off
    int maxMinutes = 0;                 // 0 = off
    char windowFilter[64] = "";         // only run while foreground title contains this
    // colors
    ColorRule colors[4];
    // appearance
    int accent = 0;
    float uiScale = 1.0f;
    bool alwaysOnTop = false;
    bool highlight = true;              // highlight matching pixels in the live view
    bool beep = false;                  // short system sound on every trigger

    // --- Now Playing overlay module ---
    bool npEnabled = false;
    int npAnchor = 1;                   // 0..8 = 3x3 screen grid (row*3+col), 9 = custom (dragged)
    int npMarginX = 24, npMarginY = 24; // distance from the screen edge (px at 100% DPI)
    int npCustomX = 100, npCustomY = 100;
    int npScale = 100;                  // 50..250 %
    int npOpacity = 100;                // 20..100 %
    bool npShowPaused = true, npShadow = true, npShowEq = true, npTint = true, npLookup = true;
    int npAccentMode = 0;               // 0 = Spotify green, 1 = album color, 2 = app accent
    int npTextR = 255, npTextG = 255, npTextB = 255;
    int npToggleVk = VK_F9, npPlayVk = 0, npNextVk = 0, npPrevVk = 0, npMuteVk = 0;

    Settings() {
        const char* names[4] = { "Red", "Green", "Blue", "Yellow" };
        const int rgb[4][3] = { {255,0,0}, {0,255,0}, {0,128,255}, {255,220,0} };
        for (int i = 0; i < 4; ++i) {
            std::snprintf(colors[i].name, sizeof(colors[i].name), "%s", names[i]);
            colors[i].r = rgb[i][0]; colors[i].g = rgb[i][1]; colors[i].b = rgb[i][2];
        }
    }
};

static Settings g_settings;
static std::mutex g_settingsMutex;
static std::atomic<bool> g_running{false};
static std::atomic<bool> g_shutdown{false};
static std::atomic<int> g_state{0};                 // 0 stopped, 1 waiting, 2 scanning
static std::atomic<unsigned long long> g_detections{0};
static std::atomic<unsigned long long> g_frames{0};
static std::atomic<unsigned long long> g_colorHits[4]{};
static std::atomic<int> g_lastColor{-1};
static std::atomic<int> g_scanMicros{0};
static std::atomic<long long> g_runStartMs{0};
static std::atomic<long long> g_lastHitMs{0};
// live preview (worker -> UI)
static std::atomic<bool> g_wantPreview{false};
static std::atomic<int> g_previewHit{-1};
static std::atomic<long long> g_prevStamp{0};
static std::mutex g_prevMutex;
static std::vector<uint32_t> g_prevPixels;
static int g_prevW = 0, g_prevH = 0;

static long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void Sanitize(Settings& s) {
    auto cl = [](int& v, int lo, int hi) { v = std::clamp(v, lo, hi); };
    cl(s.regionW, 4, 1000); cl(s.regionH, 4, 1000);
    cl(s.offX, -2000, 2000); cl(s.offY, -2000, 2000); cl(s.stride, 1, 16);
    cl(s.intervalMs, 1, 1000); cl(s.preMin, 0, 2000); cl(s.preMax, 0, 2000);
    cl(s.holdMs, 1, 2000); cl(s.cooldownMs, 0, 10000);
    cl(s.outVk, 1, 254); cl(s.hotkeyVk, 1, 254); cl(s.holdVk, 1, 254);
    cl(s.activation, 0, 1); cl(s.maxHits, 0, 100000); cl(s.maxMinutes, 0, 1440);
    cl(s.accent, 0, 4);
    cl(s.npAnchor, 0, 9); cl(s.npMarginX, 0, 2000); cl(s.npMarginY, 0, 2000);
    cl(s.npCustomX, -10000, 10000); cl(s.npCustomY, -10000, 10000);
    cl(s.npScale, 50, 250); cl(s.npOpacity, 20, 100); cl(s.npAccentMode, 0, 2);
    cl(s.npTextR, 0, 255); cl(s.npTextG, 0, 255); cl(s.npTextB, 0, 255);
    cl(s.npToggleVk, 0, 254); cl(s.npPlayVk, 0, 254); cl(s.npNextVk, 0, 254);
    cl(s.npPrevVk, 0, 254); cl(s.npMuteVk, 0, 254);
    s.uiScale = std::clamp(s.uiScale, 0.8f, 1.6f);
    s.windowFilter[sizeof(s.windowFilter) - 1] = 0;
    for (auto& c : s.colors) {
        c.name[sizeof(c.name) - 1] = 0;
        cl(c.r, 0, 255); cl(c.g, 0, 255); cl(c.b, 0, 255);
        cl(c.mode, 0, 1); cl(c.tol, 0, 120);
        cl(c.hTol, 0, 90); cl(c.sTol, 0, 100); cl(c.vTol, 0, 100); cl(c.minPixels, 1, 500);
    }
    if (s.preMin > s.preMax) std::swap(s.preMin, s.preMax);
}

// ---------------------------------------------------------------------------
//  Profile files (simple key=value text)
// ---------------------------------------------------------------------------
static bool SaveSettings(const std::string& path, const Settings& s) {
    std::ofstream f(path);
    if (!f) return false;
    f << "region_w=" << s.regionW << "\nregion_h=" << s.regionH
      << "\noff_x=" << s.offX << "\noff_y=" << s.offY << "\nstride=" << s.stride
      << "\ninterval=" << s.intervalMs << "\npre_min=" << s.preMin << "\npre_max=" << s.preMax
      << "\nhold=" << s.holdMs << "\ncooldown=" << s.cooldownMs
      << "\nout_vk=" << s.outVk << "\nhotkey_vk=" << s.hotkeyVk << "\nhold_vk=" << s.holdVk
      << "\nactivation=" << s.activation << "\nmax_hits=" << s.maxHits << "\nmax_minutes=" << s.maxMinutes
      << "\nwindow_filter=" << s.windowFilter
      << "\naccent=" << s.accent << "\nui_scale=" << s.uiScale << "\non_top=" << (s.alwaysOnTop ? 1 : 0)
      << "\nhighlight=" << (s.highlight ? 1 : 0) << "\nbeep=" << (s.beep ? 1 : 0)
      << "\nnp_enabled=" << (s.npEnabled ? 1 : 0) << "\nnp_anchor=" << s.npAnchor
      << "\nnp_mx=" << s.npMarginX << "\nnp_my=" << s.npMarginY
      << "\nnp_cx=" << s.npCustomX << "\nnp_cy=" << s.npCustomY
      << "\nnp_scale=" << s.npScale << "\nnp_opacity=" << s.npOpacity
      << "\nnp_paused=" << (s.npShowPaused ? 1 : 0) << "\nnp_shadow=" << (s.npShadow ? 1 : 0)
      << "\nnp_eq=" << (s.npShowEq ? 1 : 0) << "\nnp_tint=" << (s.npTint ? 1 : 0)
      << "\nnp_lookup=" << (s.npLookup ? 1 : 0) << "\nnp_accent=" << s.npAccentMode
      << "\nnp_tr=" << s.npTextR << "\nnp_tg=" << s.npTextG << "\nnp_tb=" << s.npTextB
      << "\nnp_k_toggle=" << s.npToggleVk << "\nnp_k_play=" << s.npPlayVk
      << "\nnp_k_next=" << s.npNextVk << "\nnp_k_prev=" << s.npPrevVk << "\nnp_k_mute=" << s.npMuteVk
      << "\n";
    for (int i = 0; i < 4; ++i) {
        const ColorRule& c = s.colors[i];
        f << "c" << i << "_en=" << (c.enabled ? 1 : 0) << "\nc" << i << "_name=" << c.name
          << "\nc" << i << "_r=" << c.r << "\nc" << i << "_g=" << c.g << "\nc" << i << "_b=" << c.b
          << "\nc" << i << "_mode=" << c.mode << "\nc" << i << "_tol=" << c.tol
          << "\nc" << i << "_h=" << c.hTol << "\nc" << i << "_s=" << c.sTol << "\nc" << i << "_v=" << c.vTol
          << "\nc" << i << "_min=" << c.minPixels << "\n";
    }
    return true;
}

static bool LoadSettings(const std::string& path, Settings& out) {
    std::ifstream f(path);
    if (!f) return false;
    std::map<std::string, std::string> kv;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    Settings s;
    auto I = [&](const std::string& k, int& v) {
        auto it = kv.find(k); if (it != kv.end()) v = std::atoi(it->second.c_str());
    };
    auto B = [&](const std::string& k, bool& v) {
        auto it = kv.find(k); if (it != kv.end()) v = std::atoi(it->second.c_str()) != 0;
    };
    auto S = [&](const std::string& k, char* dst, size_t cap) {
        auto it = kv.find(k); if (it != kv.end()) std::snprintf(dst, cap, "%s", it->second.c_str());
    };
    I("region_w", s.regionW); I("region_h", s.regionH); I("off_x", s.offX); I("off_y", s.offY); I("stride", s.stride);
    I("interval", s.intervalMs); I("pre_min", s.preMin); I("pre_max", s.preMax);
    I("hold", s.holdMs); I("cooldown", s.cooldownMs);
    I("out_vk", s.outVk); I("hotkey_vk", s.hotkeyVk); I("hold_vk", s.holdVk);
    I("activation", s.activation); I("max_hits", s.maxHits); I("max_minutes", s.maxMinutes);
    S("window_filter", s.windowFilter, sizeof(s.windowFilter));
    I("accent", s.accent); B("on_top", s.alwaysOnTop); B("highlight", s.highlight); B("beep", s.beep);
    B("np_enabled", s.npEnabled); I("np_anchor", s.npAnchor);
    I("np_mx", s.npMarginX); I("np_my", s.npMarginY); I("np_cx", s.npCustomX); I("np_cy", s.npCustomY);
    I("np_scale", s.npScale); I("np_opacity", s.npOpacity);
    B("np_paused", s.npShowPaused); B("np_shadow", s.npShadow); B("np_eq", s.npShowEq);
    B("np_tint", s.npTint); B("np_lookup", s.npLookup); I("np_accent", s.npAccentMode);
    I("np_tr", s.npTextR); I("np_tg", s.npTextG); I("np_tb", s.npTextB);
    I("np_k_toggle", s.npToggleVk); I("np_k_play", s.npPlayVk); I("np_k_next", s.npNextVk);
    I("np_k_prev", s.npPrevVk); I("np_k_mute", s.npMuteVk);
    { auto it = kv.find("ui_scale"); if (it != kv.end()) s.uiScale = (float)std::atof(it->second.c_str()); }
    for (int i = 0; i < 4; ++i) {
        const std::string p = "c" + std::to_string(i) + "_";
        ColorRule& c = s.colors[i];
        B(p + "en", c.enabled); S(p + "name", c.name, sizeof(c.name));
        I(p + "r", c.r); I(p + "g", c.g); I(p + "b", c.b);
        I(p + "mode", c.mode); I(p + "tol", c.tol);
        I(p + "h", c.hTol); I(p + "s", c.sTol); I(p + "v", c.vTol); I(p + "min", c.minPixels);
    }
    Sanitize(s);
    out = s;
    return true;
}

// ============================================================================
//  Detection engine
// ============================================================================
struct Prepared {
    bool en = false;
    int r = 0, g = 0, b = 0, tol = 0, mode = 0, minPix = 1;
    float h = 0, s = 0, v = 0, hT = 0, sT = 0, vT = 0;
};

static void RgbToHsv(int r, int g, int b, float& h, float& s, float& v) {
    const float rf = r / 255.f, gf = g / 255.f, bf = b / 255.f;
    const float mx = std::max({ rf, gf, bf }), mn = std::min({ rf, gf, bf });
    const float d = mx - mn;
    v = mx * 100.f;
    s = mx <= 0.f ? 0.f : d / mx * 100.f;
    if (d <= 1e-6f) h = 0.f;
    else if (mx == rf) h = 60.f * std::fmod((gf - bf) / d, 6.f);
    else if (mx == gf) h = 60.f * ((bf - rf) / d + 2.f);
    else h = 60.f * ((rf - gf) / d + 4.f);
    if (h < 0.f) h += 360.f;
}

static inline bool PixelMatches(const Prepared& p, int r, int g, int b) {
    if (p.mode == 0)
        return std::abs(r - p.r) <= p.tol && std::abs(g - p.g) <= p.tol && std::abs(b - p.b) <= p.tol;
    float h, s, v;
    RgbToHsv(r, g, b, h, s, v);
    if (std::fabs(s - p.s) > p.sT || std::fabs(v - p.v) > p.vT) return false;
    if (p.s < 8.f) return true;                // grey target: hue is meaningless
    float dh = std::fabs(h - p.h);
    if (dh > 180.f) dh = 360.f - dh;
    return dh <= p.hT;
}

struct Capturer {
    HDC screen = nullptr, mem = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ old = nullptr;
    void* bits = nullptr;
    int w = 0, h = 0;
    void Release() {
        if (mem && old) SelectObject(mem, old);
        if (dib) DeleteObject(dib);
        if (mem) DeleteDC(mem);
        if (screen) ReleaseDC(nullptr, screen);
        screen = nullptr; mem = nullptr; dib = nullptr; old = nullptr; bits = nullptr; w = h = 0;
    }
    bool Ensure(int nw, int nh) {
        if (dib && nw == w && nh == h) return true;
        Release();
        screen = GetDC(nullptr);
        if (!screen) return false;
        mem = CreateCompatibleDC(screen);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = nw;
        bmi.bmiHeader.biHeight = -nh;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!mem || !dib || !bits) { Release(); return false; }
        old = SelectObject(mem, dib);
        w = nw; h = nh;
        return true;
    }
    bool Grab(int left, int top) {
        return BitBlt(mem, 0, 0, w, h, screen, left, top, SRCCOPY | CAPTUREBLT) != 0;
    }
    ~Capturer() { Release(); }
};

static int ScanFrame(const Settings& s, Capturer& cap) {
    const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    const int w = std::clamp(s.regionW, 4, sw), h = std::clamp(s.regionH, 4, sh);
    const int left = std::clamp((sw - w) / 2 + s.offX, 0, sw - w);
    const int top = std::clamp((sh - h) / 2 + s.offY, 0, sh - h);
    if (!cap.Ensure(w, h) || !cap.Grab(left, top)) return -1;

    Prepared pr[4];
    bool any = false;
    for (int i = 0; i < 4; ++i) {
        const ColorRule& c = s.colors[i];
        Prepared& p = pr[i];
        p.en = c.enabled; p.r = c.r; p.g = c.g; p.b = c.b; p.tol = c.tol; p.mode = c.mode; p.minPix = c.minPixels;
        p.hT = (float)c.hTol; p.sT = (float)c.sTol; p.vT = (float)c.vTol;
        RgbToHsv(c.r, c.g, c.b, p.h, p.s, p.v);
        any = any || p.en;
    }
    if (!any) return -1;

    int cnt[4] = { 0, 0, 0, 0 };
    const int step = std::clamp(s.stride, 1, 16);
    const BYTE* px = static_cast<const BYTE*>(cap.bits);
    for (int y = 0; y < h; y += step) {
        for (int x = 0; x < w; x += step) {
            const BYTE* p = px + ((size_t)y * w + x) * 4;
            const int b = p[0], g = p[1], r = p[2];
            for (int c = 0; c < 4; ++c)
                if (pr[c].en && PixelMatches(pr[c], r, g, b))
                    if (++cnt[c] >= pr[c].minPix) return c;
        }
    }
    return -1;
}

static void BuildPrepared(const Settings& s, Prepared* pr, bool& any) {
    any = false;
    for (int i = 0; i < 4; ++i) {
        const ColorRule& c = s.colors[i];
        Prepared& p = pr[i];
        p.en = c.enabled; p.r = c.r; p.g = c.g; p.b = c.b; p.tol = c.tol; p.mode = c.mode; p.minPix = c.minPixels;
        p.hT = (float)c.hTol; p.sT = (float)c.sTol; p.vT = (float)c.vTol;
        RgbToHsv(c.r, c.g, c.b, p.h, p.s, p.v);
        any = any || p.en;
    }
}

// Copies the last captured frame into the shared preview buffer (matches optionally highlighted).
static void FillPreview(const Settings& s, const Capturer& cap) {
    if (!cap.bits || cap.w <= 0 || cap.h <= 0) return;
    Prepared pr[4]; bool any = false;
    BuildPrepared(s, pr, any);
    const size_t n = (size_t)cap.w * cap.h;
    std::vector<uint32_t> buf(n);
    const uint32_t* src = static_cast<const uint32_t*>(cap.bits);
    int cnt[4] = { 0, 0, 0, 0 };
    for (size_t i = 0; i < n; ++i) {
        const uint32_t px = src[i];
        uint32_t out = 0xFF000000u | (px & 0x00FFFFFFu);
        if (any) {
            const int b = px & 255, g = (px >> 8) & 255, r = (px >> 16) & 255;
            for (int c = 0; c < 4; ++c)
                if (pr[c].en && PixelMatches(pr[c], r, g, b)) {
                    ++cnt[c];
                    if (s.highlight) out = 0xFFFF00FFu;
                    break;
                }
        }
        buf[i] = out;
    }
    int hit = -1;
    for (int c = 0; c < 4; ++c) if (pr[c].en && cnt[c] >= pr[c].minPix) { hit = c; break; }
    g_previewHit.store(hit);
    std::lock_guard<std::mutex> lk(g_prevMutex);
    g_prevPixels.swap(buf);
    g_prevW = cap.w; g_prevH = cap.h;
    g_prevStamp.fetch_add(1);
}

static void SendKey(int vk, int holdMs) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = (WORD)vk;
    SendInput(1, &in, sizeof(INPUT));
    std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(holdMs, 1, 2000)));
    in.ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &in, sizeof(INPUT));
}

static bool ForegroundMatches(const char* filter) {
    if (!filter[0]) return true;
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    char title[256] = {};
    GetWindowTextA(fg, title, sizeof(title));
    std::string t(title), f(filter);
    std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    std::transform(f.begin(), f.end(), f.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return t.find(f) != std::string::npos;
}

static void Worker() {
    std::mt19937 rng(std::random_device{}());
    Capturer cap;
    bool wasRunning = false;
    unsigned long long sessionHits = 0;
    long long lastPrev = 0;
    while (!g_shutdown.load()) {
        if (!g_running.load()) {
            wasRunning = false;
            g_state.store(0);
            if (g_wantPreview.load()) {          // test mode: scan + preview, never sends keys
                Settings ps;
                { std::lock_guard<std::mutex> lock(g_settingsMutex); ps = g_settings; }
                ScanFrame(ps, cap);
                FillPreview(ps, cap);
                std::this_thread::sleep_for(std::chrono::milliseconds(66));
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
            continue;
        }
        if (!wasRunning) {
            wasRunning = true;
            sessionHits = 0;
            g_runStartMs.store(NowMs());
        }
        Settings s;
        { std::lock_guard<std::mutex> lock(g_settingsMutex); s = g_settings; }

        if (s.maxMinutes > 0 && NowMs() - g_runStartMs.load() >= (long long)s.maxMinutes * 60000LL) {
            g_running = false; continue;
        }
        const bool armed = (s.activation == 0) || (GetAsyncKeyState(s.holdVk) & 0x8000);
        if (!armed || !ForegroundMatches(s.windowFilter)) {
            g_state.store(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            continue;
        }
        g_state.store(2);

        const auto t0 = std::chrono::steady_clock::now();
        const int color = ScanFrame(s, cap);
        g_scanMicros.store((int)std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0).count());
        if (g_wantPreview.load() && NowMs() - lastPrev >= 66) { FillPreview(s, cap); lastPrev = NowMs(); }

        if (color >= 0) {
            g_lastColor.store(color);
            g_lastHitMs.store(NowMs());
            g_detections.fetch_add(1);
            g_colorHits[color].fetch_add(1);
            ++sessionHits;
            const int lo = std::min(s.preMin, s.preMax), hi = std::max(s.preMin, s.preMax);
            std::uniform_int_distribution<int> delay(std::max(0, lo), std::max(0, hi));
            std::this_thread::sleep_for(std::chrono::milliseconds(delay(rng)));
            if (g_running.load()) { SendKey(s.outVk, s.holdMs); if (s.beep) MessageBeep(MB_OK); }
            std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(s.cooldownMs, 0, 10000)));
            if (s.maxHits > 0 && sessionHits >= (unsigned long long)s.maxHits) g_running = false;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(s.intervalMs, 1, 1000)));
        }
        g_frames.fetch_add(1);
    }
}

// ============================================================================
//  D3D11 / Win32 plumbing
// ============================================================================
static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;
static IDXGISwapChain* g_swapChain = nullptr;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;
static HWND g_hwnd = nullptr;
static int g_minW = 960, g_minH = 660;

static void CreateRenderTarget() {
    ID3D11Texture2D* backBuffer = nullptr;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (backBuffer) { g_device->CreateRenderTargetView(backBuffer, nullptr, &g_mainRenderTargetView); backBuffer->Release(); }
}
static void CleanupRenderTarget() {
    if (g_mainRenderTargetView) { g_mainRenderTargetView->Release(); g_mainRenderTargetView = nullptr; }
}
static bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60; sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    UINT flags = 0;
    D3D_FEATURE_LEVEL level;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    if (D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2,
        D3D11_SDK_VERSION, &sd, &g_swapChain, &g_device, &level, &g_context) != S_OK) return false;
    CreateRenderTarget();
    return true;
}
static void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_swapChain) { g_swapChain->Release(); g_swapChain = nullptr; }
    if (g_context) { g_context->Release(); g_context = nullptr; }
    if (g_device) { g_device->Release(); g_device = nullptr; }
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
    case WM_GETMINMAXINFO: {
        MINMAXINFO* mmi = (MINMAXINFO*)lParam;
        mmi->ptMinTrackSize.x = g_minW; mmi->ptMinTrackSize.y = g_minH;
        return 0;
    }
    case WM_SIZE:
        if (g_device && wParam != SIZE_MINIMIZED) {
            CleanupRenderTarget();
            g_swapChain->ResizeBuffers(0, (UINT)LOWORD(lParam), (UINT)HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTarget();
        }
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hWnd, msg, wParam, lParam);
}

// ============================================================================
//  Now Playing module: SMTC polling (any media player) + click-through overlay
// ============================================================================
namespace wmc = winrt::Windows::Media::Control;
namespace wss = winrt::Windows::Storage::Streams;

struct MediaInfo {
    bool hasSession = false, playing = false;
    std::wstring title, artist, album, app;
    double posSec = 0, durSec = 0;       // position at the moment stampMs was taken
    long long stampMs = 0;
    std::vector<uint8_t> art;            // encoded image (png/jpg) - only filled when it changed
    unsigned artVer = 0;
};
static std::mutex g_mediaMutex;
static MediaInfo g_media;
static std::atomic<bool> g_npWanted{false};   // module enabled -> poll the media session
static std::atomic<bool> g_npLookup{true};    // allow the online album-art fallback
static std::atomic<bool> g_ovDemo{false};     // show a demo card (position preview)
static std::atomic<bool> g_ovDragPending{false};
static std::atomic<int> g_ovDragX{0}, g_ovDragY{0};
static std::string g_cacheDir;

static std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring FromUtf8(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::string UrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
        else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
    }
    return o;
}

static bool HttpGet(const std::wstring& url, std::vector<uint8_t>& out) {
    out.clear();
    wchar_t host[256] = {}, path[2048] = {}, extra[2048] = {};
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return false;
    HINTERNET ses = WinHttpOpen(L"PixelTrigger/2.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return false;
    WinHttpSetTimeouts(ses, 3000, 3000, 4000, 6000);
    bool ok = false;
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    if (con) {
        const std::wstring full = std::wstring(path) + extra;
        HINTERNET req = WinHttpOpenRequest(con, L"GET", full.c_str(), nullptr, WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES, uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
        if (req) {
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD status = 0, sz = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
                if (status == 200) {
                    ok = true;
                    for (;;) {
                        DWORD avail = 0;
                        if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
                        const size_t old = out.size();
                        if (old + avail > 6u * 1024u * 1024u) { ok = false; break; }
                        out.resize(old + avail);
                        DWORD rd = 0;
                        if (!WinHttpReadData(req, out.data() + old, avail, &rd)) { ok = false; break; }
                        out.resize(old + rd);
                    }
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return ok && !out.empty();
}

// Album-art fallback: iTunes Search API (no key), cached on disk.
static std::vector<uint8_t> LookupArt(const std::wstring& artist, const std::wstring& title) {
    std::vector<uint8_t> img;
    if (title.empty()) return img;
    const std::string key = ToUtf8(artist + L" " + title);
    const std::string cacheFile = g_cacheDir + "\\" + std::to_string(std::hash<std::string>{}(key)) + ".img";
    {
        std::ifstream f(cacheFile, std::ios::binary);
        if (f) {
            img.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
            if (!img.empty()) return img;
        }
    }
    std::vector<uint8_t> body;
    const std::wstring url = L"https://itunes.apple.com/search?media=music&entity=song&limit=1&term=" + FromUtf8(UrlEncode(key));
    if (!HttpGet(url, body)) return std::vector<uint8_t>();
    const std::string js(body.begin(), body.end());
    size_t p = js.find("\"artworkUrl100\":\"");
    if (p == std::string::npos) return std::vector<uint8_t>();
    p += 17;
    const size_t e = js.find('"', p);
    if (e == std::string::npos) return std::vector<uint8_t>();
    std::string art = js.substr(p, e - p);
    const size_t q = art.find("100x100");
    if (q != std::string::npos) art.replace(q, 7, "300x300");
    if (!HttpGet(FromUtf8(art), img)) return std::vector<uint8_t>();
    std::ofstream o(cacheFile, std::ios::binary);
    o.write(reinterpret_cast<const char*>(img.data()), (std::streamsize)img.size());
    return img;
}

static std::vector<uint8_t> ReadThumb(const wss::IRandomAccessStreamReference& ref) {
    std::vector<uint8_t> out;
    if (!ref) return out;
    auto stream = ref.OpenReadAsync().get();
    const uint64_t size = stream.Size();
    if (size == 0 || size > 8u * 1024u * 1024u) return out;
    wss::DataReader reader(stream.GetInputStreamAt(0));
    reader.LoadAsync((uint32_t)size).get();
    out.resize((size_t)size);
    reader.ReadBytes(winrt::array_view<uint8_t>(out));
    return out;
}

// Polls the OS media session (System Media Transport Controls) once per second.
static void MediaWorker() {
    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
    wmc::GlobalSystemMediaTransportControlsSessionManager mgr{ nullptr };
    std::wstring lastKey;
    std::vector<uint8_t> lastArt;
    unsigned artVer = 0;
    int thumbRetries = 0;
    while (!g_shutdown.load()) {
        if (!g_npWanted.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(250)); continue; }
        try {
            if (!mgr) mgr = wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
            auto sess = mgr.GetCurrentSession();
            MediaInfo mi;
            if (sess) {
                mi.hasSession = true;
                mi.app = sess.SourceAppUserModelId().c_str();
                auto pb = sess.GetPlaybackInfo();
                mi.playing = pb.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                auto tl = sess.GetTimelineProperties();
                const double start = std::chrono::duration<double>(tl.StartTime()).count();
                const double end = std::chrono::duration<double>(tl.EndTime()).count();
                double pos = std::chrono::duration<double>(tl.Position()).count();
                mi.durSec = std::max(0.0, end - start);
                if (mi.playing) {   // the reported position is as of LastUpdatedTime
                    const double el = std::chrono::duration<double>(winrt::clock::now() - tl.LastUpdatedTime()).count();
                    if (el > 0 && el < 3600) pos += el;
                }
                mi.posSec = mi.durSec > 0 ? std::clamp(pos, 0.0, mi.durSec) : std::max(0.0, pos);
                mi.stampMs = NowMs();
                auto props = sess.TryGetMediaPropertiesAsync().get();
                mi.title = props.Title().c_str();
                mi.artist = props.Artist().c_str();
                mi.album = props.AlbumTitle().c_str();
                const std::wstring key = mi.app + L"|" + mi.artist + L"|" + mi.title + L"|" + mi.album;
                if (key != lastKey) {
                    lastKey = key;
                    thumbRetries = 0;
                    lastArt = ReadThumb(props.Thumbnail());
                    ++artVer;
                    mi.art = lastArt; mi.artVer = artVer;
                    { std::lock_guard<std::mutex> lk(g_mediaMutex); g_media = mi; }   // show text right away
                    if (lastArt.empty() && g_npLookup.load() && !mi.title.empty()) {
                        std::vector<uint8_t> found = LookupArt(mi.artist, mi.title);
                        if (!found.empty()) { lastArt = std::move(found); ++artVer; }
                    }
                } else if (lastArt.empty() && thumbRetries < 5) {   // some players deliver the cover a moment later
                    ++thumbRetries;
                    std::vector<uint8_t> t = ReadThumb(props.Thumbnail());
                    if (!t.empty()) { lastArt = std::move(t); ++artVer; }
                }
                mi.art = lastArt; mi.artVer = artVer;
            }
            { std::lock_guard<std::mutex> lk(g_mediaMutex); g_media = std::move(mi); }
        } catch (...) {
            mgr = nullptr;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }
}

// Media keys are synthesised, so they control whatever the OS media session is playing.
static void SendMediaKey(WORD vk) {
    INPUT in[2] = {};
    in[0].type = INPUT_KEYBOARD; in[0].ki.wVk = vk; in[0].ki.dwFlags = KEYEVENTF_EXTENDEDKEY;
    in[1] = in[0]; in[1].ki.dwFlags = KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

// ---- overlay window (layered, per-pixel alpha, topmost, click-through) ----
static const float kCardW = 420.f, kCardH = 120.f, kPad = 20.f;   // logical units (kPad = shadow margin)

struct OverlayState {
    HWND hwnd = nullptr;
    HDC memDC = nullptr; HBITMAP dib = nullptr; HGDIOBJ oldBmp = nullptr; void* bits = nullptr;
    int pw = 0, ph = 0;
    Gdiplus::Bitmap* art = nullptr;
    unsigned artVer = 0xFFFFFFFFu;
    float tintR = 40, tintG = 40, tintB = 64;      // average color of the cover
    float vivR = 29, vivG = 185, vivB = 84;        // most vivid color of the cover
    float fade = 0.f, marq = 0.f;
    bool shown = false, interactive = false;
    long long lastDraw = 0, lastTop = 0;
    std::wstring lastTitle;
};
static OverlayState g_ov;

static LRESULT CALLBACK OvWndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_NCHITTEST: return g_ov.interactive ? HTCAPTION : HTTRANSPARENT;   // Alt held: draggable
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_EXITSIZEMOVE: {
        RECT r; GetWindowRect(h, &r);
        g_ovDragX = r.left; g_ovDragY = r.top; g_ovDragPending = true;
        return 0;
    }
    }
    return DefWindowProcW(h, msg, w, l);
}

static void OverlayCreate(HINSTANCE hi) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc); wc.lpfnWndProc = OvWndProc; wc.hInstance = hi;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.lpszClassName = L"PixelTriggerOverlay";
    RegisterClassExW(&wc);
    g_ov.hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"PixelTrigger Now Playing", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, hi, nullptr);
    g_ov.memDC = CreateCompatibleDC(nullptr);
}

static void OvReleaseDib() {
    if (g_ov.memDC && g_ov.oldBmp) SelectObject(g_ov.memDC, g_ov.oldBmp);
    if (g_ov.dib) DeleteObject(g_ov.dib);
    g_ov.dib = nullptr; g_ov.oldBmp = nullptr; g_ov.bits = nullptr; g_ov.pw = g_ov.ph = 0;
}
static bool OvEnsureDib(int pw, int ph) {
    if (g_ov.dib && g_ov.pw == pw && g_ov.ph == ph) return true;
    OvReleaseDib();
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = pw; bi.bmiHeader.biHeight = -ph;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    HDC sdc = GetDC(nullptr);
    g_ov.dib = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &g_ov.bits, nullptr, 0);
    ReleaseDC(nullptr, sdc);
    if (!g_ov.dib || !g_ov.bits) { OvReleaseDib(); return false; }
    g_ov.oldBmp = SelectObject(g_ov.memDC, g_ov.dib);
    g_ov.pw = pw; g_ov.ph = ph;
    return true;
}

static void OverlayDestroy() {
    if (g_ov.hwnd) DestroyWindow(g_ov.hwnd);
    g_ov.hwnd = nullptr;
    OvReleaseDib();
    if (g_ov.memDC) DeleteDC(g_ov.memDC);
    g_ov.memDC = nullptr;
    delete g_ov.art; g_ov.art = nullptr;
}

static Gdiplus::Color OvC(int a, int r, int g, int b) {
    return Gdiplus::Color((BYTE)std::clamp(a, 0, 255), (BYTE)std::clamp(r, 0, 255), (BYTE)std::clamp(g, 0, 255), (BYTE)std::clamp(b, 0, 255));
}

// Decodes the cover and derives a tint (average) and accent (most vivid) color from it.
static void OvSetArt(const std::vector<uint8_t>& bytes) {
    delete g_ov.art; g_ov.art = nullptr;
    g_ov.tintR = 40; g_ov.tintG = 40; g_ov.tintB = 64;
    g_ov.vivR = 29; g_ov.vivG = 185; g_ov.vivB = 84;
    if (bytes.empty()) return;
    IStream* st = SHCreateMemStream(bytes.data(), (UINT)bytes.size());
    if (!st) return;
    Gdiplus::Bitmap* srcBmp = Gdiplus::Bitmap::FromStream(st);
    if (srcBmp && srcBmp->GetLastStatus() == Gdiplus::Ok && srcBmp->GetWidth() > 0 && srcBmp->GetHeight() > 0) {
        const int w = (int)srcBmp->GetWidth(), h = (int)srcBmp->GetHeight(), side = std::min(w, h);
        Gdiplus::Bitmap* copy = new Gdiplus::Bitmap(256, 256, PixelFormat32bppPARGB);
        {
            Gdiplus::Graphics gc(copy);
            gc.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            gc.DrawImage(srcBmp, Gdiplus::Rect(0, 0, 256, 256), (w - side) / 2, (h - side) / 2, side, side, Gdiplus::UnitPixel);
        }
        Gdiplus::Bitmap smallBmp(8, 8, PixelFormat32bppARGB);
        {
            Gdiplus::Graphics gs(&smallBmp);
            gs.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
            gs.DrawImage(copy, Gdiplus::Rect(0, 0, 8, 8), 0, 0, 256, 256, Gdiplus::UnitPixel);
        }
        float sr = 0, sg = 0, sb = 0, best = -1.f, vr = 0, vg = 0, vb = 0;
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                Gdiplus::Color c; smallBmp.GetPixel(x, y, &c);
                const float r = c.GetR(), g = c.GetG(), b = c.GetB();
                sr += r; sg += g; sb += b;
                const float mx = std::max({ r, g, b }), mn = std::min({ r, g, b });
                const float score = (mx > 0 ? (mx - mn) / mx : 0.f) * (0.35f + 0.65f * mx / 255.f);
                if (score > best) { best = score; vr = r; vg = g; vb = b; }
            }
        g_ov.tintR = sr / 64.f; g_ov.tintG = sg / 64.f; g_ov.tintB = sb / 64.f;
        if (best < 0.12f) { vr = g_ov.tintR; vg = g_ov.tintG; vb = g_ov.tintB; }   // grey cover
        const float mx = std::max({ vr, vg, vb });
        const float boost = mx > 1.f && mx < 190.f ? 190.f / mx : 1.f;            // keep the accent readable
        g_ov.vivR = std::min(255.f, vr * boost); g_ov.vivG = std::min(255.f, vg * boost); g_ov.vivB = std::min(255.f, vb * boost);
        g_ov.art = copy;
    }
    delete srcBmp;
    st->Release();
}

static void OvRoundRect(Gdiplus::GraphicsPath& p, float x, float y, float w, float h, float r) {
    const float d = std::min(r * 2.f, std::min(w, h));
    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
}

static Gdiplus::FontFamily* OvFamily() {
    static Gdiplus::FontFamily* f = nullptr;
    if (!f) {
        f = new Gdiplus::FontFamily(L"Sora");                 // used when installed
        if (!f->IsAvailable()) { delete f; f = new Gdiplus::FontFamily(L"Segoe UI"); }
    }
    return f;
}

static std::wstring OvTime(double sec) {
    const int s = (int)std::max(0.0, sec);
    wchar_t b[32];
    std::swprintf(b, 32, L"%d:%02d", s / 60, s % 60);
    return b;
}

static void OvRender(Gdiplus::Graphics& g, const Settings& s, const MediaInfo& m, double pos, float t,
                     bool useArt, Gdiplus::Color accent) {
    using namespace Gdiplus;
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(PixelOffsetModeHalf);
    g.Clear(Color(0, 0, 0, 0));

    const float cx = kPad, cy = kPad, cw = kCardW, ch = kCardH, R = 22.f;
    if (s.npShadow) {
        for (int i = 10; i >= 1; --i) {
            const float e = i * 1.8f;
            GraphicsPath sp; OvRoundRect(sp, cx - e, cy - e + 6.f, cw + 2 * e, ch + 2 * e, R + e);
            SolidBrush sb(Color(8, 0, 0, 0)); g.FillPath(&sb, &sp);
        }
    }
    // card background (tinted by the cover)
    GraphicsPath card; OvRoundRect(card, cx, cy, cw, ch, R);
    const bool tint = s.npTint && useArt && g_ov.art;
    const Color c1 = tint ? OvC(244, (int)(14 + g_ov.tintR * 0.42f), (int)(14 + g_ov.tintG * 0.42f), (int)(16 + g_ov.tintB * 0.42f)) : OvC(244, 22, 22, 28);
    const Color c2 = tint ? OvC(244, (int)(10 + g_ov.tintR * 0.16f), (int)(10 + g_ov.tintG * 0.16f), (int)(12 + g_ov.tintB * 0.16f)) : OvC(244, 14, 14, 18);
    { LinearGradientBrush bg(PointF(cx, cy), PointF(cx + cw, cy + ch), c1, c2); g.FillPath(&bg, &card); }
    { Pen bd(Color(36, 255, 255, 255), 1.f); g.DrawPath(&bd, &card); }

    // cover
    const float ax = cx + 16.f, ay = cy + 20.f, as = 80.f;
    GraphicsPath ap; OvRoundRect(ap, ax, ay, as, as, 14.f);
    FontFamily* ff = OvFamily();
    if (useArt && g_ov.art) {
        g.SetClip(&ap);
        g.DrawImage(g_ov.art, RectF(ax, ay, as, as));
        g.ResetClip();
        Pen ab(Color(30, 255, 255, 255), 1.f); g.DrawPath(&ab, &ap);
    } else {
        LinearGradientBrush ph(RectF(ax, ay, as, as), Color(255, 62, 62, 84), Color(255, 30, 30, 46), 45.f);
        g.FillPath(&ph, &ap);
        Font fn(ff, 38.f, FontStyleBold, UnitPixel);
        StringFormat cf; cf.SetAlignment(StringAlignmentCenter); cf.SetLineAlignment(StringAlignmentCenter);
        SolidBrush nb(Color(120, 255, 255, 255));
        g.DrawString(L"♪", -1, &fn, RectF(ax, ay, as, as), &cf, &nb);
    }

    const float tx = ax + as + 16.f, tw = cx + cw - 18.f - tx;
    const Color txt = OvC(255, s.npTextR, s.npTextG, s.npTextB);
    SolidBrush tb(txt), mb(OvC(170, s.npTextR, s.npTextG, s.npTextB)), ab(accent);
    Font fTitle(ff, 17.f, FontStyleBold, UnitPixel), fSub(ff, 13.f, FontStyleRegular, UnitPixel);
    Font fTiny(ff, 10.f, FontStyleBold, UnitPixel), fTime(ff, 11.f, FontStyleRegular, UnitPixel);

    // title (marquee when too wide)
    {
        StringFormat sf(StringFormat::GenericTypographic());
        sf.SetFormatFlags(sf.GetFormatFlags() | StringFormatFlagsNoWrap);
        const std::wstring title = m.title.empty() ? std::wstring(L"Unknown title") : m.title;
        RectF meas; g.MeasureString(title.c_str(), -1, &fTitle, PointF(0, 0), &sf, &meas);
        const float ty = cy + 14.f;
        if (meas.Width <= tw) {
            g.DrawString(title.c_str(), -1, &fTitle, PointF(tx, ty), &sf, &tb);
        } else {
            const float gap = 44.f, period = meas.Width + gap;
            const float off = std::fmod(std::max(0.f, g_ov.marq - 1.5f) * 45.f, period);
            g.SetClip(RectF(tx, ty - 2.f, tw, 26.f));
            g.DrawString(title.c_str(), -1, &fTitle, PointF(tx - off, ty), &sf, &tb);
            g.DrawString(title.c_str(), -1, &fTitle, PointF(tx - off + period, ty), &sf, &tb);
            g.ResetClip();
        }
    }
    // artist
    {
        StringFormat sf(StringFormat::GenericTypographic());
        sf.SetFormatFlags(StringFormatFlagsNoWrap);
        sf.SetTrimming(StringTrimmingEllipsisCharacter);
        const std::wstring& sub = !m.artist.empty() ? m.artist : m.album;
        g.DrawString(sub.c_str(), -1, &fSub, RectF(tx, cy + 38.f, tw, 18.f), &sf, &mb);
    }
    // equalizer + state label
    {
        float lx = tx;
        if (s.npShowEq) {
            for (int i = 0; i < 4; ++i) {
                const float h = m.playing ? 3.f + 9.f * (0.5f + 0.5f * std::sin(t * (6.f + i * 1.9f) + i * 1.3f)) : 3.f;
                GraphicsPath bp; OvRoundRect(bp, tx + i * 5.f, cy + 72.f - h, 3.f, h, 1.5f);
                g.FillPath(&ab, &bp);
            }
            lx = tx + 24.f;
        }
        StringFormat sf(StringFormat::GenericTypographic());
        g.DrawString(m.playing ? L"NOW PLAYING" : L"PAUSED", -1, &fTiny, PointF(lx, cy + 62.f), &sf, &ab);
    }
    // progress bar + times
    {
        const float by = cy + 84.f, bh = 5.f;
        GraphicsPath tr; OvRoundRect(tr, tx, by, tw, bh, 2.5f);
        SolidBrush trk(Color(48, 255, 255, 255)); g.FillPath(&trk, &tr);
        const float frac = m.durSec > 0 ? (float)std::clamp(pos / m.durSec, 0.0, 1.0) : 0.f;
        if (frac > 0.f) {
            GraphicsPath fp; OvRoundRect(fp, tx, by, std::max(bh, tw * frac), bh, 2.5f);
            g.FillPath(&ab, &fp);
        }
        if (m.durSec > 0) { SolidBrush kb(Color(255, 255, 255, 255)); g.FillEllipse(&kb, tx + tw * frac - 4.5f, by + 2.5f - 4.5f, 9.f, 9.f); }
        StringFormat sl(StringFormat::GenericTypographic());
        g.DrawString(OvTime(pos).c_str(), -1, &fTime, PointF(tx, cy + 93.f), &sl, &mb);
        if (m.durSec > 0) {
            StringFormat sr(StringFormat::GenericTypographic()); sr.SetAlignment(StringAlignmentFar);
            g.DrawString(OvTime(m.durSec).c_str(), -1, &fTime, RectF(tx, cy + 93.f, tw, 14.f), &sr, &mb);
        }
    }
}

// Called once per UI frame. Cheap when hidden; draws at ~30 fps while visible.
static void OverlayTick(const Settings& s, float dt, float dpi, const ImVec4& appAccent) {
    if (!g_ov.hwnd) return;
    const bool demo = g_ovDemo.load();
    MediaInfo m;
    {
        std::lock_guard<std::mutex> lk(g_mediaMutex);
        m.hasSession = g_media.hasSession; m.playing = g_media.playing;
        m.title = g_media.title; m.artist = g_media.artist; m.album = g_media.album;
        m.posSec = g_media.posSec; m.durSec = g_media.durSec; m.stampMs = g_media.stampMs;
        m.artVer = g_media.artVer;
        if (g_media.artVer != g_ov.artVer) m.art = g_media.art;
    }
    if (m.artVer != g_ov.artVer) { OvSetArt(m.art); g_ov.artVer = m.artVer; }
    const long long now = NowMs();
    if (demo) {
        m.hasSession = true; m.playing = true;
        m.title = L"Hardstyle Anthem (Demo Card)"; m.artist = L"PixelTrigger";
        m.durSec = 214; m.posSec = std::fmod(now / 1000.0, 214.0); m.stampMs = now;
    }
    const bool want = demo || (s.npEnabled && m.hasSession && (m.playing || s.npShowPaused));
    g_ov.fade = std::clamp(g_ov.fade + (want ? dt : -dt) * 5.f, 0.f, 1.f);
    if (g_ov.fade <= 0.001f) {
        if (g_ov.shown) { ShowWindow(g_ov.hwnd, SW_HIDE); g_ov.shown = false; g_ov.interactive = false; }
        return;
    }
    const bool animating = m.playing || g_ov.fade < 1.f;
    if (g_ov.shown && now - g_ov.lastDraw < (animating ? 33 : 200)) return;
    g_ov.lastDraw = now;
    if (m.title != g_ov.lastTitle) { g_ov.lastTitle = m.title; g_ov.marq = 0.f; }
    g_ov.marq += animating ? 0.033f : 0.2f;

    double pos = m.posSec;
    if (m.playing) pos += (now - m.stampMs) / 1000.0;
    if (m.durSec > 0) pos = std::min(pos, m.durSec);

    const float sc = dpi * s.npScale / 100.f;
    const int pw = (int)std::ceil((kCardW + 2 * kPad) * sc), ph = (int)std::ceil((kCardH + 2 * kPad) * sc);
    if (!OvEnsureDib(pw, ph)) return;

    Gdiplus::Color accent = s.npAccentMode == 0 ? OvC(255, 29, 185, 84)
        : s.npAccentMode == 1 ? OvC(255, (int)g_ov.vivR, (int)g_ov.vivG, (int)g_ov.vivB)
        : OvC(255, (int)(appAccent.x * 255.f), (int)(appAccent.y * 255.f), (int)(appAccent.z * 255.f));
    if (demo) accent = s.npAccentMode == 2 ? accent : OvC(255, 29, 185, 84);
    {
        Gdiplus::Bitmap bmp(pw, ph, pw * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(g_ov.bits));
        Gdiplus::Graphics g(&bmp);
        g.ScaleTransform(sc, sc);
        OvRender(g, s, m, pos, (float)(now % 100000) / 1000.f, !demo, accent);
    }

    // position on the primary monitor
    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    GetMonitorInfo(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
    const RECT mr = mi.rcMonitor;
    const int cardW = (int)(kCardW * sc), cardH = (int)(kCardH * sc), pad = (int)(kPad * sc);
    const int mx = (int)(s.npMarginX * dpi), my = (int)(s.npMarginY * dpi);
    int x, y, row = 0;
    if (s.npAnchor == 9) { x = s.npCustomX; y = s.npCustomY; }
    else {
        const int col = s.npAnchor % 3; row = s.npAnchor / 3;
        const int cardX = col == 0 ? mr.left + mx : col == 1 ? (mr.left + mr.right - cardW) / 2 : mr.right - mx - cardW;
        const int cardY = row == 0 ? mr.top + my : row == 1 ? (mr.top + mr.bottom - cardH) / 2 : mr.bottom - my - cardH;
        x = cardX - pad; y = cardY - pad;
    }
    x = std::clamp(x, (int)mr.left - pad, std::max((int)mr.left - pad, (int)mr.right - pw + pad));
    y = std::clamp(y, (int)mr.top - pad, std::max((int)mr.top - pad, (int)mr.bottom - ph + pad));
    const float ease = g_ov.fade * g_ov.fade * (3.f - 2.f * g_ov.fade);
    y += (int)((1.f - ease) * 14.f * sc * (row == 0 ? -1.f : 1.f));

    // Alt + cursor over the card: become draggable, otherwise stay fully click-through
    {
        const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
        POINT cp; GetCursorPos(&cp);
        RECT wr; GetWindowRect(g_ov.hwnd, &wr);
        const bool wantInt = g_ov.shown && alt && PtInRect(&wr, cp);
        if (wantInt != g_ov.interactive) {
            g_ov.interactive = wantInt;
            LONG_PTR ex = GetWindowLongPtr(g_ov.hwnd, GWL_EXSTYLE);
            if (wantInt) ex &= ~(LONG_PTR)WS_EX_TRANSPARENT; else ex |= WS_EX_TRANSPARENT;
            SetWindowLongPtr(g_ov.hwnd, GWL_EXSTYLE, ex);
            SetWindowPos(g_ov.hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    }

    POINT dst{ x, y }, srcPt{ 0, 0 };
    SIZE sz{ pw, ph };
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER; bf.AlphaFormat = AC_SRC_ALPHA;
    bf.SourceConstantAlpha = (BYTE)std::clamp((int)(255.f * s.npOpacity / 100.f * ease), 0, 255);
    if (!g_ov.shown) { ShowWindow(g_ov.hwnd, SW_SHOWNOACTIVATE); g_ov.shown = true; }
    UpdateLayeredWindow(g_ov.hwnd, nullptr, &dst, &sz, g_ov.memDC, &srcPt, 0, &bf, ULW_ALPHA);
    if (now - g_ov.lastTop > 1500) {      // games sometimes steal the topmost slot: reassert it
        g_ov.lastTop = now;
        SetWindowPos(g_ov.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

// ============================================================================
//  UI helpers / theme
// ============================================================================
static float g_U = 1.0f;                           // layout unit (dpi * user scale)
static ImVec4 g_accent(1.00f, 0.37f, 0.66f, 1.0f);
static ImFont *g_fontBody = nullptr, *g_fontBold = nullptr, *g_fontSmall = nullptr,
              *g_fontTitle = nullptr, *g_fontMid = nullptr;

static const ImVec4 kAccents[5] = {
    ImVec4(1.00f, 0.37f, 0.66f, 1.f), ImVec4(0.64f, 0.47f, 1.00f, 1.f), ImVec4(0.30f, 0.80f, 1.00f, 1.f),
    ImVec4(0.35f, 0.90f, 0.58f, 1.f), ImVec4(1.00f, 0.67f, 0.26f, 1.f) };
static const char* kAccentNames[5] = { "Pink", "Violet", "Cyan", "Mint", "Amber" };
static const ImVec4 kMuted(0.55f, 0.50f, 0.62f, 1.f);

static ImU32 U32(ImVec4 c, float a = -1.f) { if (a >= 0.f) c.w = a; return ImGui::GetColorU32(c); }
static ImVec4 Lighten(ImVec4 c, float d) { return ImVec4(std::min(1.f, c.x + d), std::min(1.f, c.y + d), std::min(1.f, c.z + d), c.w); }

static void ApplyTheme() {
    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    const float U = g_U;
    st.WindowPadding = ImVec2(18 * U, 16 * U);
    st.FramePadding = ImVec2(12 * U, 9 * U);
    st.ItemSpacing = ImVec2(12 * U, 12 * U);
    st.ItemInnerSpacing = ImVec2(8 * U, 6 * U);
    st.CellPadding = ImVec2(5 * U, 5 * U);
    st.ScrollbarSize = 9 * U;
    st.GrabMinSize = 14 * U;
    st.WindowRounding = 0; st.ChildRounding = 14 * U; st.FrameRounding = 9 * U;
    st.PopupRounding = 10 * U; st.GrabRounding = 9 * U; st.ScrollbarRounding = 9 * U;
    st.WindowBorderSize = 0; st.ChildBorderSize = 1; st.FrameBorderSize = 1; st.PopupBorderSize = 1;

    ImVec4* c = st.Colors;
    const ImVec4 border(0.30f, 0.20f, 0.36f, 0.55f);
    c[ImGuiCol_Text] = ImVec4(0.95f, 0.93f, 0.98f, 1.f);
    c[ImGuiCol_TextDisabled] = kMuted;
    c[ImGuiCol_WindowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ChildBg] = ImVec4(0.075f, 0.060f, 0.100f, 0.92f);
    c[ImGuiCol_PopupBg] = ImVec4(0.090f, 0.072f, 0.120f, 0.98f);
    c[ImGuiCol_Border] = border;
    c[ImGuiCol_FrameBg] = ImVec4(0.035f, 0.028f, 0.050f, 1.f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.100f, 0.080f, 0.140f, 1.f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.130f, 0.100f, 0.180f, 1.f);
    c[ImGuiCol_Button] = ImVec4(0.105f, 0.085f, 0.145f, 1.f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.160f, 0.130f, 0.215f, 1.f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.200f, 0.160f, 0.265f, 1.f);
    c[ImGuiCol_Header] = ImVec4(g_accent.x, g_accent.y, g_accent.z, 0.22f);
    c[ImGuiCol_HeaderHovered] = ImVec4(g_accent.x, g_accent.y, g_accent.z, 0.34f);
    c[ImGuiCol_HeaderActive] = ImVec4(g_accent.x, g_accent.y, g_accent.z, 0.46f);
    c[ImGuiCol_SliderGrab] = g_accent;
    c[ImGuiCol_SliderGrabActive] = Lighten(g_accent, 0.12f);
    c[ImGuiCol_CheckMark] = g_accent;
    c[ImGuiCol_Separator] = border;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.22f, 0.16f, 0.28f, 1.f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.30f, 0.22f, 0.38f, 1.f);
    c[ImGuiCol_ScrollbarGrabActive] = g_accent;
    c[ImGuiCol_TextSelectedBg] = ImVec4(g_accent.x, g_accent.y, g_accent.z, 0.35f);
    c[ImGuiCol_NavHighlight] = ImVec4(0, 0, 0, 0);
}

static void Label(const char* text) {
    ImGui::PushFont(g_fontSmall);
    ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

static void Tip(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", text);
}

static void Heading(const char* title, const char* sub) {
    ImGui::PushFont(g_fontTitle);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    Label(sub);
    ImGui::Dummy(ImVec2(0, 4 * g_U));
}

static bool BeginCard(const char* id, const char* title, float w, const char* right = nullptr) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18 * g_U, 16 * g_U));
    const bool open = ImGui::BeginChild(id, ImVec2(w, 0),
        ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY,
        ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleVar();
    if (open && title) {
        const float x0 = ImGui::GetCursorPosX();
        const float avail = ImGui::GetContentRegionAvail().x;
        Label(title);
        if (right) {
            ImGui::PushFont(g_fontSmall);
            const float tw = ImGui::CalcTextSize(right).x;
            ImGui::SameLine(x0 + avail - tw);
            ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
            ImGui::TextUnformatted(right);
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
        ImGui::Dummy(ImVec2(0, 2 * g_U));
    }
    return open;
}
static void EndCard() { ImGui::EndChild(); }

static bool PrimaryButton(const char* label, ImVec2 size) {
    {   // soft glow behind the button
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = size.x > 0 ? size.x : ImGui::GetContentRegionAvail().x;
        const float h = size.y > 0 ? size.y : ImGui::GetFrameHeight();
        ImDrawList* gl = ImGui::GetWindowDrawList();
        for (int k = 1; k <= 5; ++k) {
            const float e = k * 2.2f * g_U;
            gl->AddRectFilled(p - ImVec2(e, e), p + ImVec2(w, h) + ImVec2(e, e), U32(g_accent, 0.045f), (9 + k * 2) * g_U);
        }
    }
    ImGui::PushStyleColor(ImGuiCol_Button, g_accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Lighten(g_accent, 0.08f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Lighten(g_accent, -0.08f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.04f, 0.10f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushFont(g_fontBold);
    const bool r = ImGui::Button(label, size);
    ImGui::PopFont();
    ImGui::PopStyleColor(5);
    return r;
}

static bool GhostButton(const char* label, ImVec2 size = ImVec2(0, 0)) {
    ImGui::PushFont(g_fontBold);
    const bool r = ImGui::Button(label, size);
    ImGui::PopFont();
    return r;
}

static bool TabButton(const char* label, bool selected, float* outX, float* outW, float* outBottom) {
    ImGui::PushFont(g_fontBold);
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const ImVec2 size(ts.x + 30 * g_U, 36 * g_U);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(label, size);
    const bool hov = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 bg = selected ? U32(g_accent, 0.16f) : (hov ? IM_COL32(255, 255, 255, 18) : IM_COL32(255, 255, 255, 8));
    const ImU32 bd = selected ? U32(g_accent, 0.85f) : IM_COL32(255, 255, 255, 26);
    dl->AddRectFilled(p, p + size, bg, 11 * g_U);
    dl->AddRect(p, p + size, bd, 11 * g_U, 0, 1.2f);
    dl->AddText(p + ImVec2((size.x - ts.x) * 0.5f, (size.y - ts.y) * 0.5f),
        selected ? U32(g_accent) : IM_COL32(190, 182, 205, 255), label);
    *outX = p.x; *outW = size.x; *outBottom = p.y + size.y;
    ImGui::PopFont();
    return clicked;
}

static bool Toggle(const char* id, bool* v) {
    const float h = 24 * g_U, w = 44 * g_U;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(w, h));
    bool changed = false;
    if (ImGui::IsItemClicked()) { *v = !*v; changed = true; }
    float& a = *ImGui::GetStateStorage()->GetFloatRef(ImGui::GetItemID(), *v ? 1.f : 0.f);
    a += ((*v ? 1.f : 0.f) - a) * std::min(1.f, ImGui::GetIO().DeltaTime * 16.f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec4 off(0.16f, 0.13f, 0.21f, 1.f);
    const ImVec4 mix(off.x + (g_accent.x - off.x) * a, off.y + (g_accent.y - off.y) * a,
                     off.z + (g_accent.z - off.z) * a, 1.f);
    dl->AddRectFilled(p, p + ImVec2(w, h), U32(mix), h * 0.5f);
    dl->AddCircleFilled(ImVec2(p.x + h * 0.5f + (w - h) * a, p.y + h * 0.5f), h * 0.38f,
        a > 0.5f ? IM_COL32(20, 10, 25, 255) : IM_COL32(200, 194, 215, 255));
    return changed;
}

static void SliderFill(int v, int mn, int mx, ImVec4 col) {
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    const float frac = mx > mn ? std::clamp((float)(v - mn) / (float)(mx - mn), 0.f, 1.f) : 0.f;
    const float pad = 10 * g_U, y1 = b.y - 5 * g_U, y0 = y1 - 3 * g_U;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(a.x + pad, y0), ImVec2(b.x - pad, y1), IM_COL32(255, 255, 255, 18), 2.f);
    if (frac > 0.f)
        dl->AddRectFilled(ImVec2(a.x + pad, y0), ImVec2(a.x + pad + (b.x - a.x - 2 * pad) * frac, y1), U32(col, 0.9f), 2.f);
}

static bool SliderRow(const char* label, int* v, int mn, int mx, const char* fmt, const char* tip = nullptr) {
    Label(label);
    ImGui::SetNextItemWidth(-FLT_MIN);
    const std::string id = std::string("##") + label;
    const bool c = ImGui::SliderInt(id.c_str(), v, mn, mx, fmt, ImGuiSliderFlags_AlwaysClamp);
    SliderFill(*v, mn, mx, g_accent);
    if (tip) Tip(tip);
    return c;
}

// ----- key binding ---------------------------------------------------------
static ImGuiID g_bindActive = 0;
static bool g_bindReady = false;

static std::string VkName(int vk) {
    if (vk <= 0) return "NOT SET";
    switch (vk) {
    case VK_LBUTTON: return "MOUSE 1";
    case VK_RBUTTON: return "MOUSE 2";
    case VK_MBUTTON: return "MOUSE 3";
    case VK_XBUTTON1: return "MOUSE 4";
    case VK_XBUTTON2: return "MOUSE 5";
    case VK_SPACE: return "SPACE";
    case VK_RETURN: return "ENTER";
    case VK_TAB: return "TAB";
    case VK_BACK: return "BACKSPACE";
    }
    const bool ext = vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN || vk == VK_INSERT ||
                     vk == VK_DELETE || vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
                     vk == VK_RCONTROL || vk == VK_RMENU || vk == VK_DIVIDE || vk == VK_NUMLOCK;
    const UINT sc = MapVirtualKeyA((UINT)vk, MAPVK_VK_TO_VSC);
    char buf[64] = {};
    if (sc && GetKeyNameTextA((LONG)((sc << 16) | (ext ? (1 << 24) : 0)), buf, sizeof(buf)) > 0) {
        for (char* p = buf; *p; ++p) *p = (char)std::toupper((unsigned char)*p);
        return buf;
    }
    std::snprintf(buf, sizeof(buf), "KEY 0x%02X", vk);
    return buf;
}

static bool KeyBind(const char* id, int* vk, bool allowMouse) {
    const ImGuiID gid = ImGui::GetID(id);
    const bool binding = (g_bindActive == gid);
    const std::string text = (binding ? std::string("PRESS A KEY...  (Esc = cancel)") : VkName(*vk)) + "###kb";
    bool changed = false;
    ImGui::PushID(id);
    if (binding) {
        ImGui::PushStyleColor(ImGuiCol_Border, g_accent);
        ImGui::PushStyleColor(ImGuiCol_Text, g_accent);
    }
    const bool clicked = GhostButton(text.c_str(), ImVec2(-FLT_MIN, 0));
    if (binding) ImGui::PopStyleColor(2);
    else if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) { *vk = 0; changed = true; }
    ImGui::PopID();
    if (clicked && !binding) { g_bindActive = gid; g_bindReady = false; }
    else if (binding) {
        if (!g_bindReady) {
            bool any = false;
            for (int k = 2; k < 255; ++k) if (k != VK_LBUTTON && (GetAsyncKeyState(k) & 0x8000)) { any = true; break; }
            g_bindReady = !any;
        } else if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
            g_bindActive = 0;
        } else {
            for (int k = 2; k < 255; ++k) {
                if (k == 3 || k == 0x10 || k == 0x11 || k == 0x12 || k == 0xE7) continue;
                if (k < 8 && !allowMouse) continue;
                if (GetAsyncKeyState(k) & 0x8000) { *vk = k; changed = true; g_bindActive = 0; break; }
            }
        }
    }
    return changed;
}

// ----- eyedropper ----------------------------------------------------------
static int g_pickIdx = -1;
static int g_pickPhase = 0;
static void UpdateEyedropper(Settings& s) {
    if (g_pickIdx < 0) return;
    if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) { g_pickIdx = -1; return; }
    const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    if (g_pickPhase == 0) { if (!down) g_pickPhase = 1; return; }
    if (down) {
        POINT pt; GetCursorPos(&pt);
        HDC dc = GetDC(nullptr);
        const COLORREF col = GetPixel(dc, pt.x, pt.y);
        ReleaseDC(nullptr, dc);
        if (col != CLR_INVALID) {
            s.colors[g_pickIdx].r = GetRValue(col);
            s.colors[g_pickIdx].g = GetGValue(col);
            s.colors[g_pickIdx].b = GetBValue(col);
        }
        g_pickIdx = -1;
    }
}

// ----- toast / profiles ----------------------------------------------------
static std::string g_toast;
static long long g_toastUntil = 0;
static void Toast(const std::string& msg) { g_toast = msg; g_toastUntil = NowMs() + 2400; }

static std::string g_profileDir;
static std::vector<std::string> g_profiles;
static bool g_profilesDirty = true;
static char g_profileName[48] = "default";

static void RefreshProfiles() {
    g_profiles.clear();
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((g_profileDir + "\\*.ptp").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::string n = fd.cFileName;
            n = n.substr(0, n.size() - 4);
            if (!n.empty() && n[0] != '_') g_profiles.push_back(n);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    std::sort(g_profiles.begin(), g_profiles.end());
    g_profilesDirty = false;
}
static std::string ProfilePath(const std::string& name) { return g_profileDir + "\\" + name + ".ptp"; }
static std::string SafeName(const char* in) {
    std::string out;
    for (const char* p = in; *p; ++p)
        if (std::isalnum((unsigned char)*p) || *p == '_' || *p == '-' || *p == ' ') out += *p;
    while (!out.empty() && out.back() == ' ') out.pop_back();
    while (!out.empty() && (out[0] == ' ' || out[0] == '_')) out.erase(out.begin());
    return out;
}

// ----- stats ---------------------------------------------------------------
static float g_hist[60] = {};
static float g_scansPerSec = 0.f;
static void UpdateStats() {
    static long long lastTick = NowMs();
    static unsigned long long lastHits = 0, lastFrames = 0;
    const long long now = NowMs();
    if (now - lastTick >= 1000) {
        const unsigned long long h = g_detections.load(), f = g_frames.load();
        std::memmove(g_hist, g_hist + 1, sizeof(float) * 59);
        g_hist[59] = (float)(h - lastHits);
        g_scansPerSec = (float)(f - lastFrames) * 1000.f / (float)(now - lastTick);
        lastHits = h; lastFrames = f; lastTick = now;
    }
}

static std::string FormatDuration(long long ms) {
    const long long s = ms / 1000;
    char b[32];
    std::snprintf(b, sizeof(b), "%02lld:%02lld:%02lld", s / 3600, (s / 60) % 60, s % 60);
    return b;
}

// ============================================================================
//  Pages
// ============================================================================
static void StatCard(const char* id, const char* label, const std::string& value, const char* caption, float w) {
    if (BeginCard(id, label, w)) {
        ImGui::PushFont(g_fontMid);
        ImGui::TextUnformatted(value.c_str());
        ImGui::PopFont();
        Label(caption);
    }
    EndCard();
}

static void DrawCapturePreview(const Settings& s, float height) {
    const float W = ImGui::GetContentRegionAvail().x;
    const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    const float aspect = (float)sh / (float)sw;
    float pw = W, ph = pw * aspect;
    if (ph > height) { ph = height; pw = ph / aspect; }
    const ImVec2 p0 = ImGui::GetCursorScreenPos() + ImVec2((W - pw) * 0.5f, 0);
    const ImVec2 p1 = p0 + ImVec2(pw, ph);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, IM_COL32(8, 6, 14, 255), 8 * g_U);
    dl->AddRect(p0, p1, IM_COL32(255, 255, 255, 40), 8 * g_U, 0, 1.2f);
    for (int i = 1; i < 4; ++i) {
        dl->AddLine(ImVec2(p0.x + pw * i / 4, p0.y), ImVec2(p0.x + pw * i / 4, p1.y), IM_COL32(255, 255, 255, 10));
        dl->AddLine(ImVec2(p0.x, p0.y + ph * i / 4), ImVec2(p1.x, p0.y + ph * i / 4), IM_COL32(255, 255, 255, 10));
    }
    const int w = std::clamp(s.regionW, 4, sw), h = std::clamp(s.regionH, 4, sh);
    const int left = std::clamp((sw - w) / 2 + s.offX, 0, sw - w);
    const int top = std::clamp((sh - h) / 2 + s.offY, 0, sh - h);
    ImVec2 r0(p0.x + pw * left / sw, p0.y + ph * top / sh);
    ImVec2 r1(p0.x + pw * (left + w) / sw, p0.y + ph * (top + h) / sh);
    if (r1.x - r0.x < 4) { r0.x -= 2; r1.x += 2; }
    if (r1.y - r0.y < 4) { r0.y -= 2; r1.y += 2; }
    dl->AddRectFilled(r0, r1, U32(g_accent, 0.25f), 2.f);
    dl->AddRect(r0, r1, U32(g_accent), 2.f, 0, 1.6f);
    const ImVec2 c(p0.x + pw * 0.5f, p0.y + ph * 0.5f);
    dl->AddLine(ImVec2(c.x - 5, c.y), ImVec2(c.x + 5, c.y), IM_COL32(255, 255, 255, 90));
    dl->AddLine(ImVec2(c.x, c.y - 5), ImVec2(c.x, c.y + 5), IM_COL32(255, 255, 255, 90));
    ImGui::Dummy(ImVec2(W, ph));
    char info[128];
    std::snprintf(info, sizeof(info), "%dx%d px  |  %.2f%% of %dx%d", w, h, 100.0 * w * h / ((double)sw * sh), sw, sh);
    Label(info);
}

static ID3D11Texture2D* g_prevTex = nullptr;
static ID3D11ShaderResourceView* g_prevSrv = nullptr;
static int g_prevTexW = 0, g_prevTexH = 0;
static long long g_prevSeen = 0;

static void ReleasePreviewTexture() {
    if (g_prevSrv) { g_prevSrv->Release(); g_prevSrv = nullptr; }
    if (g_prevTex) { g_prevTex->Release(); g_prevTex = nullptr; }
    g_prevTexW = g_prevTexH = 0;
}

static void UploadPreview() {
    std::lock_guard<std::mutex> lk(g_prevMutex);
    if (g_prevW <= 0 || g_prevH <= 0 || g_prevPixels.size() < (size_t)g_prevW * g_prevH) return;
    if (g_prevSrv && g_prevStamp.load() == g_prevSeen) return;
    if (!g_prevTex || g_prevTexW != g_prevW || g_prevTexH != g_prevH) {
        ReleasePreviewTexture();
        D3D11_TEXTURE2D_DESC d{};
        d.Width = g_prevW; d.Height = g_prevH; d.MipLevels = 1; d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_SHADER_RESOURCE; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_device->CreateTexture2D(&d, nullptr, &g_prevTex))) return;
        if (FAILED(g_device->CreateShaderResourceView(g_prevTex, nullptr, &g_prevSrv))) { ReleasePreviewTexture(); return; }
        g_prevTexW = g_prevW; g_prevTexH = g_prevH;
    }
    D3D11_MAPPED_SUBRESOURCE ms{};
    if (SUCCEEDED(g_context->Map(g_prevTex, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        for (int y = 0; y < g_prevH; ++y)
            std::memcpy((BYTE*)ms.pData + (size_t)y * ms.RowPitch, &g_prevPixels[(size_t)y * g_prevW], (size_t)g_prevW * 4);
        g_context->Unmap(g_prevTex, 0);
        g_prevSeen = g_prevStamp.load();
    }
}

// Live picture of the scanned area. Runs even while stopped (test mode: no keys are sent).
static void DrawLiveView(Settings& s, float maxH) {
    UploadPreview();
    const float W = ImGui::GetContentRegionAvail().x;
    if (!g_prevSrv) { Label("WAITING FOR THE FIRST FRAME..."); return; }
    const float aspect = (float)g_prevTexH / (float)g_prevTexW;
    float w = W, h = w * aspect;
    if (h > maxH) { h = maxH; w = h / aspect; }
    const ImVec2 p = ImGui::GetCursorScreenPos() + ImVec2((W - w) * 0.5f, 0);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const int hit = g_previewHit.load();
    dl->AddRectFilled(p - ImVec2(3, 3), p + ImVec2(w, h) + ImVec2(3, 3), IM_COL32(0, 0, 0, 255), 9 * g_U);
    dl->AddImageRounded((ImTextureID)(intptr_t)g_prevSrv, p, p + ImVec2(w, h), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 7 * g_U);
    dl->AddRect(p - ImVec2(3, 3), p + ImVec2(w, h) + ImVec2(3, 3), hit >= 0 ? U32(g_accent) : IM_COL32(255, 255, 255, 40), 9 * g_U, 0, hit >= 0 ? 2.2f : 1.f);
    ImGui::Dummy(ImVec2(W, h + 4 * g_U));
    ImGui::AlignTextToFramePadding();
    Toggle("##hl", &s.highlight);
    ImGui::SameLine();
    ImGui::TextUnformatted("HIGHLIGHT MATCHES");
    Tip("Matching pixels are painted magenta so you can tune tolerance and mode.");
    const std::string t = hit >= 0 ? std::string("MATCH: ") + s.colors[hit].name : std::string("NO MATCH");
    ImGui::PushFont(g_fontBold);
    ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize(t.c_str()).x);
    ImGui::PushStyleColor(ImGuiCol_Text, hit >= 0 ? g_accent : kMuted);
    ImGui::TextUnformatted(t.c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

static void PageOverview(Settings& s, float W) {
    const float sp = ImGui::GetStyle().ItemSpacing.x;
    Heading("OVERVIEW.", "LIVE STATUS OF YOUR SESSION");

    const float wl = (W - sp) * 0.56f, wr = W - sp - wl;
    const int state = g_state.load();
    const bool running = g_running.load();
    if (BeginCard("##status", "STATUS", wl)) {
        ImGui::PushFont(g_fontTitle);
        const char* txt = !running ? "STOPPED" : (state == 1 ? "WAITING" : "ACTIVE");
        ImVec4 col = !running ? ImVec4(0.7f, 0.68f, 0.76f, 1) : (state == 1 ? ImVec4(1.f, 0.75f, 0.3f, 1) : ImVec4(0.35f, 0.9f, 0.62f, 1));
        ImGui::PushStyleColor(ImGuiCol_Text, col);
        ImGui::TextUnformatted(txt);
        ImGui::PopStyleColor();
        ImGui::PopFont();
        if (!running) Label("PRESS START OR YOUR HOTKEY TO BEGIN");
        else if (state == 1) Label(s.activation == 1 ? "WAITING FOR HOLD KEY / TARGET WINDOW" : "WAITING FOR TARGET WINDOW");
        else Label("SCANNING THE CAPTURE AREA");
        ImGui::Dummy(ImVec2(0, 6 * g_U));
        if (PrimaryButton(running ? "STOP MONITORING" : "START MONITORING", ImVec2(-FLT_MIN, 44 * g_U))) g_running = !running;
        ImGui::Dummy(ImVec2(0, 2 * g_U));
        const std::string hint = "HOTKEY: " + VkName(s.hotkeyVk) + "   |   OUTPUT KEY: " + VkName(s.outVk);
        Label(hint.c_str());
    }
    EndCard();
    ImGui::SameLine();
    if (BeginCard("##area", "CAPTURE AREA", wr)) DrawCapturePreview(s, 120 * g_U);
    EndCard();

    const float w4 = (W - 3 * sp) / 4.f;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%llu", g_detections.load());
    StatCard("##s1", "TOTAL HITS", buf, "SINCE LAUNCH", w4); ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%.0f", g_scansPerSec);
    StatCard("##s2", "SCANS / SEC", buf, "LAST SECOND", w4); ImGui::SameLine();
    std::snprintf(buf, sizeof(buf), "%.2f ms", g_scanMicros.load() / 1000.0);
    StatCard("##s3", "SCAN TIME", buf, "PER FRAME", w4); ImGui::SameLine();
    StatCard("##s4", "SESSION", running ? FormatDuration(NowMs() - g_runStartMs.load()) : std::string("--:--:--"),
        "RUNNING TIME", w4);

    const float wa = (W - sp) * 0.58f, wb = W - sp - wa;
    if (BeginCard("##hist", "HITS - LAST 60 SECONDS", wa)) {
        const float width = ImGui::GetContentRegionAvail().x, height = 110 * g_U;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        float mx = 1.f;
        for (float v : g_hist) mx = std::max(mx, v);
        const float bw = width / 60.f;
        for (int i = 0; i < 60; ++i) {
            const float hh = g_hist[i] > 0 ? std::max(4.f, height * g_hist[i] / mx) : 2.f;
            const ImVec2 a(p.x + i * bw + 1.f, p.y + height - hh), b(p.x + (i + 1) * bw - 1.f, p.y + height);
            dl->AddRectFilled(a, b, g_hist[i] > 0 ? U32(g_accent) : U32(g_accent, 0.35f), 2.f);
        }
        ImGui::Dummy(ImVec2(width, height));
        Label("60 S AGO  ->  NOW");
    }
    EndCard();
    ImGui::SameLine();
    if (BeginCard("##perc", "HITS PER COLOR", wb)) {
        unsigned long long mx = 1;
        for (int i = 0; i < 4; ++i) mx = std::max(mx, g_colorHits[i].load());
        for (int i = 0; i < 4; ++i) {
            const ColorRule& c = s.colors[i];
            const float width = ImGui::GetContentRegionAvail().x, rowH = 26 * g_U;
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImU32 col = IM_COL32(c.r, c.g, c.b, c.enabled ? 255 : 90);
            dl->AddCircleFilled(ImVec2(p.x + 8 * g_U, p.y + rowH * 0.5f), 7 * g_U, col);
            dl->AddText(ImVec2(p.x + 24 * g_U, p.y + (rowH - ImGui::GetFontSize()) * 0.5f),
                c.enabled ? IM_COL32(235, 230, 245, 255) : IM_COL32(120, 112, 135, 255), c.name);
            const unsigned long long hv = g_colorHits[i].load();
            char n[32]; std::snprintf(n, sizeof(n), "%llu", hv);
            const float tw = ImGui::CalcTextSize(n).x;
            dl->AddText(ImVec2(p.x + width - tw, p.y + (rowH - ImGui::GetFontSize()) * 0.5f), IM_COL32(190, 182, 205, 255), n);
            const float bx0 = p.x + 110 * g_U, bx1 = p.x + width - tw - 10 * g_U;
            if (bx1 > bx0) {
                const float by = p.y + rowH * 0.5f;
                dl->AddRectFilled(ImVec2(bx0, by - 3), ImVec2(bx1, by + 3), IM_COL32(255, 255, 255, 14), 3.f);
                dl->AddRectFilled(ImVec2(bx0, by - 3), ImVec2(bx0 + (bx1 - bx0) * (float)hv / (float)mx, by + 3), col, 3.f);
            }
            ImGui::Dummy(ImVec2(width, rowH));
        }
        const int last = g_lastColor.load();
        const long long lh = g_lastHitMs.load();
        std::string t = "LAST MATCH: ";
        t += (last < 0 || lh == 0) ? "NONE YET" : std::string(s.colors[last].name) + " (" + std::to_string((NowMs() - lh) / 1000) + " S AGO)";
        Label(t.c_str());
    }
    EndCard();
}

static void PageDetection(Settings& s, float W) {
    const float sp = ImGui::GetStyle().ItemSpacing.x;
    Heading("DETECTION.", "WHERE AND HOW THE SCREEN IS SCANNED");
    const float wl = (W - sp) * 0.58f, wr = W - sp - wl;

    if (BeginCard("##cap", "CAPTURE REGION", wl, "RELATIVE TO SCREEN CENTER")) {
        if (ImGui::BeginTable("##t", 2, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn(); SliderRow("WIDTH", &s.regionW, 4, 600, "%d px", "Width of the scanned rectangle. Ctrl+Click to type a value.");
            ImGui::TableNextColumn(); SliderRow("HEIGHT", &s.regionH, 4, 600, "%d px", "Height of the scanned rectangle.");
            ImGui::TableNextColumn(); SliderRow("OFFSET X", &s.offX, -600, 600, "%+d px", "Shift the area left (-) or right (+).");
            ImGui::TableNextColumn(); SliderRow("OFFSET Y", &s.offY, -600, 600, "%+d px", "Shift the area up (-) or down (+).");
            ImGui::TableNextColumn(); SliderRow("SAMPLE STEP", &s.stride, 1, 16, "every %d px", "1 = check every pixel (most precise). Higher = faster, but small details can be missed. Min-pixel counts refer to sampled pixels.");
            ImGui::TableNextColumn(); SliderRow("SCAN INTERVAL", &s.intervalMs, 1, 250, "%d ms", "Pause between two scans while nothing is found.");
            ImGui::EndTable();
        }
        if (GhostButton("CENTER REGION", ImVec2(-FLT_MIN, 0))) { s.offX = 0; s.offY = 0; }
    }
    EndCard();
    ImGui::SameLine();
    if (BeginCard("##prev", "LIVE VIEW - TEST MODE", wr)) {
        DrawLiveView(s, 170 * g_U);
        ImGui::Dummy(ImVec2(0, 4 * g_U));
        DrawCapturePreview(s, 90 * g_U);
    }
    EndCard();

    if (BeginCard("##act", "ACTIVATION", W)) {
        if (ImGui::BeginTable("##a", 3, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn();
            Label("MODE");
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##mode", s.activation == 0 ? "TOGGLE (START / STOP)" : "ONLY WHILE HOLD KEY IS DOWN")) {
                if (ImGui::Selectable("TOGGLE (START / STOP)", s.activation == 0)) s.activation = 0;
                if (ImGui::Selectable("ONLY WHILE HOLD KEY IS DOWN", s.activation == 1)) s.activation = 1;
                ImGui::EndCombo();
            }
            ImGui::TableNextColumn();
            Label("START / STOP HOTKEY");
            KeyBind("##hot", &s.hotkeyVk, false);
            ImGui::TableNextColumn();
            Label("HOLD KEY");
            ImGui::BeginDisabled(s.activation == 0);
            KeyBind("##hold", &s.holdVk, true);
            ImGui::EndDisabled();
            ImGui::EndTable();
        }
        Label("ONLY RUN IN WINDOW (TITLE CONTAINS) - EMPTY = ANY WINDOW");
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##wf", "e.g. Notepad", s.windowFilter, sizeof(s.windowFilter));
        Tip("Scanning pauses while another window is in the foreground.");
    }
    EndCard();
}

static void ColorCard(Settings& s, int i, float w) {
    ColorRule& c = s.colors[i];
    char id[16], title[32], right[48];
    std::snprintf(id, sizeof(id), "##col%d", i);
    std::snprintf(title, sizeof(title), "COLOR %d", i + 1);
    std::snprintf(right, sizeof(right), "%llu HITS", g_colorHits[i].load());
    if (BeginCard(id, title, w, right)) {
        ImGui::PushID(i);
        Toggle("##en", &c.enabled);
        Tip("Include this color in detection");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x));
        ImGui::InputText("##name", c.name, sizeof(c.name));
        ImGui::SameLine();
        float col[3] = { c.r / 255.f, c.g / 255.f, c.b / 255.f };
        if (ImGui::ColorEdit3("##sw", col, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel)) {
            c.r = (int)(col[0] * 255.f + 0.5f); c.g = (int)(col[1] * 255.f + 0.5f); c.b = (int)(col[2] * 255.f + 0.5f);
        }
        char hex[32];
        std::snprintf(hex, sizeof(hex), "#%02X%02X%02X", c.r, c.g, c.b);
        const bool picking = (g_pickIdx == i);
        if (GhostButton(picking ? "CLICK ANYWHERE ON SCREEN  (Esc = cancel)" : "PICK FROM SCREEN", ImVec2(-FLT_MIN, 0))) {
            g_pickIdx = picking ? -1 : i; g_pickPhase = 0;
        }
        Tip("Eyedropper: click any pixel on your screen to copy its color.");
        Label(hex);
        {
            static const ImVec4 presets[8] = {
                ImVec4(1.f, 0.f, 0.f, 1.f), ImVec4(0.f, 1.f, 0.f, 1.f), ImVec4(0.f, 0.5f, 1.f, 1.f), ImVec4(1.f, 0.86f, 0.f, 1.f),
                ImVec4(1.f, 0.f, 1.f, 1.f), ImVec4(1.f, 0.55f, 0.f, 1.f), ImVec4(0.f, 1.f, 1.f, 1.f), ImVec4(1.f, 1.f, 1.f, 1.f) };
            for (int k = 0; k < 8; ++k) {
                ImGui::PushID(100 + k);
                if (ImGui::ColorButton("##p", presets[k], ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoBorder,
                    ImVec2(24 * g_U, 24 * g_U))) {
                    c.r = (int)(presets[k].x * 255.f + 0.5f); c.g = (int)(presets[k].y * 255.f + 0.5f); c.b = (int)(presets[k].z * 255.f + 0.5f);
                }
                ImGui::PopID();
                if (k < 7) ImGui::SameLine(0, 6 * g_U);
            }
        }

        if (ImGui::BeginTable("##rgb", 3, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn(); ImGui::SetNextItemWidth(-FLT_MIN); ImGui::SliderInt("##r", &c.r, 0, 255, "R %d", ImGuiSliderFlags_AlwaysClamp); SliderFill(c.r, 0, 255, ImVec4(1.f, 0.30f, 0.35f, 1.f));
            ImGui::TableNextColumn(); ImGui::SetNextItemWidth(-FLT_MIN); ImGui::SliderInt("##g", &c.g, 0, 255, "G %d", ImGuiSliderFlags_AlwaysClamp); SliderFill(c.g, 0, 255, ImVec4(0.30f, 0.90f, 0.45f, 1.f));
            ImGui::TableNextColumn(); ImGui::SetNextItemWidth(-FLT_MIN); ImGui::SliderInt("##b", &c.b, 0, 255, "B %d", ImGuiSliderFlags_AlwaysClamp); SliderFill(c.b, 0, 255, ImVec4(0.35f, 0.55f, 1.f, 1.f));
            ImGui::EndTable();
        }

        Label("MATCH MODE");
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##mm", c.mode == 0 ? "RGB BOX" : "HSV (HUE / SAT / VALUE)")) {
            if (ImGui::Selectable("RGB BOX", c.mode == 0)) c.mode = 0;
            if (ImGui::Selectable("HSV (HUE / SAT / VALUE)", c.mode == 1)) c.mode = 1;
            ImGui::EndCombo();
        }
        Tip("RGB: each channel may differ by the tolerance.\nHSV: more robust against brightness / glow changes.");
        if (c.mode == 0) {
            SliderRow("TOLERANCE", &c.tol, 0, 120, "+/- %d");
            {   // shows the darkest and brightest color that still counts as a match
                const float sw = ImGui::GetContentRegionAvail().x, sh = 8 * g_U;
                const ImVec2 sp0 = ImGui::GetCursorScreenPos();
                auto cl = [](int v) { return (int)std::clamp(v, 0, 255); };
                const ImU32 lo = IM_COL32(cl(c.r - c.tol), cl(c.g - c.tol), cl(c.b - c.tol), 255);
                const ImU32 hi = IM_COL32(cl(c.r + c.tol), cl(c.g + c.tol), cl(c.b + c.tol), 255);
                ImGui::GetWindowDrawList()->AddRectFilledMultiColor(sp0, sp0 + ImVec2(sw, sh), lo, hi, hi, lo);
                ImGui::Dummy(ImVec2(sw, sh));
            }
        } else if (ImGui::BeginTable("##hsv", 3, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn(); SliderRow("HUE", &c.hTol, 0, 90, "+/- %d deg");
            ImGui::TableNextColumn(); SliderRow("SATURATION", &c.sTol, 0, 100, "+/- %d %%");
            ImGui::TableNextColumn(); SliderRow("VALUE", &c.vTol, 0, 100, "+/- %d %%");
            ImGui::EndTable();
        }
        SliderRow("MIN. MATCHING PIXELS", &c.minPixels, 1, 200, "%d px", "Noise filter: this many pixels must match before it counts as a hit.");
        ImGui::PopID();
    }
    EndCard();
}

static void PageColors(Settings& s, float W) {
    const float sp = ImGui::GetStyle().ItemSpacing.x;
    Heading("TARGET COLORS.", "UP TO FOUR COLORS, EACH WITH ITS OWN PRECISION");
    if (BeginCard("##live", "LIVE VIEW - TEST MODE (NO KEYS ARE SENT WHILE STOPPED)", W)) DrawLiveView(s, 150 * g_U);
    EndCard();
    const float w2 = (W - sp) / 2.f;
    ColorCard(s, 0, w2); ImGui::SameLine(); ColorCard(s, 1, w2);
    ColorCard(s, 2, w2); ImGui::SameLine(); ColorCard(s, 3, w2);
}

static void PageTiming(Settings& s, float W) {
    const float sp = ImGui::GetStyle().ItemSpacing.x;
    Heading("TIMING.", "REACTION, KEY PRESS AND SAFETY LIMITS");
    const float wl = (W - sp) / 2.f;

    if (BeginCard("##react", "KEY PRESS", wl)) {
        Label("OUTPUT KEY");
        KeyBind("##out", &s.outVk, false);
        if (ImGui::BeginTable("##t", 2, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn(); SliderRow("DELAY MIN", &s.preMin, 0, 500, "%d ms", "Shortest wait between a match and the key press.");
            ImGui::TableNextColumn(); SliderRow("DELAY MAX", &s.preMax, 0, 1000, "%d ms", "Longest wait between a match and the key press.");
            ImGui::TableNextColumn(); SliderRow("HOLD DURATION", &s.holdMs, 1, 500, "%d ms", "How long the key stays down.");
            ImGui::TableNextColumn(); SliderRow("COOLDOWN", &s.cooldownMs, 0, 5000, "%d ms", "Pause after each key press before scanning continues.");
            ImGui::EndTable();
        }
        if (s.preMin > s.preMax) s.preMax = s.preMin;
    }
    EndCard();
    ImGui::SameLine();
    if (BeginCard("##safe", "SAFETY LIMITS", wl)) {
        SliderRow("AUTO-STOP AFTER HITS", &s.maxHits, 0, 500, s.maxHits == 0 ? "OFF" : "%d hits", "Stops monitoring after this many presses in one session. 0 = off.");
        SliderRow("AUTO-STOP AFTER", &s.maxMinutes, 0, 240, s.maxMinutes == 0 ? "OFF" : "%d min", "Stops monitoring after this running time. 0 = off.");
        Label("TARGET WINDOW FILTER (ALSO ON THE DETECTION TAB)");
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##wf2", "e.g. Notepad", s.windowFilter, sizeof(s.windowFilter));
    }
    EndCard();

    if (BeginCard("##cycle", "ONE CYCLE", W)) {
        const float avgDelay = (s.preMin + s.preMax) * 0.5f;
        const float total = std::max(1.f, avgDelay + s.holdMs + s.cooldownMs);
        const float width = ImGui::GetContentRegionAvail().x, height = 30 * g_U;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float seg[3] = { avgDelay, (float)s.holdMs, (float)s.cooldownMs };
        const char* names[3] = { "REACTION", "HOLD", "COOLDOWN" };
        const float alpha[3] = { 0.9f, 0.6f, 0.3f };
        float x = p.x;
        for (int i = 0; i < 3; ++i) {
            const float sw = width * seg[i] / total;
            if (sw < 1.f) continue;
            dl->AddRectFilled(ImVec2(x, p.y), ImVec2(x + sw - 2.f, p.y + height), U32(g_accent, alpha[i]), 6 * g_U);
            const ImVec2 ts = ImGui::CalcTextSize(names[i]);
            if (ts.x + 8 < sw)
                dl->AddText(ImVec2(x + (sw - ts.x) * 0.5f, p.y + (height - ts.y) * 0.5f), IM_COL32(20, 10, 25, 255), names[i]);
            x += sw;
        }
        ImGui::Dummy(ImVec2(width, height));
        char info[160];
        std::snprintf(info, sizeof(info), "AVG. CYCLE %.0f MS  |  MAX. %.1f PRESSES / SEC", total, 1000.f / total);
        Label(info);
    }
    EndCard();
}

static void PageMusic(Settings& s, float W) {
    const float sp = ImGui::GetStyle().ItemSpacing.x;
    Heading("NOW PLAYING.", "A CLICK-THROUGH MUSIC POP-UP ON YOUR MAIN MONITOR");
    auto Row = [](const char* id, bool* v, const char* label) {
        ImGui::AlignTextToFramePadding();
        Toggle(id, v);
        ImGui::SameLine();
        ImGui::TextUnformatted(label);
    };

    if (BeginCard("##npmod", "MODULE", W)) {
        ImGui::AlignTextToFramePadding();
        Toggle("##npen", &s.npEnabled);
        ImGui::SameLine();
        ImGui::PushFont(g_fontBold); ImGui::TextUnformatted("ENABLE NOW PLAYING OVERLAY"); ImGui::PopFont();
        bool has = false;
        std::wstring wt, wa;
        {
            std::lock_guard<std::mutex> lk(g_mediaMutex);
            has = g_media.hasSession; wt = g_media.title; wa = g_media.artist;
        }
        std::string info;
        if (!s.npEnabled) info = "MODULE IS OFF";
        else if (!has) info = "NO ACTIVE MEDIA SESSION - START A SONG IN ANY PLAYER";
        else info = "NOW: " + ToUtf8(wa.empty() ? wt : wa + L" - " + wt);
        Label(info.c_str());
        bool demo = g_ovDemo.load();
        Row("##npdemo", &demo, "SHOW DEMO CARD (TO PLACE THE OVERLAY)");
        g_ovDemo = demo;
        if (ImGui::BeginTable("##npc", 4, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn(); if (GhostButton("PREVIOUS", ImVec2(-FLT_MIN, 0))) SendMediaKey(VK_MEDIA_PREV_TRACK);
            ImGui::TableNextColumn(); if (GhostButton("PLAY / PAUSE", ImVec2(-FLT_MIN, 0))) SendMediaKey(VK_MEDIA_PLAY_PAUSE);
            ImGui::TableNextColumn(); if (GhostButton("NEXT", ImVec2(-FLT_MIN, 0))) SendMediaKey(VK_MEDIA_NEXT_TRACK);
            ImGui::TableNextColumn(); if (GhostButton("MUTE", ImVec2(-FLT_MIN, 0))) SendMediaKey(VK_VOLUME_MUTE);
            ImGui::EndTable();
        }
    }
    EndCard();

    const float wl = (W - sp) * 0.5f, wr = W - sp - wl;
    if (BeginCard("##nplay", "LAYOUT", wl, "MAIN MONITOR")) {
        Label("POSITION");
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                const int idx = r * 3 + c;
                ImGui::PushID(idx);
                const bool sel = s.npAnchor == idx;
                if (sel) ImGui::PushStyleColor(ImGuiCol_Button, g_accent);
                if (ImGui::Button("##a", ImVec2(44 * g_U, 26 * g_U))) s.npAnchor = idx;
                if (sel) ImGui::PopStyleColor();
                ImGui::PopID();
                if (c < 2) ImGui::SameLine();
            }
        }
        if (s.npAnchor == 9) Label("CUSTOM POSITION (DRAGGED) - PICK A FIELD ABOVE TO SNAP BACK");
        else Label("HOLD ALT AND DRAG THE CARD TO PLACE IT FREELY");
        if (ImGui::BeginTable("##npl", 2, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn(); SliderRow("MARGIN X", &s.npMarginX, 0, 600, "%d px", "Distance from the left/right screen edge.");
            ImGui::TableNextColumn(); SliderRow("MARGIN Y", &s.npMarginY, 0, 600, "%d px", "Distance from the top/bottom screen edge.");
            ImGui::TableNextColumn(); SliderRow("SCALE", &s.npScale, 50, 250, "%d %%");
            ImGui::TableNextColumn(); SliderRow("OPACITY", &s.npOpacity, 20, 100, "%d %%");
            ImGui::EndTable();
        }
    }
    EndCard();
    ImGui::SameLine();
    if (BeginCard("##nplook", "LOOK", wr)) {
        Label("ACCENT");
        ImGui::SetNextItemWidth(-FLT_MIN);
        const char* modes[3] = { "SPOTIFY GREEN", "ALBUM COLOR", "APP ACCENT" };
        if (ImGui::BeginCombo("##npac", modes[std::clamp(s.npAccentMode, 0, 2)])) {
            for (int i = 0; i < 3; ++i) if (ImGui::Selectable(modes[i], s.npAccentMode == i)) s.npAccentMode = i;
            ImGui::EndCombo();
        }
        Label("TEXT COLOR");
        float tc[3] = { s.npTextR / 255.f, s.npTextG / 255.f, s.npTextB / 255.f };
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::ColorEdit3("##nptc", tc, ImGuiColorEditFlags_NoLabel)) {
            s.npTextR = (int)(tc[0] * 255.f + 0.5f); s.npTextG = (int)(tc[1] * 255.f + 0.5f); s.npTextB = (int)(tc[2] * 255.f + 0.5f);
        }
        Row("##nptint", &s.npTint, "TINT CARD WITH THE COVER COLOR");
        Row("##npsh", &s.npShadow, "SOFT SHADOW");
        Row("##npeq", &s.npShowEq, "ANIMATED EQUALIZER");
        Row("##nppa", &s.npShowPaused, "SHOW WHEN PAUSED");
        Row("##nplu", &s.npLookup, "ONLINE COVER LOOKUP (ONLY NETWORK CALL)");
        Tip("If the player gives no cover, the iTunes Search API is asked once per track and the image is cached on disk.");
    }
    EndCard();

    if (BeginCard("##nphk", "GLOBAL HOTKEYS", W, "RIGHT-CLICK A KEY TO CLEAR IT")) {
        if (ImGui::BeginTable("##nph", 5, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn(); Label("TOGGLE OVERLAY"); KeyBind("##npk1", &s.npToggleVk, true);
            ImGui::TableNextColumn(); Label("PLAY / PAUSE"); KeyBind("##npk2", &s.npPlayVk, true);
            ImGui::TableNextColumn(); Label("NEXT TRACK"); KeyBind("##npk3", &s.npNextVk, true);
            ImGui::TableNextColumn(); Label("PREVIOUS TRACK"); KeyBind("##npk4", &s.npPrevVk, true);
            ImGui::TableNextColumn(); Label("MUTE"); KeyBind("##npk5", &s.npMuteVk, true);
            ImGui::EndTable();
        }
        Label("THE KEYS CONTROL WHATEVER THE OS MEDIA SESSION IS PLAYING (SPOTIFY, BROWSER, VLC ...).");
        Label("EXCLUSIVE FULLSCREEN COVERS THE OVERLAY - USE BORDERLESS WINDOWED IN GAMES.");
    }
    EndCard();
}

static void PageSettings(Settings& s, float W, HWND hwnd) {
    const float sp = ImGui::GetStyle().ItemSpacing.x;
    Heading("YOUR SPACE.", "PROFILES, LOOK AND GENERAL OPTIONS");
    const float wl = (W - sp) * 0.52f, wr = W - sp - wl;

    if (BeginCard("##prof", "PROFILES", wl, "SAVED NEXT TO THE EXE")) {
        Label("PROFILE NAME");
        const float bw = 100 * g_U;
        ImGui::SetNextItemWidth(-(bw + ImGui::GetStyle().ItemSpacing.x));
        ImGui::InputText("##pn", g_profileName, sizeof(g_profileName));
        ImGui::SameLine();
        if (PrimaryButton("SAVE", ImVec2(bw, 0))) {
            const std::string n = SafeName(g_profileName);
            if (n.empty()) Toast("Please enter a valid profile name");
            else if (SaveSettings(ProfilePath(n), s)) { Toast("Saved profile: " + n); g_profilesDirty = true; }
            else Toast("Could not write the profile file");
        }
        Label("LETTERS, NUMBERS, SPACE, _ OR -");
        ImGui::Dummy(ImVec2(0, 4 * g_U));
        if (g_profilesDirty) RefreshProfiles();
        if (g_profiles.empty()) Label("NO PROFILES YET");
        std::string toDelete;
        for (const std::string& n : g_profiles) {
            ImGui::PushID(n.c_str());
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(n.c_str());
            const float b1 = 70 * g_U, b2 = 80 * g_U;
            ImGui::SameLine(ImGui::GetContentRegionMax().x - b1 - b2 - ImGui::GetStyle().ItemSpacing.x);
            if (GhostButton("LOAD", ImVec2(b1, 0))) {
                Settings loaded;
                if (LoadSettings(ProfilePath(n), loaded)) {
                    s = loaded;
                    std::snprintf(g_profileName, sizeof(g_profileName), "%s", n.c_str());
                    Toast("Loaded profile: " + n);
                } else Toast("Could not read the profile");
            }
            ImGui::SameLine();
            if (GhostButton("DELETE", ImVec2(b2, 0))) toDelete = n;
            ImGui::PopID();
        }
        if (!toDelete.empty()) { DeleteFileA(ProfilePath(toDelete).c_str()); g_profilesDirty = true; Toast("Deleted: " + toDelete); }
    }
    EndCard();
    ImGui::SameLine();

    ImGui::BeginGroup();
    if (BeginCard("##look", "APPEARANCE", wr)) {
        Label("ACCENT COLOR");
        for (int i = 0; i < 5; ++i) {
            ImGui::PushID(i);
            if (ImGui::ColorButton("##acc", kAccents[i], ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoBorder,
                ImVec2(32 * g_U, 32 * g_U))) s.accent = i;
            Tip(kAccentNames[i]);
            if (s.accent == i)
                ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin() - ImVec2(3, 3), ImGui::GetItemRectMax() + ImVec2(3, 3),
                    IM_COL32(255, 255, 255, 230), 10 * g_U, 0, 2.f);
            ImGui::PopID();
            ImGui::SameLine();
        }
        ImGui::NewLine();
        Label("UI SCALE");
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::SliderFloat("##sc", &s.uiScale, 0.8f, 1.6f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
        ImGui::AlignTextToFramePadding();
        Toggle("##top", &s.alwaysOnTop);
        ImGui::SameLine(); ImGui::TextUnformatted("ALWAYS ON TOP");
        (void)hwnd;
    }
    EndCard();
    if (BeginCard("##gen", "GENERAL", wr)) {
        ImGui::AlignTextToFramePadding();
        Toggle("##beep", &s.beep);
        ImGui::SameLine(); ImGui::TextUnformatted("BEEP ON EVERY TRIGGER");
        if (GhostButton("OPEN PROFILES FOLDER", ImVec2(-FLT_MIN, 0)))
            ShellExecuteA(nullptr, "open", g_profileDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        static bool confirm = false;
        if (GhostButton(confirm ? "CLICK AGAIN TO CONFIRM RESET" : "RESET ALL SETTINGS", ImVec2(-FLT_MIN, 0))) {
            if (confirm) { s = Settings(); Toast("Settings reset to defaults"); confirm = false; }
            else confirm = true;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::PushFont(g_fontSmall);
        ImGui::TextWrapped("PixelTrigger v2. Use only where automated input is permitted. "
                           "Your settings are saved automatically on exit. Shortcuts: Ctrl+1..5 switch tabs.");
        ImGui::PopFont();
        ImGui::PopStyleColor();
    }
    EndCard();
    ImGui::EndGroup();
}

// ============================================================================
//  Main
// ============================================================================
static ImFont* LoadFont(ImGuiIO& io, const std::string& path, float px) {
    if (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        if (ImFont* f = io.Fonts->AddFontFromFileTTF(path.c_str(), px)) return f;
    ImFontConfig cfg; cfg.SizePixels = px;
    return io.Fonts->AddFontDefault(&cfg);
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
    ImGui_ImplWin32_EnableDpiAwareness();
    const float dpi = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY));
    g_minW = (int)(1040 * dpi); g_minH = (int)(660 * dpi);

    WNDCLASSEX wc{ sizeof(WNDCLASSEX), CS_CLASSDC, WndProc, 0, 0, hInstance, nullptr, nullptr, nullptr, nullptr, _T("PixelTriggerWnd"), nullptr };
    RegisterClassEx(&wc);
    g_hwnd = CreateWindow(wc.lpszClassName, _T("PixelTrigger | Color automation"), WS_OVERLAPPEDWINDOW,
        100, 60, (int)(1120 * dpi), (int)(780 * dpi), nullptr, nullptr, wc.hInstance, nullptr);
    if (!CreateDeviceD3D(g_hwnd)) { CleanupDeviceD3D(); UnregisterClass(wc.lpszClassName, wc.hInstance); return 1; }

    // dark title bar (Windows 10 2004+ / 11)
    { const BOOL dark = TRUE; DwmSetWindowAttribute(g_hwnd, 20, &dark, sizeof(dark));
      const COLORREF cap = RGB(11, 9, 16); DwmSetWindowAttribute(g_hwnd, 35, &cap, sizeof(cap)); }

    ShowWindow(g_hwnd, SW_SHOWDEFAULT); UpdateWindow(g_hwnd);

    // profile directory next to the exe
    { char path[MAX_PATH]; GetModuleFileNameA(nullptr, path, MAX_PATH);
      std::string dir(path); dir = dir.substr(0, dir.find_last_of("\\/"));
      g_profileDir = dir + "\\profiles"; CreateDirectoryA(g_profileDir.c_str(), nullptr);
      g_cacheDir = dir + "\\cache"; CreateDirectoryA(g_cacheDir.c_str(), nullptr); }
    LoadSettings(ProfilePath("_last"), g_settings);

    IMGUI_CHECKVERSION(); ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    // fonts (Segoe UI ships with Windows; falls back to the built-in font)
    {
        char win[MAX_PATH] = "C:\\Windows";
        GetWindowsDirectoryA(win, MAX_PATH);
        const std::string reg = std::string(win) + "\\Fonts\\segoeui.ttf";
        const std::string bold = std::string(win) + "\\Fonts\\segoeuib.ttf";
        g_fontBody = LoadFont(io, reg, 16.f * dpi);
        g_fontBold = LoadFont(io, bold, 15.f * dpi);
        g_fontSmall = LoadFont(io, bold, 12.f * dpi);
        g_fontMid = LoadFont(io, bold, 24.f * dpi);
        g_fontTitle = LoadFont(io, bold, 34.f * dpi);
    }

    ImGui_ImplWin32_Init(g_hwnd); ImGui_ImplDX11_Init(g_device, g_context);
    Gdiplus::GdiplusStartupInput gsi; ULONG_PTR gdipToken = 0;
    Gdiplus::GdiplusStartup(&gdipToken, &gsi, nullptr);
    OverlayCreate(hInstance);
    std::thread mediaThread(MediaWorker);
    std::thread worker(Worker);

    const char* tabNames[6] = { "OVERVIEW", "DETECTION", "COLORS", "TIMING", "MUSIC", "SETTINGS" };
    int tab = 0;
    float lastScale = -1.f; int lastAccent = -1; bool lastTop = false;
    bool hotPrev = false;
    float pageAlpha = 1.f;
    float ulx = -1.f, ulw = 0.f;
    bool done = false;

    while (!done) {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg); DispatchMessage(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
        if (IsIconic(g_hwnd)) { Sleep(20); }

        Settings s;
        { std::lock_guard<std::mutex> lock(g_settingsMutex); s = g_settings; }

        if (s.uiScale != lastScale || s.accent != lastAccent) {
            lastScale = s.uiScale; lastAccent = s.accent;
            g_accent = kAccents[std::clamp(s.accent, 0, 4)];
            g_U = dpi * s.uiScale;
            io.FontGlobalScale = s.uiScale;
            ApplyTheme();
        }
        if (s.alwaysOnTop != lastTop) {
            lastTop = s.alwaysOnTop;
            SetWindowPos(g_hwnd, s.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }

        // global start/stop hotkey
        const bool hotDown = s.hotkeyVk > 0 && (GetAsyncKeyState(s.hotkeyVk) & 0x8000) != 0;
        if (hotDown && !hotPrev && g_bindActive == 0) {
            g_running = !g_running.load();
            Toast(g_running.load() ? "Monitoring started" : "Monitoring stopped");
        }
        hotPrev = hotDown;
        UpdateEyedropper(s);
        UpdateStats();

        // ---- Now Playing module: hotkeys, drag result, overlay ----
        g_npWanted = s.npEnabled;
        g_npLookup = s.npLookup;
        if (g_ovDragPending.exchange(false)) { s.npAnchor = 9; s.npCustomX = g_ovDragX; s.npCustomY = g_ovDragY; }
        {
            static bool pTog = false, pPlay = false, pNext = false, pPrev = false, pMute = false;
            const bool typing = io.WantTextInput || g_bindActive != 0;
            auto edge = [&](int vk, bool& prev) {
                const bool d = vk > 0 && (GetAsyncKeyState(vk) & 0x8000) != 0;
                const bool r = d && !prev; prev = d;
                return r && !typing;
            };
            if (edge(s.npToggleVk, pTog)) { s.npEnabled = !s.npEnabled; Toast(s.npEnabled ? "Now Playing overlay on" : "Now Playing overlay off"); }
            if (edge(s.npPlayVk, pPlay)) SendMediaKey(VK_MEDIA_PLAY_PAUSE);
            if (edge(s.npNextVk, pNext)) SendMediaKey(VK_MEDIA_NEXT_TRACK);
            if (edge(s.npPrevVk, pPrev)) SendMediaKey(VK_MEDIA_PREV_TRACK);
            if (edge(s.npMuteVk, pMute)) SendMediaKey(VK_VOLUME_MUTE);
        }
        OverlayTick(s, io.DeltaTime, dpi, g_accent);

        ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame(); ImGui::NewFrame();
        ImGui::PushFont(g_fontBody);

        pageAlpha = std::min(1.f, pageAlpha + io.DeltaTime * 5.f);
        g_wantPreview = (tab == 1 || tab == 2);
        if (io.KeyCtrl)
            for (int i = 0; i < 6; ++i)
                if (tab != i && ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_1 + i), false)) {
                    tab = i; pageAlpha = 0.f; if (i == 5) g_profilesDirty = true;
                }

        // background gradient
        ImGui::GetBackgroundDrawList()->AddRectFilledMultiColor(ImVec2(0, 0), io.DisplaySize,
            IM_COL32(26, 14, 34, 255), IM_COL32(20, 12, 30, 255), IM_COL32(9, 7, 14, 255), IM_COL32(11, 8, 17, 255));
        {   // soft accent glows in the corners
            ImDrawList* bg = ImGui::GetBackgroundDrawList();
            auto orb = [&](ImVec2 c, float r, float a) {
                for (int k = 0; k < 14; ++k)
                    bg->AddCircleFilled(c, r * (1.f - (float)k / 14.f * 0.85f), U32(g_accent, a * 0.011f), 64);
            };
            orb(ImVec2(io.DisplaySize.x * 0.92f, -30 * g_U), 460 * g_U, 1.0f);
            orb(ImVec2(-40 * g_U, io.DisplaySize.y * 0.96f), 380 * g_U, 0.7f);
        }

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(26 * g_U, 18 * g_U));
        ImGui::Begin("PixelTrigger", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImGui::PopStyleVar();

        // ---- header ----
        {
            const float y0 = ImGui::GetCursorPosY();
            ImGui::SetCursorPosY(y0 + 1 * g_U);
            ImGui::PushFont(g_fontMid);
            ImGui::PushStyleColor(ImGuiCol_Text, g_accent);
            ImGui::TextUnformatted("PT");
            ImGui::PopStyleColor();
            ImGui::PopFont();
            ImGui::SameLine(0, 22 * g_U);
            ImGui::SetCursorPosY(y0);
            float tabX[6] = {}, tabW[6] = {}, tabBottom = 0.f;
            for (int i = 0; i < 6; ++i) {
                if (TabButton(tabNames[i], tab == i, &tabX[i], &tabW[i], &tabBottom)) {
                    if (tab != i) { tab = i; pageAlpha = 0.f; if (i == 5) g_profilesDirty = true; }
                }
                ImGui::SameLine(0, 8 * g_U);
            }
            {   // sliding underline under the active tab
                if (ulx < 0.f) { ulx = tabX[tab]; ulw = tabW[tab]; }
                const float k = std::min(1.f, io.DeltaTime * 14.f);
                ulx += (tabX[tab] - ulx) * k; ulw += (tabW[tab] - ulw) * k;
                ImDrawList* hdl = ImGui::GetWindowDrawList();
                hdl->AddRectFilled(ImVec2(ulx + ulw * 0.18f, tabBottom + 3 * g_U), ImVec2(ulx + ulw * 0.82f, tabBottom + 8 * g_U), U32(g_accent, 0.18f), 4.f);
                hdl->AddRectFilled(ImVec2(ulx + ulw * 0.25f, tabBottom + 4 * g_U), ImVec2(ulx + ulw * 0.75f, tabBottom + 6 * g_U), U32(g_accent), 3.f);
            }
            // right side: status pill + start/stop
            const bool running = g_running.load();
            const int state = g_state.load();
            const char* st = !running ? "STOPPED" : (state == 1 ? "WAITING" : "ACTIVE");
            const ImVec4 sc = !running ? ImVec4(0.7f, 0.68f, 0.76f, 1) : (state == 1 ? ImVec4(1.f, 0.75f, 0.3f, 1) : ImVec4(0.35f, 0.9f, 0.62f, 1));
            ImGui::PushFont(g_fontBold);
            const float pillW = ImGui::CalcTextSize(st).x + 46 * g_U;
            ImGui::PopFont();
            const float btnW = 120 * g_U;
            ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - pillW - btnW - 10 * g_U);
            ImGui::SetCursorPosY(y0);
            {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 sz(pillW, 36 * g_U);
                dl->AddRectFilled(p, p + sz, U32(sc, 0.12f), 18 * g_U);
                {   // pulse right after a trigger
                    const long long lh = g_lastHitMs.load();
                    const float since = lh ? (float)(NowMs() - lh) : 9999.f;
                    if (since < 600.f) {
                        const float t = 1.f - since / 600.f, e = 8 * g_U * (1.f - t);
                        dl->AddRect(p - ImVec2(e, e), p + sz + ImVec2(e, e), U32(sc, 0.65f * t), 18 * g_U + e, 0, 2.f);
                    }
                }
                dl->AddRect(p, p + sz, U32(sc, 0.5f), 18 * g_U, 0, 1.2f);
                dl->AddCircleFilled(ImVec2(p.x + 18 * g_U, p.y + sz.y * 0.5f), 4.5f * g_U, U32(sc));
                ImGui::PushFont(g_fontBold);
                const ImVec2 ts = ImGui::CalcTextSize(st);
                dl->AddText(ImVec2(p.x + 32 * g_U, p.y + (sz.y - ts.y) * 0.5f), U32(sc), st);
                ImGui::PopFont();
                ImGui::Dummy(sz);
            }
            ImGui::SameLine(0, 10 * g_U);
            if (PrimaryButton(running ? "STOP" : "START", ImVec2(btnW, 36 * g_U))) g_running = !running;
            ImGui::Dummy(ImVec2(0, 2 * g_U));
            ImGui::Separator();
        }

        // ---- page ----
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.02f + pageAlpha * 0.98f);
        ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_None);
        {
            ImGui::Dummy(ImVec2(0, (2.f + (1.f - pageAlpha) * 16.f) * g_U));
            const float W = ImGui::GetContentRegionAvail().x;
            switch (tab) {
            case 0: PageOverview(s, W); break;
            case 1: PageDetection(s, W); break;
            case 2: PageColors(s, W); break;
            case 3: PageTiming(s, W); break;
            case 4: PageMusic(s, W); break;
            case 5: PageSettings(s, W, g_hwnd); break;
            }
            ImGui::Dummy(ImVec2(0, 10 * g_U));
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::End();

        // toast
        if (NowMs() < g_toastUntil) {
            ImDrawList* fg = ImGui::GetForegroundDrawList();
            ImGui::PushFont(g_fontBold);
            const ImVec2 ts = ImGui::CalcTextSize(g_toast.c_str());
            const ImVec2 sz(ts.x + 40 * g_U, ts.y + 22 * g_U);
            const ImVec2 p((io.DisplaySize.x - sz.x) * 0.5f, io.DisplaySize.y - sz.y - 24 * g_U);
            fg->AddRectFilled(p, p + sz, IM_COL32(20, 14, 28, 245), 14 * g_U);
            fg->AddRect(p, p + sz, U32(g_accent, 0.8f), 14 * g_U, 0, 1.4f);
            fg->AddText(p + ImVec2(20 * g_U, 11 * g_U), IM_COL32(245, 240, 250, 255), g_toast.c_str());
            ImGui::PopFont();
        }

        ImGui::PopFont();

        Sanitize(s);
        { std::lock_guard<std::mutex> lock(g_settingsMutex); g_settings = s; }

        ImGui::Render();
        const float clear[4] = { 0.043f, 0.035f, 0.063f, 1.0f };
        g_context->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_context->ClearRenderTargetView(g_mainRenderTargetView, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swapChain->Present(1, 0);
    }

    g_running = false; g_shutdown = true;
    if (worker.joinable()) worker.join();
    if (mediaThread.joinable()) mediaThread.join();
    OverlayDestroy();
    Gdiplus::GdiplusShutdown(gdipToken);
    { std::lock_guard<std::mutex> lock(g_settingsMutex); SaveSettings(ProfilePath("_last"), g_settings); }
    ReleasePreviewTexture();
    ImGui_ImplDX11_Shutdown(); ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext();
    CleanupDeviceD3D(); DestroyWindow(g_hwnd); UnregisterClass(wc.lpszClassName, wc.hInstance);
    return 0;
}