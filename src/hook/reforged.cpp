// Reforged (issue #64): this patch's features on top of MW4Engine, the
// DirectX 11 renderer loaded by our version.dll proxy.
//
// Window. MW4Engine creates the game window itself ([display] mode =
// borderless | windowed and resolution in its mw4hook.ini, read at the start)
// and draws into a child window ('mw4hook_output') that follows the game
// window's client size; it re-lays the picture out when the size changes
// (measured 2026-12-01: borderless 2560x1440 -> framed 1280x720 and back,
// menus redrawn at 960x720 and 1920x1440). So the Options > Video Windowed
// checkbox and Alt+Enter switch instantly here too: the game window is
// restyled and resized, and the choice is written to mw4hook.ini so the next
// start opens the same way. Our own window hooks (window.cpp) are not
// installed under MW4Engine.
//
// Aim-point marker (issues #15, #23). In Classic the ddraw proxy draws it on
// the finished frame; MW4Engine presents its own frames, so here it is drawn
// in a click-through layered window owned by the game window and laid over
// its client area: the same green ring at the aim point and line from the
// reticle while the torso turns, with Classic's view projection.
#include "hook.h"

#include <algorithm>
#include <cmath>
#include <cwchar>

extern "C" int WINAPI Mw4AimMarker(float* yaw_offset, float* pitch_offset);  // aim.cpp

namespace mw4hook {
namespace {

HWND g_window = nullptr;
WNDPROC g_prev_proc = nullptr;

// --- aim-point marker overlay ---------------------------------------------

// Classic's cockpit view projection (ddraw_proxy.cpp, measured in 3.1c).
constexpr float kViewScaleX = 2.02f;
constexpr float kViewScaleY = 2.32f;
constexpr COLORREF kKey = RGB(255, 0, 255);  // transparent

struct Marker {
    bool shown = false;
    int w = 0, h = 0;      // client size
    int cx = 0, cy = 0;    // aim point
};
Marker g_marker;
CRITICAL_SECTION g_marker_lock;

void PaintMarker(HDC dc, const RECT& rc) {
    HBRUSH key = CreateSolidBrush(kKey);
    FillRect(dc, &rc, key);
    DeleteObject(key);
    EnterCriticalSection(&g_marker_lock);
    const Marker m = g_marker;
    LeaveCriticalSection(&g_marker_lock);
    if (!m.shown) {
        return;
    }
    const int unit = m.h >= 900 ? 2 : 1;
    const int radius = unit == 2 ? 5 : 3;
    const int thick = (unit + 1) / 2 > 0 ? (unit + 1) / 2 : 1;
    const int rx = m.w / 2;
    const int ry = m.h / 2;
    const float dx = static_cast<float>(m.cx - rx);
    const float dy = static_cast<float>(m.cy - ry);
    const float dist = std::sqrt(dx * dx + dy * dy);
    SelectObject(dc, GetStockObject(NULL_BRUSH));
    for (int pass = 0; pass < 2; ++pass) {
        // A dark outline first, then green on top (as Classic).
        HPEN pen = CreatePen(PS_SOLID, pass == 0 ? thick + 2 : thick,
                             pass == 0 ? RGB(0x10, 0x10, 0x10) : RGB(0x40, 0xFF, 0x40));
        HGDIOBJ old = SelectObject(dc, pen);
        if (dist > radius * 1.5f) {
            const int ex = m.cx - static_cast<int>(std::lround(dx / dist * radius));
            const int ey = m.cy - static_cast<int>(std::lround(dy / dist * radius));
            MoveToEx(dc, rx, ry, nullptr);
            LineTo(dc, ex, ey);
        }
        Ellipse(dc, m.cx - radius, m.cy - radius, m.cx + radius + 1, m.cy + radius + 1);
        SelectObject(dc, old);
        DeleteObject(pen);
    }
}

LRESULT CALLBACK MarkerProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            PaintMarker(dc, rc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        default:
            return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

DWORD WINAPI MarkerThread(LPVOID) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = MarkerProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"mw4patch_aim_marker";
    RegisterClassW(&wc);
    HWND overlay = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, g_window, nullptr, wc.hInstance, nullptr);
    if (!overlay) {
        Log("reforged: aim marker overlay not created (%lu)\n", GetLastError());
        return 0;
    }
    SetLayeredWindowAttributes(overlay, kKey, 0, LWA_COLORKEY);
    Log("reforged: aim marker overlay %p\n", overlay);
    RECT placed = {0, 0, 0, 0};
    bool visible = false;
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            DispatchMessageW(&msg);
        }
        if (!IsWindow(g_window)) {
            break;
        }
        float yaw = 0.0f;
        float pitch = 0.0f;
        RECT client{};
        GetClientRect(g_window, &client);
        POINT origin = {0, 0};
        ClientToScreen(g_window, &origin);
        const int w = client.right;
        const int h = client.bottom;
        const bool want = Mw4AimMarker(&yaw, &pitch) == 1 && IsWindowVisible(g_window) &&
                          !IsIconic(g_window) && w > 0 && h > 0;
        if (want) {
            const float clamp = 1.4f;
            yaw = (std::max)(-clamp, (std::min)(clamp, yaw));
            pitch = (std::max)(-clamp, (std::min)(clamp, pitch));
            Marker m;
            m.shown = true;
            m.w = w;
            m.h = h;
            m.cx = w / 2 - static_cast<int>(w * 0.5f * kViewScaleX * std::tan(yaw));
            m.cy = h / 2 + static_cast<int>(h * 0.5f * kViewScaleY * std::tan(pitch));
            EnterCriticalSection(&g_marker_lock);
            const bool changed = !g_marker.shown || g_marker.cx != m.cx || g_marker.cy != m.cy ||
                                 g_marker.w != w || g_marker.h != h;
            g_marker = m;
            LeaveCriticalSection(&g_marker_lock);
            const RECT target = {origin.x, origin.y, origin.x + w, origin.y + h};
            if (!visible || !EqualRect(&target, &placed)) {
                SetWindowPos(overlay, nullptr, target.left, target.top, w, h,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                placed = target;
                visible = true;
                InvalidateRect(overlay, nullptr, FALSE);
            } else if (changed) {
                InvalidateRect(overlay, nullptr, FALSE);
            }
        } else if (visible) {
            EnterCriticalSection(&g_marker_lock);
            g_marker.shown = false;
            LeaveCriticalSection(&g_marker_lock);
            ShowWindow(overlay, SW_HIDE);
            visible = false;
        }
        Sleep(8);
    }
    DestroyWindow(overlay);
    return 0;
}

void StartMarkerOverlay() {
    if (!GetConfig().aim_track_pointer || !GetConfig().aim_marker) {
        return;
    }
    InitializeCriticalSection(&g_marker_lock);
    HANDLE thread = CreateThread(nullptr, 0, MarkerThread, nullptr, 0, nullptr);
    if (thread) {
        CloseHandle(thread);
    }
}

bool EngineIniPath(wchar_t* out, size_t cch) {
    const DWORD len = GetModuleFileNameW(nullptr, out, static_cast<DWORD>(cch));
    wchar_t* slash = (len && len < cch) ? wcsrchr(out, L'\\') : nullptr;
    if (!slash) {
        return false;
    }
    return wcscpy_s(slash + 1, cch - (slash + 1 - out), L"mw4hook.ini") == 0;
}

// The game's top-level window (MW4Engine's output is a child of it).
BOOL CALLBACK FindTopLevel(HWND hwnd, LPARAM out) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd) && !GetWindow(hwnd, GW_OWNER)) {
        *reinterpret_cast<HWND*>(out) = hwnd;
        return FALSE;
    }
    return TRUE;
}

// The framed window's client size: mw4hook.ini [display] resolution, made
// smaller (aspect kept) when the window would not fit the work area, as
// MW4Engine does at the start.
SIZE WindowedClient(const RECT& work, DWORD style) {
    wchar_t path[MAX_PATH];
    wchar_t value[32] = L"1920x1080";
    if (EngineIniPath(path, MAX_PATH)) {
        GetPrivateProfileStringW(L"display", L"resolution", L"1920x1080", value, 32, path);
    }
    int w = 1920;
    int h = 1080;
    if (swscanf_s(value, L"%dx%d", &w, &h) != 2 || w < 640 || h < 480 || w > 16384 || h > 16384) {
        w = 1920;
        h = 1080;
    }
    RECT frame = {0, 0, 0, 0};
    AdjustWindowRect(&frame, style, FALSE);
    const int max_w = (work.right - work.left) - (frame.right - frame.left);
    const int max_h = (work.bottom - work.top) - (frame.bottom - frame.top);
    if (w > max_w || h > max_h) {
        const double scale = (std::min)(static_cast<double>(max_w) / w, static_cast<double>(max_h) / h);
        w = static_cast<int>(w * scale);
        h = static_cast<int>(h * scale);
    }
    return {w, h};
}

void ApplyWindow(bool windowed) {
    if (!g_window) {
        return;
    }
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    GetMonitorInfoW(MonitorFromWindow(g_window, MONITOR_DEFAULTTOPRIMARY), &info);
    RECT rect = info.rcMonitor;
    DWORD style = WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
    if (windowed) {
        style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE |
                WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
        const SIZE client = WindowedClient(info.rcWork, style);
        rect = {0, 0, client.cx, client.cy};
        AdjustWindowRect(&rect, style, FALSE);
        const int w = rect.right - rect.left;
        const int h = rect.bottom - rect.top;
        const int x = info.rcWork.left + ((info.rcWork.right - info.rcWork.left) - w) / 2;
        const int y = info.rcWork.top + ((info.rcWork.bottom - info.rcWork.top) - h) / 2;
        rect = {x, y, x + w, y + h};
    }
    SetWindowLongPtrA(g_window, GWL_STYLE, static_cast<LONG_PTR>(style));
    SetWindowPos(g_window, nullptr, rect.left, rect.top, rect.right - rect.left,
                 rect.bottom - rect.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE);
    Log("reforged: window -> %s %ldx%ld at %ld,%ld\n", windowed ? "framed" : "borderless",
        rect.right - rect.left, rect.bottom - rect.top, rect.left, rect.top);
}

LRESULT CALLBACK ReforgedWindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    const bool alt_enter = (msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP || msg == WM_SYSCHAR) &&
                           wparam == VK_RETURN && (lparam & (1 << 29));
    if (alt_enter) {
        if (msg == WM_SYSKEYDOWN && !(lparam & (1 << 30))) {
            Log("Alt+Enter: Windowed -> %d\n", DesiredWindowed() ? 0 : 1);
            SetWindowedMode(!DesiredWindowed());
        }
        return 0;  // GameOS' own toggle must not run
    }
    return CallWindowProcA(g_prev_proc, hwnd, msg, wparam, lparam);
}

}  // namespace

bool Reforged() {
    static int loaded = -1;
    if (loaded < 0) {
        loaded = GetModuleHandleW(L"mw4hook.dll") ? 1 : 0;
    }
    return loaded == 1;
}

bool ReforgedWindowedSetting() {
    wchar_t path[MAX_PATH];
    wchar_t mode[32] = {};
    if (EngineIniPath(path, MAX_PATH)) {
        GetPrivateProfileStringW(L"display", L"mode", L"borderless", mode, 32, path);
    }
    return _wcsicmp(mode, L"windowed") == 0;
}

void ReforgedSetWindowed(bool windowed) {
    wchar_t path[MAX_PATH];
    if (EngineIniPath(path, MAX_PATH)) {
        WritePrivateProfileStringW(L"display", L"mode", windowed ? L"windowed" : L"borderless", path);
    }
    ApplyWindow(windowed);
}

// Retried until MW4Engine has created the game window. Returns true when done.
bool InstallReforgedWindow() {
    if (!Reforged() || !GetConfig().window_enabled) {
        return true;
    }
    HWND found = nullptr;
    EnumWindows(FindTopLevel, reinterpret_cast<LPARAM>(&found));
    if (!found) {
        return false;
    }
    g_window = found;
    g_prev_proc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrA(found, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&ReforgedWindowProc)));
    Log("reforged: game window %p subclassed for Alt+Enter (mode %s)\n", found,
        ReforgedWindowedSetting() ? "windowed" : "borderless");
    StartMarkerOverlay();
    return true;
}

}  // namespace mw4hook
