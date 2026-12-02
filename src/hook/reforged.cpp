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

// --- Reforged files: upscaled movies (#52) and HD maps ---------------------
//
// mw4patch-reforged\ holds files that replace the game's own under Reforged
// only; the stock files are never changed:
//   movies\<name>      the movies, MPEG-1 at the upscaled size with the
//                      original's sound (tools/hdmovies/reforged.py). MW4Engine
//                      plays the movies itself (pl_mpeg) and opens
//                      'Content\Movies\<name>' with its own CreateFile
//                      imports; our DirectShow hooks (movies.cpp) never see it.
//   maps\<name>.mw4    the HD Map Pack's map archives (Cyber Lord), read in
//                      place of 'Resource\Maps\<name>.mw4'.
// The CreateFileA/W imports of MW4Engine and of the game are pointed here
// when a replacement exists.
using CreateFileA_t = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
CreateFileA_t g_engine_create_a = nullptr;
CreateFileW_t g_engine_create_w = nullptr;
CreateFileA_t g_exe_create_a = nullptr;
CreateFileW_t g_exe_create_w = nullptr;
wchar_t g_reforged_dir[MAX_PATH] = {};  // <game>\mw4patch-reforged\

// The file name after the last "<folder>\" in |path|, or null.
const wchar_t* AfterFolder(const wchar_t* path, const wchar_t* folder) {
    const size_t n = wcslen(folder);
    const wchar_t* name = nullptr;
    for (const wchar_t* p = path; *p; ++p) {
        if (_wcsnicmp(p, folder, n) == 0 && (p[n] == L'\\' || p[n] == L'/') &&
            (p == path || p[-1] == L'\\' || p[-1] == L'/')) {
            name = p + n + 1;
        }
    }
    if (!name || !*name || wcschr(name, L'\\') || wcschr(name, L'/')) {
        return nullptr;
    }
    return name;
}

// The Reforged replacement of a game file, if there is one.
bool ReforgedFile(const wchar_t* path, wchar_t* out, size_t cch) {
    if (!path || !g_reforged_dir[0]) {
        return false;
    }
    const wchar_t* sub = L"movies";
    const wchar_t* name = AfterFolder(path, L"movies");
    if (!name) {
        name = AfterFolder(path, L"maps");
        const size_t len = name ? wcslen(name) : 0;
        if (len < 5 || _wcsicmp(name + len - 4, L".mw4") != 0) {
            return false;
        }
        sub = L"maps";
    }
    if (swprintf_s(out, cch, L"%ls%ls\\%ls", g_reforged_dir, sub, name) < 0) {
        return false;
    }
    return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
}

void LogRedirect(const char* who, const wchar_t* from, const wchar_t* to) {
    static volatile LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 64) {
        Log("reforged: %s opens %ls -> %ls\n", who, from, to);
    }
}

HANDLE OpenRedirectedW(const char* who, CreateFileW_t real, LPCWSTR path, DWORD access, DWORD share,
                       LPSECURITY_ATTRIBUTES sa, DWORD disposition, DWORD flags, HANDLE templ) {
    wchar_t hd[MAX_PATH];
    if (disposition == OPEN_EXISTING && !(access & GENERIC_WRITE) && ReforgedFile(path, hd, MAX_PATH)) {
        LogRedirect(who, path, hd);
        return real(hd, access, share, sa, disposition, flags, templ);
    }
    return real(path, access, share, sa, disposition, flags, templ);
}

HANDLE OpenRedirectedA(const char* who, CreateFileA_t real_a, CreateFileW_t real_w, LPCSTR path,
                       DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                       DWORD flags, HANDLE templ) {
    wchar_t wide[MAX_PATH];
    wchar_t hd[MAX_PATH];
    if (disposition == OPEN_EXISTING && !(access & GENERIC_WRITE) && path &&
        MultiByteToWideChar(CP_ACP, 0, path, -1, wide, MAX_PATH) > 0 && ReforgedFile(wide, hd, MAX_PATH)) {
        LogRedirect(who, wide, hd);
        return real_w(hd, access, share, sa, disposition, flags, templ);
    }
    return real_a(path, access, share, sa, disposition, flags, templ);
}

HANDLE WINAPI Engine_CreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                 DWORD disposition, DWORD flags, HANDLE templ) {
    return OpenRedirectedW("MW4Engine", g_engine_create_w, path, access, share, sa, disposition, flags, templ);
}

HANDLE WINAPI Engine_CreateFileA(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                 DWORD disposition, DWORD flags, HANDLE templ) {
    return OpenRedirectedA("MW4Engine", g_engine_create_a, g_engine_create_w, path, access, share, sa,
                           disposition, flags, templ);
}

HANDLE WINAPI Exe_CreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                              DWORD disposition, DWORD flags, HANDLE templ) {
    return OpenRedirectedW("the game", g_exe_create_w, path, access, share, sa, disposition, flags, templ);
}

HANDLE WINAPI Exe_CreateFileA(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                              DWORD disposition, DWORD flags, HANDLE templ) {
    // Test aid: which .mw4 archives the game opens here (issue #64).
    if (GetConfig().debug_automation && path) {
        const size_t len = strlen(path);
        static volatile LONG seen = 0;
        if (len > 4 && _stricmp(path + len - 4, ".mw4") == 0 && InterlockedIncrement(&seen) <= 40) {
            Log("reforged: the game opens %s\n", path);
        }
    }
    return OpenRedirectedA("the game", g_exe_create_a, g_exe_create_w ? g_exe_create_w : CreateFileW, path,
                           access, share, sa, disposition, flags, templ);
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

// --- Options > Game > Reforged Graphics (the restart switch) ---------------
//
// The renderer is chosen at startup by version.dll from mw4patch.ini
// [graphics] renderer. The switch writes the setting at once; when the
// player leaves Options with OK and it differs from the renderer running,
// the game restarts itself: a helper (rundll32 running Mw4Relaunch from this
// DLL) waits for this process to end and starts MW4Mercs.exe again, and the
// game is asked to close (WM_CLOSE; ended after 10 s if it does not).

namespace {

bool GameDirFile(const wchar_t* name, wchar_t* out, size_t cch) {
    const DWORD len = GetModuleFileNameW(nullptr, out, static_cast<DWORD>(cch));
    wchar_t* slash = (len && len < cch) ? wcsrchr(out, L'\\') : nullptr;
    return slash && wcscpy_s(slash + 1, cch - (slash + 1 - out), name) == 0;
}

HWND FindGameWindow() {
    if (g_window) {
        return g_window;
    }
    if (HWND main = MainWindow()) {
        return main;
    }
    HWND found = nullptr;
    EnumWindows(FindTopLevel, reinterpret_cast<LPARAM>(&found));
    return found;
}

DWORD WINAPI CloseThread(LPVOID) {
    Sleep(500);  // let the Options screen finish (it returns to the main menu)
    if (HWND hwnd = FindGameWindow()) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    Sleep(10000);
    Log("reforged: the game did not close; ending it for the restart\n");
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

}  // namespace

bool ReforgedInstalled() {
    wchar_t path[MAX_PATH];
    return GameDirFile(L"mw4hook.dll", path, MAX_PATH) &&
           GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

bool ReforgedSetting() {
    wchar_t path[MAX_PATH];
    wchar_t value[32] = {};
    if (GameDirFile(kIniFileName, path, MAX_PATH)) {
        GetPrivateProfileStringW(L"graphics", L"renderer", L"classic", value, 32, path);
    }
    return _wcsicmp(value, L"reforged") == 0;
}

void SetReforgedSetting(bool reforged) {
    wchar_t path[MAX_PATH];
    if (GameDirFile(kIniFileName, path, MAX_PATH)) {
        WritePrivateProfileStringW(L"graphics", L"renderer", reforged ? L"reforged" : L"classic", path);
    }
    Log("reforged: graphics setting -> %s (running %s)\n", reforged ? "reforged" : "classic",
        Reforged() ? "reforged" : "classic");
}

void RestartIfRendererChanged() {
    static bool restarting = false;
    wchar_t ini[MAX_PATH];
    if (restarting || !GameDirFile(kIniFileName, ini, MAX_PATH)) {
        return;
    }
    const bool want = ReforgedSetting();
    const wchar_t* want_name = want ? L"reforged" : L"classic";
    wchar_t tried[32] = {};
    GetPrivateProfileStringW(L"graphics", L"restarted_for", L"", tried, 32, ini);
    if (want == Reforged()) {
        if (tried[0]) {
            WritePrivateProfileStringW(L"graphics", L"restarted_for", nullptr, ini);
        }
        return;
    }
    if (want && !ReforgedInstalled()) {
        return;  // MW4Engine is not installed: Classic
    }
    if (_wcsicmp(tried, want_name) == 0) {
        // A restart for this renderer already happened and did not bring it
        // (MW4Engine failed to load?): no restart loop.
        Log("reforged: %ls graphics did not start after a restart; not restarting again\n", want_name);
        return;
    }
    WritePrivateProfileStringW(L"graphics", L"restarted_for", want_name, ini);
    wchar_t dll[MAX_PATH];
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&RestartIfRendererChanged), &self);
    wchar_t system[MAX_PATH];
    UINT n = GetSystemWow64DirectoryW(system, MAX_PATH);  // 32-bit rundll32 on 64-bit Windows
    if (n == 0 || n >= MAX_PATH) {
        n = GetSystemDirectoryW(system, MAX_PATH);
    }
    if (!self || !GetModuleFileNameW(self, dll, MAX_PATH) || n == 0 || n >= MAX_PATH) {
        Log("reforged: restart not possible (paths); the new graphics apply at the next start\n");
        return;
    }
    wchar_t exe[MAX_PATH];
    swprintf_s(exe, L"%ls\\rundll32.exe", system);
    wchar_t command[3 * MAX_PATH];
    swprintf_s(command, L"\"%ls\" \"%ls\",Mw4Relaunch %lu", exe, dll, GetCurrentProcessId());
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        Log("reforged: restart helper not started (%lu); the new graphics apply at the next start\n",
            GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    restarting = true;
    Log("reforged: restarting for %s graphics\n", ReforgedSetting() ? "Reforged" : "Classic");
    if (HANDLE thread = CreateThread(nullptr, 0, CloseThread, nullptr, 0, nullptr)) {
        CloseHandle(thread);
    }
}

// At attach (MW4Engine is loaded already; the movies and maps open later).
void InstallReforgedMovies() {
    if (!Reforged()) {
        return;
    }
    const DWORD len = GetModuleFileNameW(nullptr, g_reforged_dir, MAX_PATH);
    wchar_t* slash = (len && len < MAX_PATH) ? wcsrchr(g_reforged_dir, L'\\') : nullptr;
    if (!slash ||
        wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - g_reforged_dir), L"mw4patch-reforged\\") != 0) {
        g_reforged_dir[0] = L'\0';
        return;
    }
    if (GetFileAttributesW(g_reforged_dir) == INVALID_FILE_ATTRIBUTES) {
        Log("reforged: no mw4patch-reforged folder (upscaled movies, HD maps)\n");
        g_reforged_dir[0] = L'\0';
        return;
    }
    HMODULE engine = GetModuleHandleW(L"mw4hook.dll");
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    const bool a = PatchIatByAddress(engine, "KERNEL32.dll", kernel32,
                                     reinterpret_cast<void*>(GetProcAddress(kernel32, "CreateFileA")),
                                     reinterpret_cast<void*>(&Engine_CreateFileA),
                                     reinterpret_cast<void**>(&g_engine_create_a));
    const bool w = PatchIatByAddress(engine, "KERNEL32.dll", kernel32,
                                     reinterpret_cast<void*>(GetProcAddress(kernel32, "CreateFileW")),
                                     reinterpret_cast<void*>(&Engine_CreateFileW),
                                     reinterpret_cast<void**>(&g_engine_create_w));
    if (!g_engine_create_w) {
        g_engine_create_w = CreateFileW;  // the A redirect opens the copy by its wide name
    }
    Log("reforged: MW4Engine's file opens: CreateFileA %s, CreateFileW %s\n", a ? "ok" : "not patched",
        w ? "ok" : "not patched");
}

// The game's own CreateFile imports, once the packed image has resolved them
// (from the hook thread). Returns true when done.
bool InstallReforgedGameFiles() {
    if (!Reforged() || !g_reforged_dir[0]) {
        return true;
    }
    HMODULE exe = GetModuleHandleW(nullptr);
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    const bool a = PatchIatByAddress(exe, "KERNEL32.dll", kernel32,
                                     reinterpret_cast<void*>(GetProcAddress(kernel32, "CreateFileA")),
                                     reinterpret_cast<void*>(&Exe_CreateFileA),
                                     reinterpret_cast<void**>(&g_exe_create_a));
    if (!a) {
        return false;  // not resolved yet; retry
    }
    const bool w = PatchIatByAddress(exe, "KERNEL32.dll", kernel32,
                                     reinterpret_cast<void*>(GetProcAddress(kernel32, "CreateFileW")),
                                     reinterpret_cast<void*>(&Exe_CreateFileW),
                                     reinterpret_cast<void**>(&g_exe_create_w));
    Log("reforged: the game's file opens: CreateFileA ok, CreateFileW %s\n", w ? "ok" : "not imported");
    return true;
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

// rundll32 "<dinput.dll>",Mw4Relaunch <pid>: waits (at most 30 s) for the
// game to end, then starts MW4Mercs.exe -window from this DLL's folder.
extern "C" void CALLBACK Mw4Relaunch(HWND, HINSTANCE, LPSTR command, int) {
    const DWORD pid = strtoul(command ? command : "", nullptr, 10);
    if (HANDLE process = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr) {
        WaitForSingleObject(process, 30000);
        CloseHandle(process);
    }
    Sleep(500);
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Mw4Relaunch), &self);
    wchar_t dir[MAX_PATH];
    const DWORD len = self ? GetModuleFileNameW(self, dir, MAX_PATH) : 0;
    wchar_t* slash = (len && len < MAX_PATH) ? wcsrchr(dir, L'\\') : nullptr;
    if (!slash) {
        return;
    }
    *slash = L'\0';
    wchar_t exe[MAX_PATH];
    swprintf_s(exe, L"%ls\\MW4Mercs.exe", dir);
    wchar_t line[MAX_PATH + 16];
    swprintf_s(line, L"\"%ls\" -window", exe);
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(exe, line, nullptr, nullptr, FALSE, 0, nullptr, dir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}
