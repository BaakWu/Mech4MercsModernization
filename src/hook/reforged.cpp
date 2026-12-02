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
#include "hook.h"

#include <algorithm>
#include <cwchar>

namespace mw4hook {
namespace {

HWND g_window = nullptr;
WNDPROC g_prev_proc = nullptr;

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
    return true;
}

}  // namespace mw4hook
