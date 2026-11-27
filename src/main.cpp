#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <iostream>
#include <random>
#include <thread>

struct RGB { int r, g, b; };

// Edit these settings and rebuild to change behavior.
constexpr int REGION_SIZE = 80;       // Centered square capture area, pixels
constexpr int RGB_TOLERANCE = 18;     // Per-channel tolerance
constexpr int SCAN_INTERVAL_MS = 20;
constexpr int PRE_DELAY_MIN_MS = 35;
constexpr int PRE_DELAY_MAX_MS = 90;
constexpr int KEY_HOLD_MS = 45;
constexpr int COOLDOWN_MS = 250;
constexpr char TRIGGER_KEY = 'F';
constexpr std::array<RGB, 4> TARGET_COLORS{{
    {255, 0, 0}, {0, 255, 0}, {0, 128, 255}, {255, 220, 0}
}};

static std::atomic<bool> g_running{true};

BOOL WINAPI ConsoleHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT ||
        type == CTRL_CLOSE_EVENT || type == CTRL_SHUTDOWN_EVENT) {
        g_running.store(false);
        return TRUE;
    }
    return FALSE;
}

bool Matches(BYTE b, BYTE g, BYTE r, const RGB& c) {
    return std::abs(static_cast<int>(r) - c.r) <= RGB_TOLERANCE &&
           std::abs(static_cast<int>(g) - c.g) <= RGB_TOLERANCE &&
           std::abs(static_cast<int>(b) - c.b) <= RGB_TOLERANCE;
}

int CaptureAndFind() {
    const int size = std::clamp(REGION_SIZE, 8, 400);
    const int left = (GetSystemMetrics(SM_CXSCREEN) - size) / 2;
    const int top = (GetSystemMetrics(SM_CYSCREEN) - size) / 2;
    HDC screen = GetDC(nullptr);
    if (!screen) return -1;

    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* pixels = nullptr;
    HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    HGDIOBJ old = nullptr;
    int match = -1;

    if (memory && bitmap && pixels) {
        old = SelectObject(memory, bitmap);
        if (BitBlt(memory, 0, 0, size, size, screen, left, top, SRCCOPY | CAPTUREBLT)) {
            const auto* data = static_cast<const BYTE*>(pixels);
            for (int i = 0; i < size * size && match < 0; ++i) {
                const BYTE b = data[i * 4];
                const BYTE g = data[i * 4 + 1];
                const BYTE r = data[i * 4 + 2];
                for (int c = 0; c < static_cast<int>(TARGET_COLORS.size()); ++c) {
                    if (Matches(b, g, r, TARGET_COLORS[c])) {
                        match = c;
                        break;
                    }
                }
            }
        }
        if (old) SelectObject(memory, old);
    }

    if (bitmap) DeleteObject(bitmap);
    if (memory) DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return match;
}

void PressKey() {
    const SHORT mapped = VkKeyScanA(TRIGGER_KEY);
    if (mapped == -1) return;
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = LOBYTE(mapped);
    SendInput(1, &input, sizeof(input));
    std::this_thread::sleep_for(std::chrono::milliseconds(KEY_HOLD_MS));
    input.ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &input, sizeof(input));
}

int main() {
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);
    std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<int> delay(
        std::min(PRE_DELAY_MIN_MS, PRE_DELAY_MAX_MS),
        std::max(PRE_DELAY_MIN_MS, PRE_DELAY_MAX_MS));

    unsigned long long detections = 0;
    std::cout << "PixelTrigger - console mode\n"
              << "Scanning the centered " << REGION_SIZE << "x" << REGION_SIZE
              << " screen region for configured RGB colors.\n"
              << "Trigger key: " << TRIGGER_KEY << " | Press Ctrl+C to exit.\n\n";

    while (g_running.load()) {
        const int color = CaptureAndFind();
        if (color >= 0) {
            ++detections;
            std::cout << "Match: target " << (color + 1)
                      << " | detections: " << detections << '\n';
            std::this_thread::sleep_for(std::chrono::milliseconds(delay(rng)));
            if (g_running.load()) PressKey();
            std::this_thread::sleep_for(std::chrono::milliseconds(COOLDOWN_MS));
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(SCAN_INTERVAL_MS));
        }
    }

    std::cout << "\nStopped. Total detections: " << detections << '\n';
    return 0;
}