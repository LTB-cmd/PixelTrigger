#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <tchar.h>
#include <atomic>
#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cstdint>
#include <mutex>
#include <random>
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

struct RGB { int r=255, g=0, b=0; };
struct Settings {
    int region=80, tolerance=18, intervalMs=20;
    int preMin=35, preMax=90, holdMs=45, cooldownMs=250;
    char key='F';
    std::array<RGB,4> colors{{{255,0,0},{0,255,0},{0,128,255},{255,220,0}}};
};
static Settings g_settings;
static std::mutex g_settingsMutex;
static std::atomic<bool> g_running{false};
static std::atomic<bool> g_shutdown{false};
static std::atomic<unsigned long long> g_detections{0};
static std::atomic<int> g_lastColor{-1};
static std::atomic<unsigned long long> g_frames{0};

static bool Matches(BYTE b, BYTE g, BYTE r, const RGB& c, int tol) {
    return std::abs((int)r-c.r)<=tol && std::abs((int)g-c.g)<=tol && std::abs((int)b-c.b)<=tol;
}
static bool CaptureAndFind(const Settings& s, int& found) {
    found=-1;
    const int size=std::clamp(s.region, 8, 400);
    const int left=(GetSystemMetrics(SM_CXSCREEN)-size)/2;
    const int top=(GetSystemMetrics(SM_CYSCREEN)-size)/2;
    HDC screen=GetDC(nullptr);
    if(!screen) return false;
    HDC mem=CreateCompatibleDC(screen);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth=size;
    bmi.bmiHeader.biHeight=-size;
    bmi.bmiHeader.biPlanes=1;
    bmi.bmiHeader.biBitCount=32;
    bmi.bmiHeader.biCompression=BI_RGB;
    void* bits=nullptr;
    HBITMAP dib=CreateDIBSection(screen,&bmi,DIB_RGB_COLORS,&bits,nullptr,0);
    HGDIOBJ old=nullptr;
    bool hit=false;
    if(mem && dib && bits) {
        old=SelectObject(mem,dib);
        if(BitBlt(mem,0,0,size,size,screen,left,top,SRCCOPY|CAPTUREBLT)) {
            const auto* px=static_cast<const BYTE*>(bits);
            for(int i=0;i<size*size && !hit;++i) {
                const BYTE b=px[i*4], g=px[i*4+1], r=px[i*4+2];
                for(int c=0;c<4;++c) if(Matches(b,g,r,s.colors[c],s.tolerance)) {
                    found=c; hit=true; break;
                }
            }
        }
        if(old) SelectObject(mem,old);
    }
    if(dib) DeleteObject(dib);
    if(mem) DeleteDC(mem);
    ReleaseDC(nullptr,screen);
    return hit;
}
static void SendKey(char key, int holdMs) {
    SHORT mapped=VkKeyScanA(key);
    if(mapped==-1) return;
    WORD vk=LOBYTE(mapped);
    INPUT in{}; in.type=INPUT_KEYBOARD; in.ki.wVk=vk;
    SendInput(1,&in,sizeof(INPUT));
    std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(holdMs,1,2000)));
    in.ki.dwFlags=KEYEVENTF_KEYUP;
    SendInput(1,&in,sizeof(INPUT));
}
static void Worker() {
    std::mt19937 rng(std::random_device{}());
    while(!g_shutdown.load()) {
        if(!g_running.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(30)); continue; }
        Settings s;
        { std::lock_guard<std::mutex> lock(g_settingsMutex); s=g_settings; }
        int color=-1;
        if(CaptureAndFind(s,color)) {
            g_lastColor.store(color);
            g_detections.fetch_add(1);
            const int lo=std::min(s.preMin,s.preMax), hi=std::max(s.preMin,s.preMax);
            std::uniform_int_distribution<int> delay(std::max(0,lo),std::max(0,hi));
            std::this_thread::sleep_for(std::chrono::milliseconds(delay(rng)));
            if(g_running.load()) SendKey(s.key,s.holdMs);
            std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(s.cooldownMs,0,10000)));
        } else {
            g_lastColor.store(-1);
            std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(s.intervalMs,1,1000)));
        }
        g_frames.fetch_add(1);
    }
}
static ID3D11Device* g_device=nullptr;
static ID3D11DeviceContext* g_context=nullptr;
static IDXGISwapChain* g_swapChain=nullptr;
static ID3D11RenderTargetView* g_mainRenderTargetView=nullptr;
static void CreateRenderTarget() {
    ID3D11Texture2D* backBuffer=nullptr;
    g_swapChain->GetBuffer(0,IID_PPV_ARGS(&backBuffer));
    if(backBuffer) { g_device->CreateRenderTargetView(backBuffer,nullptr,&g_mainRenderTargetView); backBuffer->Release(); }
}
static void CleanupRenderTarget() { if(g_mainRenderTargetView) { g_mainRenderTargetView->Release(); g_mainRenderTargetView=nullptr; } }
static bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount=2; sd.BufferDesc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator=60; sd.BufferDesc.RefreshRate.Denominator=1;
    sd.Flags=DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH; sd.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow=hWnd; sd.SampleDesc.Count=1; sd.Windowed=TRUE; sd.SwapEffect=DXGI_SWAP_EFFECT_DISCARD;
    UINT flags=0;
#if defined(_DEBUG)
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    D3D_FEATURE_LEVEL level;
    const D3D_FEATURE_LEVEL levels[]={D3D_FEATURE_LEVEL_11_0,D3D_FEATURE_LEVEL_10_0};
    if(D3D11CreateDeviceAndSwapChain(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,flags,levels,2,D3D11_SDK_VERSION,&sd,&g_swapChain,&g_device,&level,&g_context)!=S_OK) return false;
    CreateRenderTarget(); return true;
}
static void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if(g_swapChain) { g_swapChain->Release(); g_swapChain=nullptr; }
    if(g_context) { g_context->Release(); g_context=nullptr; }
    if(g_device) { g_device->Release(); g_device=nullptr; }
}
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND,UINT,WPARAM,LPARAM);
static LRESULT WINAPI WndProc(HWND hWnd,UINT msg,WPARAM wParam,LPARAM lParam) {
    if(ImGui_ImplWin32_WndProcHandler(hWnd,msg,wParam,lParam)) return true;
    switch(msg) {
    case WM_SIZE: if(g_device && wParam!=SIZE_MINIMIZED) { CleanupRenderTarget(); g_swapChain->ResizeBuffers(0,(UINT)LOWORD(lParam),(UINT)HIWORD(lParam),DXGI_FORMAT_UNKNOWN,0); CreateRenderTarget(); } return 0;
    case WM_SYSCOMMAND: if((wParam&0xfff0)==SC_KEYMENU) return 0; break;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProc(hWnd,msg,wParam,lParam);
}
int WINAPI WinMain(HINSTANCE hInstance,HINSTANCE,LPSTR,int) {
    WNDCLASSEX wc{sizeof(WNDCLASSEX),CS_CLASSDC,WndProc,0,0,hInstance,nullptr,nullptr,nullptr,nullptr,_T("PixelTriggerWnd"),nullptr};
    RegisterClassEx(&wc);
    HWND hwnd=CreateWindow(wc.lpszClassName,_T("PixelTrigger | Color automation"),WS_OVERLAPPEDWINDOW,100,100,760,690,nullptr,nullptr,wc.hInstance,nullptr);
    if(!CreateDeviceD3D(hwnd)) { CleanupDeviceD3D(); UnregisterClass(wc.lpszClassName,wc.hInstance); return 1; }
    ShowWindow(hwnd,SW_SHOWDEFAULT); UpdateWindow(hwnd);
    IMGUI_CHECKVERSION(); ImGui::CreateContext();
    ImGuiIO& io=ImGui::GetIO(); io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui::StyleColorsDark();
    ImGuiStyle& st=ImGui::GetStyle(); st.WindowRounding=10; st.FrameRounding=6; st.GrabRounding=6; st.PopupRounding=6; st.FramePadding=ImVec2(10,7); st.ItemSpacing=ImVec2(10,9);
    st.Colors[ImGuiCol_WindowBg]=ImVec4(0.055f,0.06f,0.085f,1);
    st.Colors[ImGuiCol_Header]=ImVec4(0.32f,0.20f,0.55f,0.8f);
    st.Colors[ImGuiCol_Button]=ImVec4(0.34f,0.22f,0.58f,1);
    st.Colors[ImGuiCol_ButtonHovered]=ImVec4(0.43f,0.30f,0.70f,1);
    st.Colors[ImGuiCol_ButtonActive]=ImVec4(0.52f,0.37f,0.80f,1);
    ImGui_ImplWin32_Init(hwnd); ImGui_ImplDX11_Init(g_device,g_context);
    std::thread worker(Worker);
    bool done=false;
    while(!done) {
        MSG msg; while(PeekMessage(&msg,nullptr,0,0,PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); if(msg.message==WM_QUIT) done=true; }
        if(done) break;
        ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame(); ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0,0)); ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("PixelTrigger",nullptr,ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoCollapse);
        ImGui::TextColored(ImVec4(0.72f,0.61f,1.0f,1.0f),"PIXELTRIGGER"); ImGui::SameLine(); ImGui::TextDisabled("  /  COLOR DETECTION");
        ImGui::Separator();
        const bool running=g_running.load();
        ImGui::Text("Status"); ImGui::SameLine();
        ImGui::TextColored(running?ImVec4(0.35f,0.9f,0.62f,1):ImVec4(0.7f,0.7f,0.75f,1),running?"● ACTIVE":"● STOPPED");
        ImGui::SameLine(500); ImGui::Text("Hits: %llu",g_detections.load());
        ImGui::Spacing();
        if(!running) { if(ImGui::Button("START MONITORING",ImVec2(220,38))) g_running=true; }
        else { if(ImGui::Button("STOP",ImVec2(220,38))) g_running=false; }
        ImGui::SameLine(); ImGui::TextDisabled("Capture area: centered on primary display");
        ImGui::Spacing(); ImGui::Separator();
        ImGui::Text("DETECTION"); ImGui::Spacing();
        { std::lock_guard<std::mutex> lock(g_settingsMutex);
          ImGui::SetNextItemWidth(180); ImGui::SliderInt("Region size", &g_settings.region, 8, 300, "%d px");
          ImGui::SameLine(390); ImGui::SetNextItemWidth(180); ImGui::SliderInt("RGB tolerance", &g_settings.tolerance, 0, 100);
          ImGui::SetNextItemWidth(180); ImGui::SliderInt("Scan interval", &g_settings.intervalMs, 1, 250, "%d ms");
          ImGui::Spacing(); ImGui::Text("TARGET COLORS");
          for(int i=0;i<4;++i) {
              ImGui::PushID(i);
              ImGui::Text("Color %d",i+1); ImGui::SameLine(100);
              float col[3]={g_settings.colors[i].r/255.0f,g_settings.colors[i].g/255.0f,g_settings.colors[i].b/255.0f};
              if(ImGui::ColorEdit3("##rgb",col,ImGuiColorEditFlags_NoInputs|ImGuiColorEditFlags_NoLabel)) {
                  g_settings.colors[i]={int(col[0]*255),int(col[1]*255),int(col[2]*255)};
              }
              ImGui::SameLine(170); ImGui::TextDisabled("R %d  G %d  B %d",g_settings.colors[i].r,g_settings.colors[i].g,g_settings.colors[i].b);
              ImGui::PopID();
          }
          ImGui::Separator(); ImGui::Text("KEYBOARD & TIMING"); ImGui::Spacing();
          char keyText[2]={g_settings.key,0};
          ImGui::SetNextItemWidth(100);
          if(ImGui::InputText("Trigger key",keyText,sizeof(keyText))) if(keyText[0]) g_settings.key=(char)toupper((unsigned char)keyText[0]);
          ImGui::SameLine(250); ImGui::SetNextItemWidth(180); ImGui::SliderInt("Hold duration", &g_settings.holdMs, 1, 500, "%d ms");
          ImGui::SetNextItemWidth(180); ImGui::SliderInt("Pre-press min", &g_settings.preMin, 0, 500, "%d ms");
          ImGui::SameLine(390); ImGui::SetNextItemWidth(180); ImGui::SliderInt("Pre-press max", &g_settings.preMax, 0, 1000, "%d ms");
          ImGui::SetNextItemWidth(180); ImGui::SliderInt("Cooldown", &g_settings.cooldownMs, 0, 5000, "%d ms");
        }
        ImGui::Separator(); ImGui::Text("SESSION"); ImGui::Text("Frames scanned: %llu",g_frames.load());
        int last=g_lastColor.load(); ImGui::SameLine(260); ImGui::Text("Last match: %s",last<0?"—":("Color "+std::to_string(last+1)).c_str());
        ImGui::Spacing(); ImGui::TextDisabled("Use only where automated input is permitted. Timing controls are for ordinary scheduling, not detection bypass.");
        ImGui::End();
        ImGui::Render();
        const float clear[4]={0.055f,0.06f,0.085f,1.0f};
        g_context->OMSetRenderTargets(1,&g_mainRenderTargetView,nullptr);
        g_context->ClearRenderTargetView(g_mainRenderTargetView,clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swapChain->Present(1,0);
    }
    g_running=false; g_shutdown=true; if(worker.joinable()) worker.join();
    ImGui_ImplDX11_Shutdown(); ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext();
    CleanupDeviceD3D(); DestroyWindow(hwnd); UnregisterClass(wc.lpszClassName,wc.hInstance);
    return 0;
}