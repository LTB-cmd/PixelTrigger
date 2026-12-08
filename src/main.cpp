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
#include "imgui.h"
#include "backends/imgui_impl_win32.h"
#include "backends/imgui_impl_dx11.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")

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
      << "\nhighlight=" << (s.highlight ? 1 : 0) << "\nbeep=" << (s.beep ? 1 : 0) << "\n";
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
            dl->AddRectFilled(a, b, g_hist[i] > 0 ? U32(g_accent) : U32(g_accent, 0.35f), 2.f);        }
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
    g_minW = (int)(960 * dpi); g_minH = (int)(660 * dpi);

    WNDCLASSEX wc{ sizeof(WNDCLASSEX), CS_CLASSDC, WndProc, 0, 0, hInstance, nullptr, nullptr, nullptr, nullptr, _T("PixelTriggerWnd"), nullptr };
    RegisterClassEx(&wc);
    g_hwnd = CreateWindow(wc.lpszClassName, _T("PixelTrigger | Color automation"), WS_OVERLAPPEDWINDOW,
        100, 60, (int)(1040 * dpi), (int)(760 * dpi), nullptr, nullptr, wc.hInstance, nullptr);
    if (!CreateDeviceD3D(g_hwnd)) { CleanupDeviceD3D(); UnregisterClass(wc.lpszClassName, wc.hInstance); return 1; }

    // dark title bar (Windows 10 2004+ / 11)
    { const BOOL dark = TRUE; DwmSetWindowAttribute(g_hwnd, 20, &dark, sizeof(dark));
      const COLORREF cap = RGB(11, 9, 16); DwmSetWindowAttribute(g_hwnd, 35, &cap, sizeof(cap)); }

    ShowWindow(g_hwnd, SW_SHOWDEFAULT); UpdateWindow(g_hwnd);

    // profile directory next to the exe
    { char path[MAX_PATH]; GetModuleFileNameA(nullptr, path, MAX_PATH);
      std::string dir(path); dir = dir.substr(0, dir.find_last_of("\\/"));
      g_profileDir = dir + "\\profiles"; CreateDirectoryA(g_profileDir.c_str(), nullptr); }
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
    std::thread worker(Worker);

    const char* tabNames[5] = { "OVERVIEW", "DETECTION", "COLORS", "TIMING", "SETTINGS" };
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

        ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame(); ImGui::NewFrame();
        ImGui::PushFont(g_fontBody);

        pageAlpha = std::min(1.f, pageAlpha + io.DeltaTime * 5.f);
        g_wantPreview = (tab == 1 || tab == 2);
        if (io.KeyCtrl)
            for (int i = 0; i < 5; ++i)
                if (tab != i && ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_1 + i), false)) {
                    tab = i; pageAlpha = 0.f; if (i == 4) g_profilesDirty = true;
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
            float tabX[5] = {}, tabW[5] = {}, tabBottom = 0.f;
            for (int i = 0; i < 5; ++i) {
                if (TabButton(tabNames[i], tab == i, &tabX[i], &tabW[i], &tabBottom)) {
                    if (tab != i) { tab = i; pageAlpha = 0.f; if (i == 4) g_profilesDirty = true; }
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
            case 4: PageSettings(s, W, g_hwnd); break;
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
    { std::lock_guard<std::mutex> lock(g_settingsMutex); SaveSettings(ProfilePath("_last"), g_settings); }
    ReleasePreviewTexture();
    ImGui_ImplDX11_Shutdown(); ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext();
    CleanupDeviceD3D(); DestroyWindow(g_hwnd); UnregisterClass(wc.lpszClassName, wc.hInstance);
    return 0;
}