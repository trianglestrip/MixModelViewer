#include "imgui_host.h"

#include <imgui.h>
#include <backends/imgui_impl_opengl3.h>
#include <backends/imgui_impl_win32.h>

#include <cstdio>
#include <filesystem>

// ImGui's Win32 backend exports its handler from the backend TU.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace viewer {
namespace {

WNDPROC g_prevWndProc = nullptr;
HWND g_hwnd = nullptr;
bool g_fontLoaded = false;
bool g_ready = false;

// ImGui gets every message first (so its input state stays current). When a
// HUD window owns the mouse/keyboard, the message must NOT also reach OSG:
// otherwise clicking a file entry in the picker also fires OSG's PUSH/RELEASE,
// and on RELEASE the scene pick runs a synchronous glReadPixels that freezes
// the window. Forward only input that ImGui did not consume.
LRESULT WINAPI hostWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
    const ImGuiIO* io = ImGui::GetCurrentContext() ? &ImGui::GetIO() : nullptr;
    if (io)
    {
        switch (msg)
        {
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MOUSEMOVE:
        case WM_MOUSEWHEEL:
            if (io->WantCaptureMouse)
                return 0;
            break;
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_CHAR:
            if (io->WantCaptureKeyboard)
                return 0;
            break;
        default:
            break;
        }
    }
    return CallWindowProcW(g_prevWndProc, hWnd, msg, wParam, lParam);
}

} // namespace

bool initImGuiHost(HWND hwnd, const std::string& fontPath, float fontSize,
                   std::string* error)
{
    if (g_ready) return true;
    if (!hwnd)
    {
        if (error) *error = "no Win32 window";
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // keep the working dir clean

    g_fontLoaded = false;
    if (!fontPath.empty() && std::filesystem::exists(fontPath))
    {
        // Chinese glyph ranges so the HUD can display its own labels and file
        // names in Chinese; the font is the system SimSun copied as an asset.
        static const ImWchar ranges[] = {
            0x0020, 0x00FF, // ASCII + Latin-1
            0x2000, 0x206F, // general punctuation
            0x3000, 0x30FF, // CJK punctuation + kana (fwd compat)
            0x4E00, 0x9FFF, // CJK unified ideographs
            0xFF00, 0xFFEF, // fullwidth forms
            0,
        };
        g_fontLoaded = io.Fonts->AddFontFromFileTTF(fontPath.c_str(), fontSize,
                                                    nullptr, ranges) != nullptr;
    }
    if (!g_fontLoaded) io.Fonts->AddFontDefault();

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplOpenGL3_Init("#version 460");
    g_hwnd = hwnd;
    g_prevWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hostWndProc)));
    g_ready = true;
    return true;
}

bool fontLoaded() { return g_fontLoaded; }

void shutdownImGuiHost()
{
    if (!g_ready) return;
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    if (g_prevWndProc && g_hwnd)
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_prevWndProc));
    g_prevWndProc = nullptr;
    g_hwnd = nullptr;
    g_ready = false;
}

void beginImGuiFrame()
{
    if (!ImGui::GetCurrentContext()) return;
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
}

bool pumpWin32Messages()
{
    bool quit = false;
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT) quit = true;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return quit;
}

osg::ref_ptr<osg::GraphicsContext::Traits> makeViewerTraits(int width, int height,
                                                            bool offscreen)
{
    osg::ref_ptr<osg::GraphicsContext::Traits> traits = new osg::GraphicsContext::Traits;
    traits->x = 60;
    traits->y = 60;
    traits->width = width;
    traits->height = height;
    traits->pbuffer = offscreen;
    traits->windowDecoration = !offscreen;
    traits->doubleBuffer = true;
    traits->vsync = false;
    traits->glContextVersion = "4.6";
    traits->glContextFlags = 0x02;          // WGL_CONTEXT_FORWARD_COMPATIBLE_BIT_ARB
    traits->glContextProfileMask = 0x01;    // WGL_CONTEXT_CORE_PROFILE_BIT_ARB
    traits->depth = 24;
    return traits;
}

} // namespace viewer
