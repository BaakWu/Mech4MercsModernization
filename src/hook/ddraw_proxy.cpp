// ddraw.dll proxy: scale the windowed picture to the window size.
//
// In windowed mode the window's client area is the selected resolution
// (window.cpp), while the game renders at its own size: 800x600 for the 2002
// shell (menus, MechLab, movies, the in-mission options overlay) and the
// selected size in missions. This proxy patches the real DirectDraw surface
// vtable; when the present (a Blt onto the primary surface) does not match
// the client area, the picture is drawn scaled into the client with its
// aspect ratio kept and black bars where it does not fill. Mission frames
// already match and pass through unchanged.
//
// A window that is not entirely on the main monitor (the only area the
// primary surface covers) is presented through the window's DC instead.
//
// Direct3D 7 fixes (see docs/HOOK.md): a failing device Clear made GameOS
// rebuild its whole display setup every frame; a 32-bit depth-buffer request
// in a layout current drivers reject made it fall back to 16-bit depth.
//
// The scaled viewport is exported (Mw4FrontendViewport) while the shell is
// shown, so the dinput proxy can map the cursor to match.
//
// Development only ([debug] automation=1): mw4hook-shot.req captures the
// presented frame to a BMP.
//
// This is a runtime hook only. The game executable on disk is not modified.
#include <windows.h>

#include <ddraw.h>
#include <d3d.h>
#include <tlhelp32.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <vector>

#include "d3d_census.h"
#include "d3d11_backend.h"

namespace mw4scale {
// menu_scaler.cpp: separable Lanczos-3, 32-bit pixels.
bool ScaleLanczos(const unsigned char* src, int src_pitch, int sw, int sh, unsigned char* dst,
                  int dst_pitch, int dw, int dh);
}  // namespace mw4scale
namespace mw4movie {
bool Present(unsigned char* dst, int w, int h, const RECT& content, const unsigned char* frame,
             int frame_pitch, bool full);  // hdmovie.cpp
}
#include <cstring>

namespace {

HMODULE g_real_ddraw = nullptr;
HANDLE g_log = INVALID_HANDLE_VALUE;
bool g_stretch_enabled = true;
bool g_filter_lanczos = true;  // [frontend] filter=lanczos (default) | halftone
bool g_native_res = true;      // [frontend] native_res: shell at N x resolution (#172)
bool g_sharp_text = false;
bool g_smooth_icons = false;
bool g_capture_enabled = false;
bool g_clear_fix = true;
bool g_zbuffer_fix = true;
bool g_depth_fix = true;
bool g_resolution_hack = true;
bool g_d3d_limit_removed = false;
bool g_d3d_trace = false;
bool g_d3d_census = false;  // [debug] d3d_census=1, issue #70 (d3d_census.cpp)
// [graphics] backend=d3d11 (issue #70): DirectDraw / Direct3D 7 are served by
// the Direct3D 11 backend (d3d11_backend.cpp) instead of the system DLL.
bool g_backend_d3d11 = false;
// Trace counters: DP, DIP, DPVB, DIPVB, skipped, devices created.
volatile LONG g_draw_counts[6] = {};
int g_tex_queue_count = 0;
void InspectQueuedTextures();
LONG g_frame_draw = 0;  // draw index within the current frame (reset at present)
int g_probe_state = 0;  // 0 idle, 1 armed (waiting for frame start), 2 probing, 3 done
LONG g_probe_x = 0, g_probe_y = 0;
DWORD g_probe_last = 0xFFFFFFFF;

void Log(const char* fmt, ...) {
    if (g_log == INVALID_HANDLE_VALUE) {
        return;
    }
    char buffer[1024];
    va_list args;
    va_start(args, fmt);
    int n = _vsnprintf_s(buffer, sizeof(buffer), _TRUNCATE, fmt, args);
    va_end(args);
    if (n <= 0) {
        return;
    }
    DWORD written = 0;
    WriteFile(g_log, buffer, static_cast<DWORD>(n), &written, nullptr);
}

bool GameDirFile(const wchar_t* leaf, wchar_t* out, size_t cch) {
    if (!out || cch < 2 || !leaf) {
        return false;
    }
    const DWORD len = GetModuleFileNameW(nullptr, out, static_cast<DWORD>(cch));
    wchar_t* slash = (len > 0 && len < cch) ? wcsrchr(out, L'\\') : nullptr;
    if (!slash) {
        out[0] = L'\0';
        return false;
    }
    const size_t dir = static_cast<size_t>(slash - out) + 1;
    const size_t n = wcslen(leaf);
    if (dir + n >= cch) {
        out[0] = L'\0';
        return false;
    }
    memcpy(slash + 1, leaf, (n + 1) * sizeof(wchar_t));
    return true;
}

HMODULE LoadSystemLibrary(const wchar_t* name) {
    wchar_t path[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 32) {
        return nullptr;
    }
    const size_t dir = wcslen(path);
    if (dir + 1 + wcslen(name) >= MAX_PATH) {
        return nullptr;
    }
    path[dir] = L'\\';
    memcpy(path + dir + 1, name, (wcslen(name) + 1) * sizeof(wchar_t));
    return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

// Legacy Direct3D 7 refuses a render target wider or taller than 2048
// (d3dim700.dll: "mov eax,800h; cmp; ja"). It is an artificial runtime
// check, not a hardware limit. Patch the immediate to -1 in memory; no
// system file is changed. The display list only offers >2048 sizes when this
// succeeded (Mw4D3DLimitRemoved, used by display.cpp). Issue #38.
void PatchD3DimLimit() {
    if (!g_resolution_hack) {
        Log("d3dim: resolution hack off\n");
        return;
    }
    HMODULE d3dim = LoadSystemLibrary(L"d3dim700.dll");
    if (!d3dim) {
        Log("d3dim: load failed (%lu)\n", GetLastError());
        return;
    }
    auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(d3dim);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        Log("d3dim: bad header\n");
        return;
    }
    auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS>(
        reinterpret_cast<unsigned char*>(d3dim) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        Log("d3dim: bad NT header\n");
        return;
    }
    const unsigned char* base =
        reinterpret_cast<const unsigned char*>(d3dim) + nt->OptionalHeader.BaseOfCode;
    const size_t size = nt->OptionalHeader.SizeOfCode;
    const unsigned char wanted[] = {0xB8, 0x00, 0x08, 0x00, 0x00, 0x39};
    int patched = 0;
    for (size_t i = 0; i + sizeof(wanted) <= size; ++i) {
        if (memcmp(base + i, wanted, sizeof(wanted)) == 0) {
            DWORD old = 0;
            void* immediate = const_cast<unsigned char*>(base + i + 1);
            if (VirtualProtect(immediate, 4, PAGE_EXECUTE_READWRITE, &old)) {
                *static_cast<DWORD*>(immediate) = 0xFFFFFFFFu;
                VirtualProtect(immediate, 4, old, &old);
                ++patched;
                Log("d3dim: 2048 check removed at %p\n", immediate);
            }
            i += sizeof(wanted) - 1;
        }
    }
    g_d3d_limit_removed = patched > 0;
    if (!patched) {
        Log("d3dim: 2048 check not found\n");
    } else {
        Log("d3dim: %d check(s) removed\n", patched);
    }
}

void LoadConfig() {
    wchar_t path[MAX_PATH];
    if (!GameDirFile(L"mw4hook.ini", path, MAX_PATH)) {
        return;
    }
    g_stretch_enabled =
        GetPrivateProfileIntW(L"frontend", L"stretch", 1, path) != 0;
    wchar_t filter[32] = {};
    GetPrivateProfileStringW(L"frontend", L"filter", L"lanczos", filter, 32, path);
    g_filter_lanczos = _wcsicmp(filter, L"halftone") != 0;
    g_native_res = GetPrivateProfileIntW(L"frontend", L"native_res", 1, path) != 0;
    g_sharp_text = GetPrivateProfileIntW(L"frontend", L"sharp_text", 0, path) != 0;
    g_smooth_icons = GetPrivateProfileIntW(L"frontend", L"smooth_icons", 0, path) != 0;
    g_capture_enabled =
        GetPrivateProfileIntW(L"debug", L"automation", 0, path) != 0;
    g_clear_fix = GetPrivateProfileIntW(L"display", L"clear_fix", 1, path) != 0;
    g_zbuffer_fix = GetPrivateProfileIntW(L"display", L"zbuffer_fix", 1, path) != 0;
    g_depth_fix = GetPrivateProfileIntW(L"display", L"depth_fix", 1, path) != 0;
    g_resolution_hack = GetPrivateProfileIntW(L"display", L"resolution_hack", 1, path) != 0;
    g_d3d_trace = GetPrivateProfileIntW(L"debug", L"d3d_trace", 0, path) != 0;
    g_d3d_census = GetPrivateProfileIntW(L"debug", L"d3d_census", 0, path) != 0;
    wchar_t backend[32] = {};
    GetPrivateProfileStringW(L"graphics", L"backend", L"d3d7", backend, 32, path);
    g_backend_d3d11 = _wcsicmp(backend, L"d3d11") == 0;
    {
        // Only the game itself gets the Direct3D 11 backend. Other programs
        // in the game folder load this proxy too: autoconfig_MERCS.exe, which
        // the game starts and waits for on a first launch, hung without a
        // window on the backend (3.0.0, software-device probe), so the game
        // never opened. They get the system DirectDraw unchanged.
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const wchar_t* base = (n > 0 && n < MAX_PATH) ? wcsrchr(exe, L'\\') : nullptr;
        if (!base || _wcsicmp(base + 1, L"MW4Mercs.exe") != 0) {
            g_backend_d3d11 = false;
        }
    }
    if (GetPrivateProfileIntW(L"log", L"enabled", 1, path) == 0) {
        return;
    }

    wchar_t dir[MAX_PATH];
    if (!GameDirFile(L"mw4hook-logs", dir, MAX_PATH)) {
        return;
    }
    CreateDirectoryW(dir, nullptr);
    if (swprintf_s(path, MAX_PATH, L"%s\\mw4hook-ddraw-%lu.log", dir,
                   GetCurrentProcessId()) <= 0) {
        return;
    }
    g_log = CreateFileW(path, FILE_APPEND_DATA,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

FARPROC Resolve(const char* name) {
    if (!g_real_ddraw) {
        g_real_ddraw = LoadSystemLibrary(L"ddraw.dll");
        Log("real ddraw: %p\n", g_real_ddraw);
    }
    if (!g_real_ddraw) {
        return nullptr;
    }
    return GetProcAddress(g_real_ddraw, name);
}

using Blt_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, LPRECT,
                               IDirectDrawSurface7*, LPRECT, DWORD,
                               LPDDBLTFX);
using CreateSurface_t = HRESULT(WINAPI*)(IDirectDraw7*, DDSURFACEDESC2*,
                                         IDirectDrawSurface7**, IUnknown*);
using GetGDISurface_t = HRESULT(WINAPI*)(IDirectDraw7*,
                                         IDirectDrawSurface7**);
using DirectDrawCreate_t = HRESULT(WINAPI*)(GUID*, IDirectDraw**, IUnknown*);
using DirectDrawCreateEx_t = HRESULT(WINAPI*)(GUID*, void**, REFIID, IUnknown*);
using QueryInterface_t = HRESULT(WINAPI*)(void*, REFIID, void**);
using GetAttachedSurface_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, DDSCAPS2*,
                                              IDirectDrawSurface7**);

Blt_t g_original_blt = nullptr;
CreateSurface_t g_original_create_surface = nullptr;
GetGDISurface_t g_original_get_gdi_surface = nullptr;
QueryInterface_t g_original_surface_qi = nullptr;
GetAttachedSurface_t g_original_get_attached = nullptr;

void* g_original_dd_vtable[30] = {};
void** g_surface_vtables[8] = {};
int g_surface_vtable_count = 0;

HRESULT WINAPI Hook_Blt(IDirectDrawSurface7* self, LPRECT dest_rect,
                        IDirectDrawSurface7* src, LPRECT src_rect, DWORD flags,
                        LPDDBLTFX fx);
HRESULT WINAPI Hook_BltInner(IDirectDrawSurface7* self, LPRECT dest_rect,
                             IDirectDrawSurface7* src, LPRECT src_rect, DWORD flags,
                             LPDDBLTFX fx);
using Flip_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, IDirectDrawSurface7*, DWORD);
Flip_t g_original_flip = nullptr;
HRESULT WINAPI Hook_Flip(IDirectDrawSurface7* self, IDirectDrawSurface7* target, DWORD flags);
bool g_last_blt_stretched = false;
RECT g_last_stretch_src = {};
RECT g_last_stretch_view = {};

// Largest rectangle with the content's aspect ratio centered in width x
// height (the whole area when the aspect already matches within a pixel or
// two).
RECT FitAspect(int width, int height, int content_w, int content_h) {
    int view_w = width;
    int view_h = height;
    if (static_cast<long long>(width) * content_h > static_cast<long long>(height) * content_w) {
        view_w = MulDiv(height, content_w, content_h);
    } else {
        view_h = MulDiv(width, content_h, content_w);
    }
    if (width - view_w <= 2) {
        view_w = width;
    }
    if (height - view_h <= 2) {
        view_h = height;
    }
    const int x = (width - view_w) / 2;
    const int y = (height - view_h) / 2;
    return {x, y, x + view_w, y + view_h};
}

// The dinput proxy knows whether the game is showing its 800x600 shell (it
// sees every gos_SetScreenMode request). 1 = shell, 0 = mission, -1 = unknown
// (then the black-border heuristic decides).
int ShellModeFromHook() {
    using ShellMode_t = int(WINAPI*)();
    static ShellMode_t fn = nullptr;
    static bool searched = false;
    if (!searched) {
        wchar_t path[MAX_PATH];
        if (GameDirFile(L"dinput.dll", path, MAX_PATH)) {
            HMODULE hook = GetModuleHandleW(path);
            if (hook) {
                searched = true;
                fn = reinterpret_cast<ShellMode_t>(GetProcAddress(hook, "Mw4ShellMode"));
            }
        }
    }
    return fn ? fn() : -1;
}


// Mouse aim-point marker (issue #15). The dinput proxy knows where the aim
// point is relative to the torso (Mw4AimMarker); the cockpit view's
// projection turns that angle into a position on the frame. -1 = marker
// off, 0 = nothing to draw, 1 = draw.
int AimMarkerFromHook(float* yaw, float* pitch) {
    using AimMarker_t = int(WINAPI*)(float*, float*);
    static AimMarker_t fn = nullptr;
    static bool searched = false;
    if (!searched) {
        wchar_t path[MAX_PATH];
        if (GameDirFile(L"dinput.dll", path, MAX_PATH)) {
            HMODULE hook = GetModuleHandleW(path);
            if (hook) {
                searched = true;
                fn = reinterpret_cast<AimMarker_t>(GetProcAddress(hook, "Mw4AimMarker"));
            }
        }
    }
    return fn ? fn(yaw, pitch) : -1;
}

// Cockpit view projection: a direction `angle` off the view centre lands at
// half_size * scale * tan(angle) pixels from the centre. GameOS transforms
// vertices itself (Direct3D's projection is unused), so these were measured
// in a mission from frames a known torso twist / pitch apart (3.1c, 4:3
// modes: 4 degrees = 72 px horizontally and 62 px vertically at 1024x768;
// about 53 degrees horizontal field of view). The zoom view is a separate
// inset; the main view does not change with it.
constexpr float kViewScaleX = 2.02f;
constexpr float kViewScaleY = 2.32f;

// Where the aim marker goes on a frame whose picture is |area| (issue #15):
// a ring around the aim point and, while the aim point is away from the
// reticle (issue #23), a line from the reticle (the view centre) to the
// ring's edge. False when there is nothing to draw.
bool ComputeAimMarker(const RECT& area, mw4ddraw::AimGeometry* g) {
    float yaw = 0.0f;
    float pitch = 0.0f;
    if (AimMarkerFromHook(&yaw, &pitch) != 1) {
        return false;
    }
    const int w = area.right - area.left;
    const int h = area.bottom - area.top;
    if (w <= 0 || h <= 0) {
        return false;
    }
    // Yaw + = left of the torso aim; pitch + = below it (the torso's pitch
    // grows downward).
    const float clamp_angle = 1.4f;
    yaw = yaw > clamp_angle ? clamp_angle : (yaw < -clamp_angle ? -clamp_angle : yaw);
    pitch = pitch > clamp_angle ? clamp_angle : (pitch < -clamp_angle ? -clamp_angle : pitch);
    g->area = area;
    g->cx = area.left + w / 2 - static_cast<int>(w * 0.5f * kViewScaleX * std::tan(yaw));
    g->cy = area.top + h / 2 + static_cast<int>(h * 0.5f * kViewScaleY * std::tan(pitch));
    const int unit = h >= 900 ? 2 : 1;
    g->radius = unit == 2 ? 5 : 3;  // a third of the original 8 * unit
    // Line and ring strokes: half the original unit + 1, with a 1-pixel dark
    // outline around each.
    g->thick = (unit + 1) / 2 > 0 ? (unit + 1) / 2 : 1;
    g->rx = area.left + w / 2;
    g->ry = area.top + h / 2;
    const float dx = static_cast<float>(g->cx - g->rx);
    const float dy = static_cast<float>(g->cy - g->ry);
    const float dist = std::sqrt(dx * dx + dy * dy);
    g->line = dist > g->radius * 1.5f;
    g->ex = g->cx;
    g->ey = g->cy;
    if (g->line) {
        g->ex = g->cx - static_cast<int>(std::lround(dx / dist * g->radius));
        g->ey = g->cy - static_cast<int>(std::lround(dy / dist * g->radius));
    }
    // A ring: small squares along the circle, enough that they touch.
    for (int k = 0; k < mw4ddraw::AimGeometry::kDots; ++k) {
        const float a = 6.2831853f * k / mw4ddraw::AimGeometry::kDots;
        const int x = g->cx + static_cast<int>(std::lround(g->radius * std::cos(a))) - g->thick / 2;
        const int y = g->cy + static_cast<int>(std::lround(g->radius * std::sin(a))) - g->thick / 2;
        g->dots[k] = {x, y, x + g->thick, y + g->thick};
    }
    return true;
}

// Draws the aim marker on the finished frame before it is presented: a
// green ring with a 1-pixel dark outline for contrast, scaled with the frame
// height, shown all the time in aim mode; and a green line from the reticle
// to the ring while the torso is still turning toward it.
void DrawAimMarker(IDirectDrawSurface7* frame, const RECT* frame_rect,
                   HRESULT(WINAPI* blt)(IDirectDrawSurface7*, LPRECT, IDirectDrawSurface7*,
                                        LPRECT, DWORD, LPDDBLTFX)) {
    DDSURFACEDESC2 desc{};
    desc.dwSize = sizeof(desc);
    if (FAILED(frame->GetSurfaceDesc(&desc))) {
        return;
    }
    const RECT area = frame_rect ? *frame_rect
                                 : RECT{0, 0, static_cast<LONG>(desc.dwWidth),
                                        static_cast<LONG>(desc.dwHeight)};
    mw4ddraw::AimGeometry g;
    if (!ComputeAimMarker(area, &g)) {
        return;
    }
    auto color = [&](DWORD rgb) -> DWORD {
        const DDPIXELFORMAT& pf = desc.ddpfPixelFormat;
        if (pf.dwRGBBitCount == 16) {
            const DWORD r = (rgb >> 16) & 0xFF, gg = (rgb >> 8) & 0xFF, b = rgb & 0xFF;
            return pf.dwGBitMask == 0x07E0 ? ((r >> 3) << 11) | ((gg >> 2) << 5) | (b >> 3)
                                           : ((r >> 3) << 10) | ((gg >> 3) << 5) | (b >> 3);
        }
        return rgb;
    };
    // The line: one GDI line, a dark outline pen first and the green pen on
    // top.
    if (g.line) {
        HDC dc = nullptr;
        if (SUCCEEDED(frame->GetDC(&dc)) && dc) {
            const int save = SaveDC(dc);
            IntersectClipRect(dc, area.left, area.top, area.right, area.bottom);
            for (int pass = 0; pass < 2; ++pass) {
                HPEN pen = CreatePen(PS_SOLID, pass == 0 ? g.thick + 2 : g.thick,
                                     pass == 0 ? RGB(0x10, 0x10, 0x10) : RGB(0x40, 0xFF, 0x40));
                HGDIOBJ old = SelectObject(dc, pen);
                MoveToEx(dc, g.rx, g.ry, nullptr);
                LineTo(dc, g.ex, g.ey);
                SelectObject(dc, old);
                DeleteObject(pen);
            }
            RestoreDC(dc, save);
            frame->ReleaseDC(dc);
        }
    }
    DDBLTFX fx{};
    fx.dwSize = sizeof(fx);
    for (int pass = 0; pass < 2; ++pass) {
        // A dark outline first, then the green ring on top.
        fx.dwFillColor = color(pass == 0 ? mw4ddraw::AimGeometry::kOutline
                                         : mw4ddraw::AimGeometry::kGreen);
        for (RECT dot : g.dots) {
            if (pass == 0) {
                InflateRect(&dot, 1, 1);
            }
            RECT clipped{};
            if (IntersectRect(&clipped, &dot, &area)) {
                blt(frame, &clipped, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
            }
        }
    }
}

// Shared with the dinput proxy (cursor mapping) through Mw4FrontendViewport.
CRITICAL_SECTION g_view_lock;
RECT g_view = {};
SIZE g_view_content = {};  // size of the scaled picture (render pixels)
DWORD g_view_time = 0;

void PublishFrontendView(const RECT& view, int content_w, int content_h) {
    EnterCriticalSection(&g_view_lock);
    g_view = view;
    g_view_content = {content_w, content_h};
    g_view_time = GetTickCount();
    LeaveCriticalSection(&g_view_lock);
}
HRESULT WINAPI Hook_SurfaceQueryInterface(void* self, REFIID iid, void** out);
HRESULT WINAPI Hook_GetAttachedSurface(IDirectDrawSurface7* self,
                                       DDSCAPS2* caps,
                                       IDirectDrawSurface7** out);



void PatchSurfaceVtable(IDirectDrawSurface7* surface) {
    if (!surface) {
        return;
    }
    auto* vtable = *reinterpret_cast<void***>(surface);
    if (!vtable) {
        return;
    }
    for (int i = 0; i < g_surface_vtable_count; ++i) {
        if (g_surface_vtables[i] == vtable) {
            return;
        }
    }
    if (g_surface_vtable_count >= 8) {
        return;
    }

    void* original[44] = {};
    memcpy(original, vtable, sizeof(original));
    if (!g_original_blt) {
        g_original_blt = reinterpret_cast<Blt_t>(original[5]);
    }
    if (!g_original_surface_qi) {
        g_original_surface_qi = reinterpret_cast<QueryInterface_t>(original[0]);
    }
    if (!g_original_flip) {
        g_original_flip = reinterpret_cast<Flip_t>(original[11]);
    }
    if (!g_original_get_attached) {
        g_original_get_attached =
            reinterpret_cast<GetAttachedSurface_t>(original[12]);
    }

    void* patched[44] = {};
    memcpy(patched, original, sizeof(patched));
    patched[0] = reinterpret_cast<void*>(&Hook_SurfaceQueryInterface);
    patched[5] = reinterpret_cast<void*>(&Hook_Blt);
    patched[11] = reinterpret_cast<void*>(&Hook_Flip);
    patched[12] = reinterpret_cast<void*>(&Hook_GetAttachedSurface);

    DWORD old_protect = 0;
    if (!VirtualProtect(vtable, sizeof(patched), PAGE_READWRITE, &old_protect)) {
        return;
    }
    memcpy(vtable, patched, sizeof(patched));
    VirtualProtect(vtable, sizeof(patched), old_protect, &old_protect);
    g_surface_vtables[g_surface_vtable_count++] = vtable;
}

HRESULT WINAPI Hook_SurfaceQueryInterface(void* self, REFIID iid, void** out) {
    HRESULT result = g_original_surface_qi(self, iid, out);
    mw4census::NoteQueryInterface("DirectDrawSurface7", iid);
    if (SUCCEEDED(result) && out && *out) {
        PatchSurfaceVtable(reinterpret_cast<IDirectDrawSurface7*>(*out));
    }
    if (g_d3d_census && SUCCEEDED(result) && out && *out) {
        // After this hook's own slots, so the census counts the game's calls
        // to them too.
        static const GUID kIID_Gamma = {0x69C11C3E, 0xB46B, 0x11D1,
                                        {0xAD, 0x7A, 0x00, 0xC0, 0x4F, 0xC2, 0x9B, 0x4E}};
        static const GUID kIID_Surface7 = {0x06675a80, 0x3b9b, 0x11d2,
                                           {0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b}};
        static const GUID kIID_Surface1 = {0x6C14DB81, 0xA733, 0x11CE,
                                           {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
        static const GUID kIID_Surface2 = {0x57805885, 0x6eec, 0x11cf,
                                           {0x94, 0x41, 0xa8, 0x23, 0x03, 0xc1, 0x0e, 0x27}};
        if (IsEqualGUID(iid, kIID_Gamma)) {
            mw4census::Interface(mw4census::Kind::GammaControl, *out);
        } else if (IsEqualGUID(iid, kIID_Surface7)) {
            mw4census::Interface(mw4census::Kind::Surface7, *out);
        } else if (IsEqualGUID(iid, kIID_Surface1)) {
            mw4census::Interface(mw4census::Kind::Surface1, *out);
        } else if (IsEqualGUID(iid, kIID_Surface2)) {
            mw4census::Interface(mw4census::Kind::Surface2, *out);
        }
    }
    return result;
}

HRESULT WINAPI Hook_GetAttachedSurface(IDirectDrawSurface7* self,
                                       DDSCAPS2* caps,
                                       IDirectDrawSurface7** out) {
    HRESULT result = g_original_get_attached(self, caps, out);
    if (SUCCEEDED(result) && out && *out) {
        PatchSurfaceVtable(*out);
        mw4census::Interface(mw4census::Kind::Surface7, *out);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Development-only frame capture. The test automation writes the output file
// name into mw4hook-shot.req; the next presented frame is saved as a BMP of
// exactly what reaches the window (after the frontend scaler). Polled at most
// every 200 ms, so it costs nothing measurable when unused.
// ---------------------------------------------------------------------------

bool GameDirPath(const wchar_t* name, wchar_t* out, size_t cch) {
    return GameDirFile(name, out, cch);
}

bool TakeShotRequest(wchar_t* out_path, size_t cch) {
    static DWORD last_check = 0;
    DWORD now = GetTickCount();
    if (now - last_check < 200) {
        return false;
    }
    last_check = now;
    wchar_t req[MAX_PATH];
    if (!GameDirPath(L"mw4hook-shot.req", req, MAX_PATH)) {
        return false;
    }
    HANDLE file = CreateFileW(req, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    char name[MAX_PATH] = {};
    DWORD read = 0;
    ReadFile(file, name, MAX_PATH - 1, &read, nullptr);
    CloseHandle(file);
    DeleteFileW(req);
    name[read] = '\0';
    for (DWORD i = 0; i < read; ++i) {
        if (name[i] == '\r' || name[i] == '\n') {
            name[i] = '\0';
        }
    }
    wchar_t wide[MAX_PATH] = {};
    const int wlen = MultiByteToWideChar(CP_ACP, 0, name, -1, wide, MAX_PATH);
    if (wlen <= 0) {
        return false;
    }
    if (wcschr(wide, L'\\') || wcschr(wide, L'/')) {
        wcsncpy_s(out_path, cch, wide, _TRUNCATE);
        return true;
    }
    return GameDirPath(wide, out_path, cch);
}

// Writes what the window shows: a client-sized black canvas with |src_rect|
// of the presented surface drawn at |dest| (client coordinates). Anything the
// game does not cover stays black, exactly as on screen.
void WriteShot(const wchar_t* path, HDC src_dc, int width, int height,
               const RECT& src_rect, const RECT& dest) {
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = height;  // bottom-up, as BMP expects
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 24;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC mem = CreateCompatibleDC(src_dc);
    HBITMAP dib = CreateDIBSection(mem, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib) {
        DeleteDC(mem);
        return;
    }
    HGDIOBJ old = SelectObject(mem, dib);
    RECT all = {0, 0, width, height};
    FillRect(mem, &all, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
    if (dest.right - dest.left == src_rect.right - src_rect.left &&
        dest.bottom - dest.top == src_rect.bottom - src_rect.top) {
        BitBlt(mem, dest.left, dest.top, dest.right - dest.left, dest.bottom - dest.top, src_dc,
               src_rect.left, src_rect.top, SRCCOPY);
    } else {
        SetStretchBltMode(mem, HALFTONE);
        StretchBlt(mem, dest.left, dest.top, dest.right - dest.left, dest.bottom - dest.top,
                   src_dc, src_rect.left, src_rect.top,
                   src_rect.right - src_rect.left, src_rect.bottom - src_rect.top, SRCCOPY);
    }
    GdiFlush();
    const DWORD stride = ((width * 3 + 3) & ~3u);
    const DWORD image = stride * height;
    BITMAPFILEHEADER header{};
    header.bfType = 0x4D42;
    header.bfOffBits = sizeof(header) + sizeof(info.bmiHeader);
    header.bfSize = header.bfOffBits + image;
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(file, &header, sizeof(header), &written, nullptr);
        WriteFile(file, &info.bmiHeader, sizeof(info.bmiHeader), &written, nullptr);
        WriteFile(file, bits, image, &written, nullptr);
        CloseHandle(file);
        Log("shot: %ls (%dx%d)\n", path, width, height);
    }
    SelectObject(mem, old);
    DeleteObject(dib);
    DeleteDC(mem);
}

bool LastLanczosFrame(HDC* dc, int* w, int* h);

void MaybeCaptureFrame(IDirectDrawSurface7* self, IDirectDrawSurface7* src,
                       LPRECT src_rect, LPRECT dest_rect,
                       const RECT* stretched_from) {
    static wchar_t pending[MAX_PATH] = {};
    if (!src || !dest_rect) {
        return;
    }
    if (!pending[0] && !TakeShotRequest(pending, MAX_PATH)) {
        return;
    }
    // Only the present (a blit onto the primary surface) is the frame.
    DDSCAPS2 caps{};
    if (FAILED(self->GetCaps(&caps)) || !(caps.dwCaps & DDSCAPS_PRIMARYSURFACE)) {
        return;
    }
    wchar_t path[MAX_PATH];
    wcscpy_s(path, pending);
    pending[0] = L'\0';
    HDC dc = nullptr;
    if (FAILED(src->GetDC(&dc))) {
        Log("shot: GetDC failed\n");
        return;
    }
    RECT from{};
    if (stretched_from) {
        from = *stretched_from;
    } else if (src_rect) {
        from = *src_rect;
    } else {
        DDSURFACEDESC2 desc{};
        desc.dwSize = sizeof(desc);
        src->GetSurfaceDesc(&desc);
        from = {0, 0, static_cast<LONG>(desc.dwWidth), static_cast<LONG>(desc.dwHeight)};
    }
    // "<name>.raw.bmp": the render target itself, 1:1, before any scaling
    // (for comparing the Direct3D 7 and Direct3D 11 paths, issue #70).
    const size_t path_len = wcslen(path);
    if (path_len > 8 && _wcsicmp(path + path_len - 8, L".raw.bmp") == 0) {
        RECT raw = src_rect ? *src_rect : from;
        if (!src_rect) {
            DDSURFACEDESC2 desc{};
            desc.dwSize = sizeof(desc);
            src->GetSurfaceDesc(&desc);
            raw = {0, 0, static_cast<LONG>(desc.dwWidth), static_cast<LONG>(desc.dwHeight)};
        }
        const int rw = raw.right - raw.left;
        const int rh = raw.bottom - raw.top;
        WriteShot(path, dc, rw, rh, raw, RECT{0, 0, rw, rh});
        src->ReleaseDC(dc);
        return;
    }
    // Map the present rectangle (screen coordinates) into the window's client
    // area via the primary surface's clipper window.
    int width = dest_rect->right - dest_rect->left;
    int height = dest_rect->bottom - dest_rect->top;
    RECT dest = {0, 0, width, height};
    IDirectDrawClipper* clipper = nullptr;
    HWND hwnd = nullptr;
    if (SUCCEEDED(self->GetClipper(&clipper)) && clipper) {
        clipper->GetHWnd(&hwnd);
        clipper->Release();
    }
    if (hwnd) {
        RECT client{};
        GetClientRect(hwnd, &client);
        POINT origin = {0, 0};
        ClientToScreen(hwnd, &origin);
        width = client.right;
        height = client.bottom;
        dest = {dest_rect->left - origin.x, dest_rect->top - origin.y,
                dest_rect->right - origin.x, dest_rect->bottom - origin.y};
    }
    if (stretched_from) {
        // The scaler drew the picture into this rectangle of the client area.
        dest = g_last_stretch_view;
    }
    Log("shot: client %dx%d, present %ld,%ld-%ld,%ld\n", width, height, dest.left,
        dest.top, dest.right, dest.bottom);
    // The Lanczos menu present drew its own image (and the HD movie frames,
    // issue #52): capture that, as shown.
    HDC shown = nullptr;
    int shown_w = 0, shown_h = 0;
    if (stretched_from && LastLanczosFrame(&shown, &shown_w, &shown_h)) {
        WriteShot(path, shown, width, height, RECT{0, 0, shown_w, shown_h}, dest);
    } else {
        WriteShot(path, dc, width, height, from, dest);
    }
    src->ReleaseDC(dc);
}

// Present statistics: frames per second, time spent in the present blit and
// the time between presents, logged every 5 seconds while frames are shown.
void CountPresent(LONGLONG blt_ticks, bool scaled) {
    static LARGE_INTEGER freq = {};
    static LONGLONG window_start = 0;
    static LONGLONG last = 0;
    static unsigned frames = 0;
    static unsigned scaled_frames = 0;
    static LONGLONG blt_total = 0;
    static LONGLONG blt_max = 0;
    static LONGLONG gap_max = 0;
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!window_start || now.QuadPart - last > freq.QuadPart * 2) {
        window_start = now.QuadPart;  // first frame or after a long pause
        frames = scaled_frames = 0;
        blt_total = blt_max = gap_max = 0;
    } else if (now.QuadPart - last > gap_max) {
        gap_max = now.QuadPart - last;
    }
    last = now.QuadPart;
    ++frames;
    scaled_frames += scaled ? 1 : 0;
    blt_total += blt_ticks;
    blt_max = blt_ticks > blt_max ? blt_ticks : blt_max;
    const LONGLONG span = now.QuadPart - window_start;
    if (span >= freq.QuadPart * 5) {
        const double ms = 1000.0 / static_cast<double>(freq.QuadPart);
        Log("present: %.1f fps, blit avg %.2f ms max %.2f ms, longest gap %.1f ms, "
            "%u/%u scaled, mode %d\n",
            frames * static_cast<double>(freq.QuadPart) / static_cast<double>(span),
            blt_total * ms / frames, blt_max * ms, gap_max * ms, scaled_frames, frames,
            ShellModeFromHook());
        if (g_d3d_trace) {
            Log("  draws: DP %ld DIP %ld DPVB %ld DIPVB %ld skipped %ld, devices %ld\n",
                g_draw_counts[0], g_draw_counts[1], g_draw_counts[2], g_draw_counts[3],
                g_draw_counts[4], g_draw_counts[5]);
            for (int k = 0; k < 5; ++k) {
                g_draw_counts[k] = 0;
            }
        }
        window_start = now.QuadPart;
        frames = scaled_frames = 0;
        blt_total = blt_max = gap_max = 0;
    }
}

HRESULT WINAPI Hook_Blt(IDirectDrawSurface7* self, LPRECT dest_rect,
                        IDirectDrawSurface7* src, LPRECT src_rect, DWORD flags,
                        LPDDBLTFX fx) {
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    if (src && dest_rect && ShellModeFromHook() == 0) {
        DDSCAPS2 caps{};
        if (SUCCEEDED(self->GetCaps(&caps)) && (caps.dwCaps & DDSCAPS_PRIMARYSURFACE)) {
            DrawAimMarker(src, src_rect, g_original_blt);
        }
    }
    HRESULT result = Hook_BltInner(self, dest_rect, src, src_rect, flags, fx);
    if (src && dest_rect) {
        DDSCAPS2 caps{};
        if (SUCCEEDED(self->GetCaps(&caps)) && (caps.dwCaps & DDSCAPS_PRIMARYSURFACE)) {
            if (g_d3d_trace && g_tex_queue_count) {
                InspectQueuedTextures();  // between frames, outside the scene
            }
            mw4census::Present(ShellModeFromHook());
            if (g_d3d_trace) {
                static LONG max_draws = 0;
                if (g_frame_draw > max_draws + 50 || g_frame_draw * 2 < max_draws) {
                    max_draws = g_frame_draw;
                    Log("frame draws: %ld\n", g_frame_draw);
                }
                g_frame_draw = 0;
                if (g_probe_state == 2) {
                    g_probe_state = 3;
                    Log("probe: frame done\n");
                } else if (g_probe_state == 1) {
                    g_probe_state = 2;
                    g_probe_last = 0xFFFFFFFF;
                    Log("probe: start at %ld,%ld\n", g_probe_x, g_probe_y);
                }
            }
            LARGE_INTEGER end;
            QueryPerformanceCounter(&end);
            CountPresent(end.QuadPart - start.QuadPart, g_last_blt_stretched);
        }
    }
    if (g_capture_enabled && src && dest_rect) {
        MaybeCaptureFrame(self, src, src_rect, dest_rect,
                          g_last_blt_stretched ? &g_last_stretch_src : nullptr);
    }
    return result;
}

// The window the primary surface presents into (its clipper's window).
HWND PresentWindow(IDirectDrawSurface7* primary) {
    IDirectDrawClipper* clipper = nullptr;
    HWND hwnd = nullptr;
    if (SUCCEEDED(primary->GetClipper(&clipper)) && clipper) {
        clipper->GetHWnd(&hwnd);
        clipper->Release();
    }
    return hwnd;
}

// Lanczos menu present: copy the frame out of the render surface, scale it
// (menu_scaler.cpp) into a DIB of the view size, draw that 1:1. Returns
// false (caller falls back to StretchBlt) on any failure.
struct LanczosTarget {
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ old = nullptr;
    unsigned char* bits = nullptr;
    int width = 0;
    int height = 0;
} g_lanczos;
std::vector<unsigned char> g_lanczos_src;
bool g_lanczos_shown = false;  // the last menu present was drawn by PresentLanczos

bool LastLanczosFrame(HDC* dc, int* w, int* h) {
    if (!g_lanczos_shown || !g_lanczos.dc) {
        return false;
    }
    *dc = g_lanczos.dc;
    *w = g_lanczos.width;
    *h = g_lanczos.height;
    return true;
}

bool PresentLanczos(HWND hwnd, IDirectDrawSurface7* src, const RECT& content, const RECT& view,
                    const RECT (&bars)[2]) {
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    const int sw = content.right - content.left;
    const int sh = content.bottom - content.top;
    const int dw = view.right - view.left;
    const int dh = view.bottom - view.top;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) {
        return false;
    }
    // 1. Copy the frame out (32-bit only).
    DDSURFACEDESC2 desc{};
    desc.dwSize = sizeof(desc);
    if (FAILED(src->Lock(nullptr, &desc, DDLOCK_READONLY | DDLOCK_WAIT | DDLOCK_SURFACEMEMORYPTR,
                         nullptr))) {
        return false;
    }
    bool ok = desc.ddpfPixelFormat.dwRGBBitCount == 32 && desc.lpSurface &&
              content.right <= static_cast<LONG>(desc.dwWidth) &&
              content.bottom <= static_cast<LONG>(desc.dwHeight);
    if (ok) {
        g_lanczos_src.resize(static_cast<size_t>(sw) * sh * 4);
        const unsigned char* in = static_cast<const unsigned char*>(desc.lpSurface) +
                                  content.top * desc.lPitch + content.left * 4;
        for (int y = 0; y < sh; ++y) {
            memcpy(&g_lanczos_src[static_cast<size_t>(y) * sw * 4], in + y * desc.lPitch,
                   static_cast<size_t>(sw) * 4);
        }
    }
    src->Unlock(nullptr);
    if (!ok) {
        return false;
    }
    // 2. A DIB of the view size.
    if (g_lanczos.width != dw || g_lanczos.height != dh || !g_lanczos.dc) {
        if (g_lanczos.dc) {
            SelectObject(g_lanczos.dc, g_lanczos.old);
            DeleteObject(g_lanczos.bitmap);
            DeleteDC(g_lanczos.dc);
            g_lanczos = LanczosTarget{};
        }
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = dw;
        info.bmiHeader.biHeight = -dh;  // top-down
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = dc ? CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0)
                            : nullptr;
        if (!bitmap || !bits) {
            if (dc) {
                DeleteDC(dc);
            }
            return false;
        }
        g_lanczos.dc = dc;
        g_lanczos.bitmap = bitmap;
        g_lanczos.old = SelectObject(dc, bitmap);
        g_lanczos.bits = static_cast<unsigned char*>(bits);
        g_lanczos.width = dw;
        g_lanczos.height = dh;
        Log("present scale: Lanczos %dx%d -> %dx%d\n", sw, sh, dw, dh);
    }
    // 3. Scale and draw - or, while a full-screen movie with an upscaled
    // copy is playing, that copy's frame; movies drawn in boxes (the menus'
    // loops) get their upscaled copies painted over the scaled picture
    // (hdmovie.cpp, issue #52).
    const bool hd_frame =
        mw4movie::Present(g_lanczos.bits, dw, dh, content, g_lanczos_src.data(), sw * 4, true);
    if (!hd_frame && !mw4scale::ScaleLanczos(g_lanczos_src.data(), sw * 4, sw, sh, g_lanczos.bits,
                                             dw * 4, dw, dh)) {
        return false;
    }
    mw4movie::Present(g_lanczos.bits, dw, dh, content, g_lanczos_src.data(), sw * 4, false);
    GdiFlush();
    HDC dest_dc = GetDC(hwnd);
    if (!dest_dc) {
        return false;
    }
    for (const RECT& bar : bars) {
        if (bar.right > bar.left && bar.bottom > bar.top) {
            FillRect(dest_dc, &bar, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
    }
    const BOOL drawn = BitBlt(dest_dc, view.left, view.top, dw, dh, g_lanczos.dc, 0, 0, SRCCOPY);
    ReleaseDC(hwnd, dest_dc);
    g_lanczos_shown = drawn != FALSE;
    if (g_capture_enabled) {
        // Test aid: the cost of the whole menu present, every 5 s.
        static double total = 0.0;
        static int frames = 0;
        static DWORD since = GetTickCount();
        LARGE_INTEGER t1, freq;
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&freq);
        total += 1000.0 * (t1.QuadPart - t0.QuadPart) / freq.QuadPart;
        ++frames;
        if (GetTickCount() - since >= 5000) {
            Log("present scale: Lanczos avg %.2f ms over %d frames\n", total / frames, frames);
            total = 0.0;
            frames = 0;
            since = GetTickCount();
        }
    }
    return drawn != FALSE;
}

// Windowed present. GameOS blits its render surface onto the primary surface
// at the window's client origin, sized to its render size (800x600 for the
// shell). The window client is the selected resolution, so when the two
// differ the picture is drawn scaled into the client area instead: aspect
// kept, black bars where it does not fill. Mission frames already match the
// client and pass through untouched.
HRESULT WINAPI Hook_BltInner(IDirectDrawSurface7* self, LPRECT dest_rect,
                             IDirectDrawSurface7* src, LPRECT src_rect, DWORD flags,
                             LPDDBLTFX fx) {
    g_last_blt_stretched = false;
    if (!g_stretch_enabled || !src || !dest_rect) {
        return g_original_blt(self, dest_rect, src, src_rect, flags, fx);
    }
    DDSCAPS2 caps{};
    if (FAILED(self->GetCaps(&caps)) || !(caps.dwCaps & DDSCAPS_PRIMARYSURFACE)) {
        return g_original_blt(self, dest_rect, src, src_rect, flags, fx);
    }
    HWND hwnd = PresentWindow(self);
    if (!hwnd) {
        return g_original_blt(self, dest_rect, src, src_rect, flags, fx);
    }
    RECT client{};
    GetClientRect(hwnd, &client);
    POINT origin = {0, 0};
    ClientToScreen(hwnd, &origin);
    const int client_w = client.right;
    const int client_h = client.bottom;

    RECT content{};
    if (src_rect) {
        content = *src_rect;
    } else {
        DDSURFACEDESC2 desc{};
        desc.dwSize = sizeof(desc);
        if (FAILED(src->GetSurfaceDesc(&desc))) {
            return g_original_blt(self, dest_rect, src, src_rect, flags, fx);
        }
        content = {0, 0, static_cast<LONG>(desc.dwWidth), static_cast<LONG>(desc.dwHeight)};
    }
    const int content_w = content.right - content.left;
    const int content_h = content.bottom - content.top;
    if (client_w <= 0 || client_h <= 0 || content_w <= 0 || content_h <= 0) {
        return g_original_blt(self, dest_rect, src, src_rect, flags, fx);
    }
    // The primary surface only covers the main monitor. A window dragged
    // (even partly) onto another monitor gets nothing from a primary-surface
    // blit, and the picture there froze; present through the window's own DC
    // instead.
    bool on_primary = false;
    {
        DDSURFACEDESC2 primary_desc{};
        primary_desc.dwSize = sizeof(primary_desc);
        if (SUCCEEDED(self->GetSurfaceDesc(&primary_desc))) {
            on_primary = origin.x >= 0 && origin.y >= 0 &&
                         origin.x + client_w <= static_cast<int>(primary_desc.dwWidth) &&
                         origin.y + client_h <= static_cast<int>(primary_desc.dwHeight);
        }
    }
    const bool same_size = content_w == client_w && content_h == client_h;
    g_lanczos_shown = false;  // set again if PresentLanczos draws this frame
    if (same_size && on_primary) {
        return g_original_blt(self, dest_rect, src, src_rect, flags, fx);
    }

    RECT view = FitAspect(client_w, client_h, content_w, content_h);
    RECT bars[2] = {};
    if (view.left > 0) {
        bars[0] = {0, 0, view.left, client_h};
        bars[1] = {view.right, 0, client_w, client_h};
    } else if (view.top > 0) {
        bars[0] = {0, 0, client_w, view.top};
        bars[1] = {0, view.bottom, client_w, client_h};
    }

    if (ShellModeFromHook() == 0 && on_primary) {
        // Mission frames run at full frame rate: let DirectDraw do the stretch
        // (hardware) and fill the bars with a color-fill blit. The clipper
        // keeps both inside the window.
        DDBLTFX fill{};
        fill.dwSize = sizeof(fill);
        fill.dwFillColor = 0;
        for (RECT bar : bars) {
            if (bar.right > bar.left && bar.bottom > bar.top) {
                OffsetRect(&bar, origin.x, origin.y);
                g_original_blt(self, &bar, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fill);
            }
        }
        RECT target = view;
        OffsetRect(&target, origin.x, origin.y);
        HRESULT hr = g_original_blt(self, &target, src, &content, flags, fx);
        if (SUCCEEDED(hr)) {
            g_last_blt_stretched = true;
            g_last_stretch_src = content;
            g_last_stretch_view = view;
            PublishFrontendView(view, content_w, content_h);
        }
        return hr;
    }

    // Menus: the sharper Lanczos upscale, unless turned off; GDI's HALFTONE
    // stretch below stays the fallback.
    if (!same_size && g_filter_lanczos && PresentLanczos(hwnd, src, content, view, bars)) {
        g_last_blt_stretched = true;
        g_last_stretch_src = content;
        g_last_stretch_view = view;
        PublishFrontendView(view, content_w, content_h);
        return DD_OK;
    }

    HDC src_dc = nullptr;
    if (FAILED(src->GetDC(&src_dc))) {
        return g_original_blt(self, dest_rect, src, src_rect, flags, fx);
    }
    // Draw into the window's client area (works on every monitor).
    HDC dest_dc = GetDC(hwnd);
    if (!dest_dc) {
        src->ReleaseDC(src_dc);
        Log("present scale: GetDC(window) failed (%lu)\n", GetLastError());
        return g_original_blt(self, dest_rect, src, src_rect, flags, fx);
    }
    for (const RECT& bar : bars) {
        if (bar.right > bar.left && bar.bottom > bar.top) {
            FillRect(dest_dc, &bar, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
    }
    BOOL ok = FALSE;
    if (same_size) {
        ok = BitBlt(dest_dc, 0, 0, client_w, client_h, src_dc, content.left, content.top, SRCCOPY);
    } else {
        SetStretchBltMode(dest_dc, HALFTONE);
        SetBrushOrgEx(dest_dc, 0, 0, nullptr);
        ok = StretchBlt(dest_dc, view.left, view.top, view.right - view.left,
                        view.bottom - view.top, src_dc, content.left, content.top, content_w,
                        content_h, SRCCOPY);
    }
    ReleaseDC(hwnd, dest_dc);
    src->ReleaseDC(src_dc);
    if (!ok) {
        Log("present scale: StretchBlt failed (%lu)\n", GetLastError());
        return g_original_blt(self, dest_rect, src, src_rect, flags, fx);
    }

    g_last_blt_stretched = true;
    g_last_stretch_src = content;
    g_last_stretch_view = view;
    PublishFrontendView(view, content_w, content_h);
    static RECT reported = {};
    if (!EqualRect(&reported, &view)) {
        reported = view;
        Log("present scale: %dx%d -> %ldx%ld at %ld,%ld in %dx%d client\n", content_w,
            content_h, view.right - view.left, view.bottom - view.top, view.left, view.top,
            client_w, client_h);
    }
    return DD_OK;
}

HRESULT WINAPI Hook_CreateSurface(IDirectDraw7* self, DDSURFACEDESC2* desc,
                                  IDirectDrawSurface7** surface,
                                  IUnknown* outer) {
    HRESULT result = g_original_create_surface(self, desc, surface, outer);
    const bool zbuffer = desc && (desc->ddsCaps.dwCaps & DDSCAPS_ZBUFFER) &&
                         (desc->dwFlags & DDSD_PIXELFORMAT);
    if (zbuffer && FAILED(result) && g_zbuffer_fix && desc->ddpfPixelFormat.dwZBufferBitDepth == 32) {
        // GameOS asks for 32-bit depth with the Z bits in the high 24 bits
        // (Z mask 0xFFFFFF00, stencil in the low byte). Current drivers only
        // expose the standard layouts (Z in the low 24 bits), so the request
        // fails with E_NOTIMPL and GameOS falls back to a 16-bit depth buffer,
        // which is far too coarse for mission terrain. Ask for the standard
        // layouts instead.
        struct Candidate {
            DWORD flags;
            DWORD stencil_bits;
            DWORD z_mask;
            DWORD stencil_mask;
        };
        const bool wants_stencil = (desc->ddpfPixelFormat.dwFlags & DDPF_STENCILBUFFER) != 0;
        const Candidate candidates[] = {
            {DDPF_ZBUFFER | DDPF_STENCILBUFFER, 8, 0x00FFFFFF, 0xFF000000},  // D24S8
            {DDPF_ZBUFFER, 0, 0x00FFFFFF, 0},                                // D24X8
        };
        for (const Candidate& c : candidates) {
            if (c.stencil_bits && !wants_stencil) {
                continue;
            }
            DDSURFACEDESC2 retry = *desc;
            retry.ddpfPixelFormat.dwFlags = c.flags;
            retry.ddpfPixelFormat.dwZBufferBitDepth = 32;
            retry.ddpfPixelFormat.dwStencilBitDepth = c.stencil_bits;
            retry.ddpfPixelFormat.dwZBitMask = c.z_mask;
            retry.ddpfPixelFormat.dwStencilBitMask = c.stencil_mask;
            const HRESULT again = g_original_create_surface(self, &retry, surface, outer);
            Log("z-buffer %lux%lu: 32-bit Z mask 0x%08lX stencil %lu -> 0x%08lX\n", desc->dwWidth,
                desc->dwHeight, c.z_mask, c.stencil_bits, again);
            if (SUCCEEDED(again)) {
                // Report the format that was created, so GameOS' later checks
                // (stencil available or not) match the real surface.
                desc->ddpfPixelFormat = retry.ddpfPixelFormat;
                result = again;
                break;
            }
        }
    }
    if (SUCCEEDED(result) && surface && *surface) {
        PatchSurfaceVtable(*surface);
        // After this hook's own slots, so the census counts the game's calls
        // to them too.
        mw4census::Interface(mw4census::Kind::Surface7, *surface);
    }
    if (desc && !zbuffer && (FAILED(result) || g_d3d_trace || g_d3d_census)) {
        // Failed surfaces always; with the trace, each distinct format once.
        const DDPIXELFORMAT& pf = desc->ddpfPixelFormat;
        static unsigned long long seen[256];
        static int seen_count = 0;
        const unsigned long long key =
            (static_cast<unsigned long long>(desc->ddsCaps.dwCaps) << 32) ^ pf.dwFlags ^
            (static_cast<unsigned long long>(pf.dwRGBBitCount) << 20) ^ pf.dwRBitMask ^
            (static_cast<unsigned long long>(pf.dwRGBAlphaBitMask) << 8) ^ pf.dwFourCC ^
            (FAILED(result) ? 0x8000000000000000ull : 0);
        bool first = true;
        for (int k = 0; k < seen_count; ++k) {
            if (seen[k] == key) {
                first = false;
                break;
            }
        }
        if (first && seen_count < 256) {
            seen[seen_count++] = key;
            Log("CreateSurface caps 0x%08lX caps2 0x%08lX %lux%lu flags 0x%08lX pf 0x%08lX "
                "fourcc 0x%08lX bits %lu masks %08lX/%08lX/%08lX/%08lX -> 0x%08lX\n",
                desc->ddsCaps.dwCaps, desc->ddsCaps.dwCaps2, desc->dwWidth, desc->dwHeight,
                desc->dwFlags, pf.dwFlags, pf.dwFourCC, pf.dwRGBBitCount, pf.dwRBitMask,
                pf.dwGBitMask, pf.dwBBitMask, pf.dwRGBAlphaBitMask, result);
        }
    }
    if (zbuffer) {
        Log("z-buffer %lux%lu: %lu-bit Z mask 0x%08lX, stencil %lu bits -> 0x%08lX\n",
            desc->dwWidth, desc->dwHeight, desc->ddpfPixelFormat.dwZBufferBitDepth,
            desc->ddpfPixelFormat.dwZBitMask, desc->ddpfPixelFormat.dwStencilBitDepth, result);
    }
    return result;
}

using GetAvailableVidMem_t = HRESULT(WINAPI*)(IDirectDraw7*, DDSCAPS2*, DWORD*, DWORD*);
GetAvailableVidMem_t g_original_get_vidmem = nullptr;

// Logs what the game is told about video memory (each distinct answer once).
HRESULT WINAPI Hook_GetAvailableVidMem(IDirectDraw7* self, DDSCAPS2* caps, DWORD* total,
                                       DWORD* free_mem) {
    HRESULT result = g_original_get_vidmem(self, caps, total, free_mem);
    static DWORD last_total = 0xFFFFFFFF;
    static DWORD last_caps = 0xFFFFFFFF;
    const DWORD c = caps ? caps->dwCaps : 0;
    const DWORD t = total ? *total : 0;
    if (t != last_total || c != last_caps) {
        last_total = t;
        last_caps = c;
        Log("GetAvailableVidMem caps 0x%08lX: total %lu MB (%lu), free %lu MB (%lu) -> 0x%08lX\n",
            c, t >> 20, t, free_mem ? *free_mem >> 20 : 0, free_mem ? *free_mem : 0, result);
    }
    return result;
}

HRESULT WINAPI Hook_GetGDISurface(IDirectDraw7* self,
                                  IDirectDrawSurface7** surface) {
    HRESULT result = g_original_get_gdi_surface(self, surface);
    if (SUCCEEDED(result) && surface && *surface) {
        PatchSurfaceVtable(*surface);
        mw4census::Interface(mw4census::Kind::Surface7, *surface);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Direct3D 7 device Clear.
//
// GameOS clears the render target through a wrapper (3.1c 0x00742EF0) and,
// when Clear fails with anything but DDERR_SURFACELOST, re-runs its whole
// windowed DirectDraw/Direct3D setup (call at 0x00716355). On current
// Windows/drivers that failure repeats every frame in missions and some 3D
// menus, so the display was rebuilt every frame. The device is reached via
// IDirectDraw7::QueryInterface(IID_IDirect3D7) -> IDirect3D7::CreateDevice.
// ---------------------------------------------------------------------------

const GUID kIID_IDirect3D7 = {0xf5049e77, 0x4861, 0x11d2,
                              {0xa4, 0x07, 0x00, 0xa0, 0xc9, 0x06, 0x29, 0xa8}};
constexpr DWORD kClearTarget = 1;
constexpr DWORD kClearZBuffer = 2;
constexpr DWORD kClearStencil = 4;

using D3DCreateDevice_t = HRESULT(WINAPI*)(void*, REFCLSID, IDirectDrawSurface7*, void**);
using D3DClear_t = HRESULT(WINAPI*)(void*, DWORD, void*, DWORD, DWORD, float, DWORD);
QueryInterface_t g_original_dd_qi = nullptr;
D3DCreateDevice_t g_original_create_device = nullptr;
D3DClear_t g_original_clear = nullptr;

bool PatchSlot(void** vtable, int index, void* hook) {
    DWORD old_protect = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &old_protect)) {
        return false;
    }
    vtable[index] = hook;
    VirtualProtect(&vtable[index], sizeof(void*), old_protect, &old_protect);
    return true;
}

// GameOS attaches the depth buffer to the render target after it created the
// Direct3D device. A Direct3D 7 device only picks up the depth buffer attached
// to its render target when the device is created or SetRenderTarget is
// called, so on current Windows the mission device rendered with no depth
// buffer at all: no depth test, geometry in draw order (far walls over near
// terrain, "see-through" ground). When a Clear reports
// D3DERR_ZBUFFER_NOTPRESENT but the render target does have a depth buffer
// attached, setting the same render target again binds it.
bool RebindDepthBuffer(void* device) {
    using GetRT_t = HRESULT(WINAPI*)(void*, IDirectDrawSurface7**);
    using SetRT_t = HRESULT(WINAPI*)(void*, IDirectDrawSurface7*, DWORD);
    void** vtable = *reinterpret_cast<void***>(device);
    auto get_rt = reinterpret_cast<GetRT_t>(vtable[9]);
    auto set_rt = reinterpret_cast<SetRT_t>(vtable[8]);
    IDirectDrawSurface7* rt = nullptr;
    if (FAILED(get_rt(device, &rt)) || !rt) {
        return false;
    }
    DDSCAPS2 caps{};
    caps.dwCaps = DDSCAPS_ZBUFFER;
    IDirectDrawSurface7* depth = nullptr;
    bool rebound = false;
    if (SUCCEEDED(rt->GetAttachedSurface(&caps, &depth)) && depth) {
        const HRESULT hr = set_rt(device, rt, 0);
        rebound = SUCCEEDED(hr);
        static int logged = 0;
        if (logged < 8) {
            ++logged;
            DDSURFACEDESC2 desc{};
            desc.dwSize = sizeof(desc);
            rt->GetSurfaceDesc(&desc);
            Log("depth buffer: device %p render target %lux%lu had depth buffer %p attached but "
                "not bound; SetRenderTarget -> 0x%08lX\n",
                device, desc.dwWidth, desc.dwHeight, depth, hr);
        }
        depth->Release();
    }
    rt->Release();
    return rebound;
}

HRESULT WINAPI Hook_D3DClear(void* device, DWORD count, void* rects, DWORD flags,
                             DWORD color, float z, DWORD stencil) {
    HRESULT result = g_original_clear(device, count, rects, flags, color, z, stencil);
    if (SUCCEEDED(result) || result == DDERR_SURFACELOST) {
        return result;
    }
    if (result == D3DERR_ZBUFFER_NOTPRESENT && g_depth_fix && RebindDepthBuffer(device)) {
        result = g_original_clear(device, count, rects, flags, color, z, stencil);
        if (SUCCEEDED(result)) {
            return result;
        }
    }
    HRESULT retry = E_FAIL;
    DWORD retry_flags = flags;
    if (g_clear_fix) {
        // Clear what can be cleared: without stencil, then target only.
        if (flags & kClearStencil) {
            retry_flags = flags & ~kClearStencil;
            retry = g_original_clear(device, count, rects, retry_flags, color, z, stencil);
        }
        if (FAILED(retry) && (flags & kClearZBuffer)) {
            retry_flags = flags & kClearTarget;
            retry = retry_flags ? g_original_clear(device, count, rects, retry_flags, color, z,
                                                   stencil)
                                : S_OK;
        }
    }
    static unsigned failures = 0;
    const unsigned n = ++failures;
    if ((n & (n - 1)) == 0) {
        Log("Clear(count=%lu flags=0x%lX) on device %p failed 0x%08lX; retry flags 0x%lX -> "
            "0x%08lX (failure %u)\n",
            count, flags, device, result, retry_flags, retry, n);
    }
    return SUCCEEDED(retry) ? retry : result;
}

// ---------------------------------------------------------------------------
// Development-only Direct3D trace ([debug] d3d_trace=1): logs each distinct
// render state, texture stage state, draw vertex format and ValidateDevice
// result once, so renderer differences can be compared between machines.
// ---------------------------------------------------------------------------

using SetState_t = HRESULT(WINAPI*)(void*, DWORD, DWORD);
using SetTSS_t = HRESULT(WINAPI*)(void*, DWORD, DWORD, DWORD);
using Validate_t = HRESULT(WINAPI*)(void*, DWORD*);
using DrawPrim_t = HRESULT(WINAPI*)(void*, DWORD, DWORD, void*, DWORD, DWORD);
using DrawIdx_t = HRESULT(WINAPI*)(void*, DWORD, DWORD, void*, DWORD, WORD*, DWORD, DWORD);
using GetCaps_t = HRESULT(WINAPI*)(void*, void*);
SetState_t g_original_set_render_state = nullptr;
SetTSS_t g_original_set_tss = nullptr;
Validate_t g_original_validate = nullptr;
DrawPrim_t g_original_draw_prim = nullptr;
DrawIdx_t g_original_draw_idx = nullptr;

bool FirstTime(unsigned long long key) {
    static unsigned long long seen[8192];
    static int count = 0;
    for (int i = 0; i < count; ++i) {
        if (seen[i] == key) {
            return false;
        }
    }
    if (count < 8192) {
        seen[count++] = key;
        return true;
    }
    return false;
}

// Current state as set through the hooks (trace mode only).
DWORD g_rs[256] = {};
DWORD g_tss[8][32] = {};
void* g_texture[8] = {};

// Draw filter (trace mode): mw4hook-d3dfilter.txt in the game directory, one
// rule per line, "rs <state> <value>", "tss <stage> <type> <value>" or
// "tex <stage> <hex pointer>"; a draw matching any rule is skipped. Re-read
// every 250 ms. Used to find which draws produce a visual artifact.
struct FilterRule {
    int kind;  // 1 rs, 2 tss, 3 tex
    DWORD a, b, c;
};
FilterRule g_filter[32];
int g_filter_count = 0;

void ReloadFilter() {
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (now - last < 250) {
        return;
    }
    last = now;
    wchar_t path[MAX_PATH];
    if (!GameDirFile(L"mw4hook-d3dfilter.txt", path, MAX_PATH)) {
        return;
    }
    FILE* file = nullptr;
    int count = 0;
    if (_wfopen_s(&file, path, L"r") == 0 && file) {
        char line[128];
        while (count < 32 && fgets(line, sizeof(line), file)) {
            FilterRule r{};
            unsigned long a = 0, b = 0, c = 0;
            if (sscanf_s(line, "rs %lu %li", &a, reinterpret_cast<long*>(&b)) == 2) {
                r = {1, a, b, 0};
            } else if (sscanf_s(line, "tss %lu %lu %li", &a, &b, reinterpret_cast<long*>(&c)) == 3) {
                r = {2, a, b, c};
            } else if (sscanf_s(line, "tex %lu %lx", &a, &b) == 2) {
                r = {3, a, b, 0};
            } else if (sscanf_s(line, "sum %lu %lu", &a, &b) == 2) {
                r = {7, a, b, 0};  // texture checksum % a == b
            } else if (sscanf_s(line, "probe %lu %lu", &a, &b) == 2) {
                if (g_probe_state == 0) {
                    g_probe_x = static_cast<LONG>(a);
                    g_probe_y = static_cast<LONG>(b);
                    g_probe_state = 1;
                }
                continue;
            } else if (sscanf_s(line, "range %lu %lu", &a, &b) == 2) {
                r = {9, a, b, 0};  // skip draws a..b-1 of every frame
            } else if (sscanf_s(line, "sumis %lx", &a) == 1) {
                r = {8, a, 0, 0};  // texture checksum == a
            } else if (strncmp(line, "splitaddress", 12) == 0) {
                r = {6, 0, 0, 0};  // also set ADDRESSU/V when ADDRESS is set
            } else if (sscanf_s(line, "force rs %lu %li", &a, reinterpret_cast<long*>(&b)) == 2) {
                r = {4, a, b, 0};  // override the value whenever the game sets it
            } else if (sscanf_s(line, "force tss %lu %lu %li", &a, &b,
                                reinterpret_cast<long*>(&c)) == 3) {
                r = {5, a, b, c};
            } else {
                continue;
            }
            g_filter[count++] = r;
        }
        fclose(file);
    }
    if (count != g_filter_count) {
        Log("d3d filter: %d rule(s)\n", count);
    }
    g_filter_count = count;
}

// Logs each distinct draw state combination once, with a draw counter, so
// categories of geometry can be told apart.
void NoteDrawState(const char* call, DWORD type, DWORD fvf, DWORD count) {
    const unsigned long long key =
        (static_cast<unsigned long long>(g_rs[D3DRENDERSTATE_ZFUNC] & 0xF) << 0) |
        (static_cast<unsigned long long>(g_rs[D3DRENDERSTATE_ZWRITEENABLE] & 1) << 4) |
        (static_cast<unsigned long long>(g_rs[D3DRENDERSTATE_ZENABLE] & 3) << 5) |
        (static_cast<unsigned long long>(g_rs[D3DRENDERSTATE_ALPHABLENDENABLE] & 1) << 7) |
        (static_cast<unsigned long long>(g_rs[D3DRENDERSTATE_SRCBLEND] & 0xF) << 8) |
        (static_cast<unsigned long long>(g_rs[D3DRENDERSTATE_DESTBLEND] & 0xF) << 12) |
        (static_cast<unsigned long long>(g_rs[D3DRENDERSTATE_ALPHATESTENABLE] & 1) << 16) |
        (static_cast<unsigned long long>(g_rs[D3DRENDERSTATE_FOGENABLE] & 1) << 17) |
        (static_cast<unsigned long long>(g_tss[0][D3DTSS_COLOROP] & 0x1F) << 18) |
        (static_cast<unsigned long long>(g_tss[1][D3DTSS_COLOROP] & 0x1F) << 23) |
        (static_cast<unsigned long long>(g_rs[D3DRENDERSTATE_CULLMODE] & 3) << 28) |
        (static_cast<unsigned long long>(fvf & 0xFFF) << 30) | (6ull << 60);
    if (FirstTime(key)) {
        Log("d3d draw %s type %lu fvf 0x%lX n=%lu: zenable %lu zfunc %lu zwrite %lu blend %lu "
            "(%lu,%lu) atest %lu fog %lu cull %lu op0 %lu op1 %lu tex0 %p tex1 %p\n",
            call, type, fvf, count, g_rs[D3DRENDERSTATE_ZENABLE], g_rs[D3DRENDERSTATE_ZFUNC],
            g_rs[D3DRENDERSTATE_ZWRITEENABLE], g_rs[D3DRENDERSTATE_ALPHABLENDENABLE],
            g_rs[D3DRENDERSTATE_SRCBLEND], g_rs[D3DRENDERSTATE_DESTBLEND],
            g_rs[D3DRENDERSTATE_ALPHATESTENABLE], g_rs[D3DRENDERSTATE_FOGENABLE],
            g_rs[D3DRENDERSTATE_CULLMODE], g_tss[0][D3DTSS_COLOROP], g_tss[1][D3DTSS_COLOROP],
            g_texture[0], g_texture[1]);
    }
}

// Texture inspection (trace mode): each texture bound for a draw is queued
// once and examined after the frame (outside the scene): size, format, mip
// levels and whether its top level / first mip are a single flat colour.
IDirectDrawSurface7* g_tex_queue[64];

void QueueTexture(void* texture) {
    if (!texture || g_tex_queue_count >= 64 ||
        !FirstTime((7ull << 60) | reinterpret_cast<DWORD>(texture))) {
        return;
    }
    auto* surface = static_cast<IDirectDrawSurface7*>(texture);
    surface->AddRef();
    g_tex_queue[g_tex_queue_count++] = surface;
}

// Texture pointer -> content checksum (stable across runs), open addressing.
struct TexSum {
    DWORD ptr;
    DWORD sum;
};
TexSum g_tex_sums[8192];

DWORD* TexSumSlot(DWORD ptr, bool insert) {
    DWORD h = (ptr >> 4) * 2654435761u;
    for (int i = 0; i < 8192; ++i) {
        TexSum& e = g_tex_sums[(h + i) & 8191];
        if (e.ptr == ptr) {
            return &e.sum;
        }
        if (e.ptr == 0) {
            if (!insert) {
                return nullptr;
            }
            e.ptr = ptr;
            return &e.sum;
        }
    }
    return nullptr;
}

DWORD Checksum(IDirectDrawSurface7* surface) {
    DDSURFACEDESC2 desc{};
    desc.dwSize = sizeof(desc);
    if (FAILED(surface->Lock(nullptr, &desc, DDLOCK_WAIT | DDLOCK_READONLY, nullptr))) {
        return 0;
    }
    DWORD h = 2166136261u ^ desc.dwWidth ^ (desc.dwHeight << 16);
    const DWORD row_bytes = desc.dwWidth * desc.ddpfPixelFormat.dwRGBBitCount / 8;
    for (DWORD y = 0; y < desc.dwHeight; ++y) {
        auto* row = static_cast<unsigned char*>(desc.lpSurface) + y * desc.lPitch;
        for (DWORD x = 0; x < row_bytes; ++x) {
            h = (h ^ row[x]) * 16777619u;
        }
    }
    surface->Unlock(nullptr);
    return h ? h : 1;
}

// Returns min/max of each channel (as 8-bit) over the surface; false on failure.
bool ScanSurface(IDirectDrawSurface7* surface, DWORD* width, DWORD* height, DWORD* bits,
                 int lo[4], int hi[4]) {
    DDSURFACEDESC2 desc{};
    desc.dwSize = sizeof(desc);
    if (FAILED(surface->Lock(nullptr, &desc, DDLOCK_WAIT | DDLOCK_READONLY, nullptr))) {
        return false;
    }
    *width = desc.dwWidth;
    *height = desc.dwHeight;
    *bits = desc.ddpfPixelFormat.dwRGBBitCount;
    const DWORD masks[4] = {desc.ddpfPixelFormat.dwRBitMask, desc.ddpfPixelFormat.dwGBitMask,
                            desc.ddpfPixelFormat.dwBBitMask,
                            desc.ddpfPixelFormat.dwRGBAlphaBitMask};
    for (int c = 0; c < 4; ++c) {
        lo[c] = 255;
        hi[c] = 0;
    }
    for (DWORD y = 0; y < desc.dwHeight; ++y) {
        auto* row = static_cast<unsigned char*>(desc.lpSurface) + y * desc.lPitch;
        for (DWORD x = 0; x < desc.dwWidth; ++x) {
            DWORD px = *bits == 32 ? reinterpret_cast<DWORD*>(row)[x]
                                   : reinterpret_cast<WORD*>(row)[x];
            for (int c = 0; c < 4; ++c) {
                if (!masks[c]) {
                    continue;
                }
                DWORD m = masks[c];
                int shift = 0;
                while (!(m & 1)) {
                    m >>= 1;
                    ++shift;
                }
                const int v = static_cast<int>(((px >> shift) & m) * 255 / m);
                lo[c] = v < lo[c] ? v : lo[c];
                hi[c] = v > hi[c] ? v : hi[c];
            }
        }
    }
    surface->Unlock(nullptr);
    return true;
}

void InspectQueuedTextures() {
    for (int i = 0; i < g_tex_queue_count; ++i) {
        IDirectDrawSurface7* surface = g_tex_queue[i];
        DWORD w = 0, h = 0, bits = 0;
        int lo[4], hi[4];
        DDSURFACEDESC2 desc{};
        desc.dwSize = sizeof(desc);
        surface->GetSurfaceDesc(&desc);
        const DWORD sum = Checksum(surface);
        if (DWORD* slot = TexSumSlot(reinterpret_cast<DWORD>(surface), true)) {
            *slot = sum;
        }
        if (ScanSurface(surface, &w, &h, &bits, lo, hi)) {
            const bool flat = hi[0] - lo[0] < 8 && hi[1] - lo[1] < 8 && hi[2] - lo[2] < 8;
            // First mip level below the top, if any.
            char mip[96] = "no mips";
            DDSCAPS2 caps{};
            caps.dwCaps = DDSCAPS_TEXTURE | DDSCAPS_MIPMAP;
            IDirectDrawSurface7* level = nullptr;
            if (SUCCEEDED(surface->GetAttachedSurface(&caps, &level)) && level) {
                DWORD mw = 0, mh = 0, mb = 0;
                int mlo[4], mhi[4];
                if (ScanSurface(level, &mw, &mh, &mb, mlo, mhi)) {
                    sprintf_s(mip, "mip1 %lux%lu rgb %d-%d/%d-%d/%d-%d", mw, mh, mlo[0], mhi[0],
                              mlo[1], mhi[1], mlo[2], mhi[2]);
                }
                level->Release();
            }
            Log("tex %p sum %08lX %lux%lu %lu-bit mipcount %lu caps 0x%08lX rgb %d-%d/%d-%d/%d-%d "
                "a %d-%d%s; %s\n",
                surface, sum, w, h, bits, desc.dwMipMapCount, desc.ddsCaps.dwCaps, lo[0], hi[0],
                lo[1], hi[1], lo[2], hi[2], lo[3], hi[3], flat ? " FLAT" : "", mip);
        } else {
            Log("tex %p: Lock failed\n", surface);
        }
        surface->Release();
    }
    g_tex_queue_count = 0;
}

// Vertex anomalies (trace mode) for pre-transformed vertices (FVF 0x1C4:
// x, y, z, rhw, diffuse, specular, u, v): counts per bound texture of
// vertices with z outside [0,1], rhw <= 0 or non-finite values, logged once
// per texture per kind together with the UV range of that draw.
void ScanVertices(const void* vertices, DWORD fvf, DWORD count, DWORD primitive_count) {
    if (fvf != 0x1C4 || !vertices || count == 0) {
        return;
    }
    const float* v = static_cast<const float*>(vertices);
    int z_low = 0, z_high = 0, bad_rhw = 0;
    float umin = 1e30f, umax = -1e30f, vmin = 1e30f, vmax = -1e30f;
    float zmin = 1e30f, zmax = -1e30f, rmin = 1e30f, rmax = -1e30f;
    for (DWORD i = 0; i < count; ++i, v += 8) {
        const float z = v[2], rhw = v[3], tu = v[6], tv = v[7];
        z_low += z < 0.0f;
        z_high += z > 1.0f;
        bad_rhw += !(rhw > 0.0f) || rhw != rhw;
        zmin = z < zmin ? z : zmin;
        zmax = z > zmax ? z : zmax;
        rmin = rhw < rmin ? rhw : rmin;
        rmax = rhw > rmax ? rhw : rmax;
        umin = tu < umin ? tu : umin;
        umax = tu > umax ? tu : umax;
        vmin = tv < vmin ? tv : vmin;
        vmax = tv > vmax ? tv : vmax;
    }
    const int kind = (z_low ? 1 : 0) | (z_high ? 2 : 0) | (bad_rhw ? 4 : 0);
    const bool wide_uv = umax - umin > 8.0f || vmax - vmin > 8.0f;
    if (!kind && !wide_uv) {
        return;
    }
    if (FirstTime((8ull << 60) | (static_cast<unsigned long long>(kind | (wide_uv ? 8 : 0)) << 32) |
                  reinterpret_cast<DWORD>(g_texture[0]))) {
        Log("verts tex %p n=%lu prims=%lu: z<0 %d z>1 %d badrhw %d z %.4f..%.4f rhw %.5f..%.5f "
            "u %.2f..%.2f v %.2f..%.2f zfunc %lu zwrite %lu\n",
            g_texture[0], count, primitive_count, z_low, z_high, bad_rhw, zmin, zmax, rmin, rmax,
            umin, umax, vmin, vmax, g_rs[D3DRENDERSTATE_ZFUNC],
            g_rs[D3DRENDERSTATE_ZWRITEENABLE]);
    }
}

// Pixel probe (trace mode): "probe x y" in the filter file makes the next full
// frame log the colour of render-target pixel (x, y) after every draw that
// changed it, with the draw's texture checksum and state. One frame only.

void ProbeAfterDraw(void* device, const char* call, DWORD type, DWORD count,
                    const void* vertices, DWORD fvf, DWORD vcount, const WORD* indices) {
    if (g_probe_state != 2) {
        return;
    }
    using GetRT_t = HRESULT(WINAPI*)(void*, IDirectDrawSurface7**);
    auto get_rt = reinterpret_cast<GetRT_t>((*reinterpret_cast<void***>(device))[9]);
    IDirectDrawSurface7* rt = nullptr;
    if (FAILED(get_rt(device, &rt)) || !rt) {
        return;
    }
    DDSURFACEDESC2 desc{};
    desc.dwSize = sizeof(desc);
    RECT r = {g_probe_x, g_probe_y, g_probe_x + 1, g_probe_y + 1};
    DWORD px = 0;
    DWORD width = 0;
    HRESULT lock = rt->Lock(&r, &desc, DDLOCK_WAIT | DDLOCK_READONLY, nullptr);
    if (SUCCEEDED(lock)) {
        width = desc.dwWidth;
        px = desc.ddpfPixelFormat.dwRGBBitCount == 32 ? *static_cast<DWORD*>(desc.lpSurface)
                                                      : *static_cast<WORD*>(desc.lpSurface);
        rt->Unlock(&r);
    }
    static bool rt_logged = false;
    if (!rt_logged && width >= 256) {
        rt_logged = true;
        DDSCAPS2 zcaps{};
        zcaps.dwCaps = DDSCAPS_ZBUFFER;
        IDirectDrawSurface7* z = nullptr;
        const HRESULT zr = rt->GetAttachedSurface(&zcaps, &z);
        DDSURFACEDESC2 rd{};
        rd.dwSize = sizeof(rd);
        rt->GetSurfaceDesc(&rd);
        Log("probe: render target %p %lux%lu caps 0x%08lX, attached z-buffer %p (0x%08lX)\n", rt,
            rd.dwWidth, rd.dwHeight, rd.ddsCaps.dwCaps, z, zr);
        if (z) {
            z->Release();
        }
    }
    rt->Release();
    if (width < 256) {
        return;  // a small render-to-texture target, not the frame
    }
    if (FAILED(lock)) {
        Log("probe: lock failed 0x%08lX\n", lock);
        g_probe_state = 3;
        return;
    }
    if (px != g_probe_last) {
        g_probe_last = px;
        const DWORD* sum = g_texture[0] ? TexSumSlot(reinterpret_cast<DWORD>(g_texture[0]), false)
                                        : nullptr;
        Log("probe draw %ld %s type %lu n=%lu: pixel 0x%08lX tex %p sum %08lX zen %lu zfunc %lu "
            "zwrite %lu blend %lu (%lu,%lu) atest %lu fog %lu op0 %lu aop0 %lu\n",
            g_frame_draw - 1, call, type, count, px, g_texture[0], sum ? *sum : 0,
            g_rs[D3DRENDERSTATE_ZENABLE], g_rs[D3DRENDERSTATE_ZFUNC],
            g_rs[D3DRENDERSTATE_ZWRITEENABLE], g_rs[D3DRENDERSTATE_ALPHABLENDENABLE],
            g_rs[D3DRENDERSTATE_SRCBLEND], g_rs[D3DRENDERSTATE_DESTBLEND],
            g_rs[D3DRENDERSTATE_ALPHATESTENABLE], g_rs[D3DRENDERSTATE_FOGENABLE],
            g_tss[0][D3DTSS_COLOROP], g_tss[0][D3DTSS_ALPHAOP]);
        {
            using GetRS_t = HRESULT(WINAPI*)(void*, DWORD, DWORD*);
            auto get_rs = reinterpret_cast<GetRS_t>((*reinterpret_cast<void***>(device))[21]);
            const DWORD ids[] = {7, 14, 23, 27, 19, 20, 15, 28, 22};
            DWORD vals[9] = {};
            for (int k = 0; k < 9; ++k) {
                get_rs(device, ids[k], &vals[k]);
            }
            Log("  device %p state: zenable %lu zwrite %lu zfunc %lu blend %lu src %lu dst %lu atest %lu fog %lu cull %lu\n",
                device, vals[0], vals[1], vals[2], vals[3], vals[4], vals[5], vals[6], vals[7], vals[8]);
        }
        if (vertices && fvf == 0x1C4) {
            const float* v = static_cast<const float*>(vertices);
            for (DWORD k = 0; k < vcount && k < 24; ++k) {
                const float* p = v + k * 8;
                Log("  v%lu: x %.1f y %.1f z %.5f rhw %.6f diffuse %08lX spec %08lX u %.4f v %.4f\n", k,
                    p[0], p[1], p[2], p[3], reinterpret_cast<const DWORD*>(p)[4],
                    reinterpret_cast<const DWORD*>(p)[5], p[6], p[7]);
            }
            if (indices) {
                Log("  idx: %u %u %u %u %u %u\n", indices[0], indices[1], indices[2], indices[3], indices[4], indices[5]);
            }
        } else {
            Log("  fvf 0x%lX\n", fvf);
        }
    }
}

bool SkipDraw() {
    ReloadFilter();
    const LONG index = g_frame_draw++;
    for (int i = 0; i < g_filter_count; ++i) {
        const FilterRule& r = g_filter[i];
        if (r.kind == 9 && index >= static_cast<LONG>(r.a) && index < static_cast<LONG>(r.b)) {
            ++g_draw_counts[4];
            return true;
        }
        // (counted below when matched)
        if ((r.kind == 1 && r.a < 256 && g_rs[r.a] == r.b) ||
            (r.kind == 2 && r.a < 8 && r.b < 32 && g_tss[r.a][r.b] == r.c) ||
            (r.kind == 3 && r.a < 8 &&
             reinterpret_cast<DWORD>(g_texture[r.a]) == r.b)) {
            ++g_draw_counts[4];
            return true;
        }
        if ((r.kind == 7 || r.kind == 8) && g_texture[0]) {
            const DWORD* sum = TexSumSlot(reinterpret_cast<DWORD>(g_texture[0]), false);
            if (sum && *sum &&
                ((r.kind == 7 && r.a && *sum % r.a == r.b) || (r.kind == 8 && *sum == r.a))) {
                ++g_draw_counts[4];
                return true;
            }
        }
    }
    return false;
}

using SetTexture_t = HRESULT(WINAPI*)(void*, DWORD, void*);
using DrawPrimVB_t = HRESULT(WINAPI*)(void*, DWORD, void*, DWORD, DWORD, DWORD);
using DrawIdxVB_t = HRESULT(WINAPI*)(void*, DWORD, void*, DWORD, DWORD, WORD*, DWORD, DWORD);
SetTexture_t g_original_set_texture = nullptr;
DrawPrimVB_t g_original_draw_prim_vb = nullptr;
DrawIdxVB_t g_original_draw_idx_vb = nullptr;

void PatchTraceDevice(void* device);

HRESULT WINAPI Hook_SetTexture(void* device, DWORD stage, void* texture) {
    PatchTraceDevice(device);
    if (stage < 8) {
        g_texture[stage] = texture;
    }
    return g_original_set_texture(device, stage, texture);
}

HRESULT WINAPI Hook_DrawPrimitiveVB(void* device, DWORD type, void* vb, DWORD start,
                                    DWORD count, DWORD flags) {
    ++g_draw_counts[2];
    NoteDrawState("DrawPrimitiveVB", type, 0xFFF, count);
    if (SkipDraw()) {
        return D3D_OK;
    }
    return g_original_draw_prim_vb(device, type, vb, start, count, flags);
}

HRESULT WINAPI Hook_DrawIndexedPrimitiveVB(void* device, DWORD type, void* vb, DWORD start,
                                           DWORD vcount, WORD* indices, DWORD icount,
                                           DWORD flags) {
    ++g_draw_counts[3];
    NoteDrawState("DrawIndexedPrimitiveVB", type, 0xFFE, icount);
    if (SkipDraw()) {
        return D3D_OK;
    }
    return g_original_draw_idx_vb(device, type, vb, start, vcount, indices, icount, flags);
}

HRESULT WINAPI Hook_SetRenderState(void* device, DWORD state, DWORD value) {
    ReloadFilter();
    for (int i = 0; i < g_filter_count; ++i) {
        if (g_filter[i].kind == 4 && g_filter[i].a == state) {
            value = g_filter[i].b;
        }
    }
    if (state < 256) {
        g_rs[state] = value;
    }
    HRESULT result = g_original_set_render_state(device, state, value);
    if (FirstTime((1ull << 60) | (static_cast<unsigned long long>(state) << 32) | value)) {
        Log("d3d: RS %lu = 0x%lX -> 0x%08lX\n", state, value, result);
    }
    return result;
}

HRESULT WINAPI Hook_SetTextureStageState(void* device, DWORD stage, DWORD type, DWORD value) {
    PatchTraceDevice(device);
    for (int i = 0; i < g_filter_count; ++i) {
        if (g_filter[i].kind == 5 && g_filter[i].a == stage && g_filter[i].b == type) {
            value = g_filter[i].c;
        }
    }
    if (stage < 8 && type < 32) {
        g_tss[stage][type] = value;
    }
    HRESULT result = g_original_set_tss(device, stage, type, value);
    bool split = false;
    for (int i = 0; i < g_filter_count; ++i) {
        split = split || g_filter[i].kind == 6;
    }
    if (split && type == D3DTSS_ADDRESS) {
        g_original_set_tss(device, stage, D3DTSS_ADDRESSU, value);
        g_original_set_tss(device, stage, D3DTSS_ADDRESSV, value);
    }
    if (FirstTime((2ull << 60) | (static_cast<unsigned long long>(stage) << 48) |
                  (static_cast<unsigned long long>(type) << 32) | value)) {
        Log("d3d: TSS stage %lu type %lu = 0x%lX -> 0x%08lX\n", stage, type, value, result);
    }
    return result;
}

HRESULT WINAPI Hook_ValidateDevice(void* device, DWORD* passes) {
    HRESULT result = g_original_validate(device, passes);
    static unsigned n = 0;
    ++n;
    if (FirstTime((3ull << 60) | static_cast<DWORD>(result)) || (n & (n - 1)) == 0) {
        Log("d3d: ValidateDevice -> 0x%08lX passes %lu (call %u)\n", result,
            passes ? *passes : 0, n);
    }
    return result;
}

HRESULT WINAPI Hook_DrawPrimitive(void* device, DWORD type, DWORD fvf, void* vertices,
                                  DWORD count, DWORD flags) {
    ++g_draw_counts[0];
    QueueTexture(g_texture[0]);
    ScanVertices(vertices, fvf, count, 0);
    NoteDrawState("DrawPrimitive", type, fvf, count);
    if (SkipDraw()) {
        return D3D_OK;
    }
    HRESULT result = g_original_draw_prim(device, type, fvf, vertices, count, flags);
    ProbeAfterDraw(device, "DP", type, count, vertices, fvf, count, nullptr);
    if (FirstTime((4ull << 60) | (static_cast<unsigned long long>(type) << 40) |
                  (static_cast<unsigned long long>(fvf) << 8) | (FAILED(result) ? 1 : 0))) {
        Log("d3d: DrawPrimitive type %lu fvf 0x%lX -> 0x%08lX\n", type, fvf, result);
    }
    return result;
}

HRESULT WINAPI Hook_DrawIndexedPrimitive(void* device, DWORD type, DWORD fvf, void* vertices,
                                         DWORD vcount, WORD* indices, DWORD icount,
                                         DWORD flags) {
    ++g_draw_counts[1];
    QueueTexture(g_texture[0]);
    ScanVertices(vertices, fvf, vcount, icount / 3);
    NoteDrawState("DrawIndexedPrimitive", type, fvf, icount);
    if (SkipDraw()) {
        return D3D_OK;
    }
    HRESULT result =
        g_original_draw_idx(device, type, fvf, vertices, vcount, indices, icount, flags);
    ProbeAfterDraw(device, "DIP", type, icount, vertices, fvf, vcount, indices);
    if (FirstTime((5ull << 60) | (static_cast<unsigned long long>(type) << 40) |
                  (static_cast<unsigned long long>(fvf) << 8) | (FAILED(result) ? 1 : 0))) {
        Log("d3d: DrawIndexedPrimitive type %lu fvf 0x%lX -> 0x%08lX\n", type, fvf, result);
    }
    return result;
}

void LogDeviceCaps(void* device) {
    D3DDEVICEDESC7 caps{};
    auto get_caps = reinterpret_cast<GetCaps_t>((*reinterpret_cast<void***>(device))[3]);
    if (FAILED(get_caps(device, &caps))) {
        return;
    }
    Log("d3d caps: devcaps 0x%08lX texopcaps 0x%08lX stages %u textures %u "
        "raster 0x%08lX zcmp 0x%08lX srcblend 0x%08lX dstblend 0x%08lX texcaps 0x%08lX "
        "filter 0x%08lX\n",
        caps.dwDevCaps, caps.dwTextureOpCaps, caps.wMaxTextureBlendStages,
        caps.wMaxSimultaneousTextures, caps.dpcTriCaps.dwRasterCaps, caps.dpcTriCaps.dwZCmpCaps,
        caps.dpcTriCaps.dwSrcBlendCaps, caps.dpcTriCaps.dwDestBlendCaps,
        caps.dpcTriCaps.dwTextureCaps, caps.dpcTriCaps.dwTextureFilterCaps);
}

// Hot-patch a Windows system function (MSVC /hotpatch layout: "mov edi,edi"
// at the entry and five padding bytes before it). Returns the address that
// continues the original function, or nullptr if the layout does not match.
void* HotPatch(void* target, void* hook) {
    auto* p = static_cast<unsigned char*>(target);
    if (p[0] != 0x8B || p[1] != 0xFF) {
        return nullptr;
    }
    for (int i = 1; i <= 5; ++i) {
        if (p[-i] != 0xCC && p[-i] != 0x90) {
            return nullptr;
        }
    }
    DWORD old = 0;
    if (!VirtualProtect(p - 5, 7, PAGE_EXECUTE_READWRITE, &old)) {
        return nullptr;
    }
    p[-5] = 0xE9;
    *reinterpret_cast<LONG*>(p - 4) =
        static_cast<LONG>(static_cast<unsigned char*>(hook) - p);
    *reinterpret_cast<volatile WORD*>(p) = 0xF9EB;  // jmp short -7
    VirtualProtect(p - 5, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p - 5, 7);
    return p + 2;
}

// The Direct3D 7 runtime gives every device its own copy of the vtable and
// can switch a device to another copy, so the trace hooks the shared
// functions themselves (once) instead of vtable slots.
bool g_hot_patched[48] = {};

void PatchTrace(void** vtable, int index, void* hook, void** original) {
    if (g_hot_patched[index] || vtable[index] == hook) {
        return;
    }
    if (!*original) {
        void* resume = HotPatch(vtable[index], hook);
        if (resume) {
            *original = resume;
            g_hot_patched[index] = true;
            Log("d3d trace: slot %d hot-patched at %p\n", index, vtable[index]);
            return;
        }
        *original = vtable[index];
        Log("d3d trace: slot %d is vtable-patched (no hot-patch layout)\n", index);
    }
    PatchSlot(vtable, index, hook);
}


// IDirect3D7::EnumDevices (slot 3): GameOS counts a display device as usable
// for 3D only if one of its Direct3D devices has hardware rasterization
// (D3DDEVCAPS_HWRASTERIZATION, 0x80000); without one it uses its software
// renderer and the game shows "Hardware Error". Each device is logged once.
using D3DEnumCallback_t = HRESULT(CALLBACK*)(char* description, char* name, void* desc,
                                             void* context);
using D3DEnumDevices_t = HRESULT(WINAPI*)(void*, D3DEnumCallback_t, void*);
D3DEnumDevices_t g_original_d3d_enum = nullptr;

struct D3DEnumContext {
    D3DEnumCallback_t callback;
    void* context;
};

HRESULT CALLBACK D3DEnumLogger(char* description, char* name, void* desc, void* context) {
    static char seen[8][64] = {};
    bool logged = false;
    for (auto& s : seen) {
        if (name && strncmp(s, name, sizeof(s) - 1) == 0) {
            logged = true;
            break;
        }
    }
    if (!logged && name) {
        for (auto& s : seen) {
            if (!s[0]) {
                strncpy_s(s, name, _TRUNCATE);
                break;
            }
        }
        const DWORD caps = desc ? *static_cast<const DWORD*>(desc) : 0;
        Log("d3d device \"%s\" (%s): devcaps 0x%08lX%s\n", name,
            description ? description : "", caps,
            (caps & 0x80000) ? " hardware rasterization" : "");
    }
    const D3DEnumContext* c = static_cast<const D3DEnumContext*>(context);
    return c->callback(description, name, desc, c->context);
}

HRESULT WINAPI Hook_D3DEnumDevices(void* d3d, D3DEnumCallback_t callback, void* context) {
    if (!callback) {
        return g_original_d3d_enum(d3d, callback, context);
    }
    D3DEnumContext c = {callback, context};
    const HRESULT result = g_original_d3d_enum(d3d, &D3DEnumLogger, &c);
    if (FAILED(result)) {
        Log("d3d EnumDevices failed 0x%08lX\n", static_cast<unsigned long>(result));
    }
    return result;
}

HRESULT WINAPI Hook_D3DCreateDevice(void* d3d, REFCLSID clsid, IDirectDrawSurface7* target,
                                    void** device) {
    HRESULT result = g_original_create_device(d3d, clsid, target, device);
    if (FAILED(result)) {
        // IID_IDirect3DHALDevice 84E63DE0, IID_IDirect3DTnLHalDevice F5049E78,
        // IID_IDirect3DRGBDevice A4665C60 (software).
        Log("d3d CreateDevice %08lX failed 0x%08lX\n", clsid.Data1,
            static_cast<unsigned long>(result));
    }
    if (SUCCEEDED(result) && device && *device) {
        void** vtable = *reinterpret_cast<void***>(*device);
        if (vtable[10] != reinterpret_cast<void*>(&Hook_D3DClear)) {
            if (!g_original_clear) {
                g_original_clear = reinterpret_cast<D3DClear_t>(vtable[10]);
            }
            const bool ok = PatchSlot(vtable, 10, reinterpret_cast<void*>(&Hook_D3DClear));
            Log("d3d device created: Clear hook %s\n", ok ? "ok" : "failed");
        }
        // After the Clear and trace hooks, so the census counts the game's
        // calls to them too.
        if (g_d3d_trace) {
            PatchTraceDevice(*device);
        }
        mw4census::Interface(mw4census::Kind::Device7, *device);
        mw4census::NoteDevice(*device, clsid.Data1, target);
        if (g_d3d_trace) {
            ++g_draw_counts[5];
            Log("d3d device %p vtable %p clsid %08lX via d3d %p (vtable %p); DP %p DIP %p\n",
                *device, vtable, clsid.Data1, d3d, *reinterpret_cast<void***>(d3d), vtable[25],
                vtable[26]);
            static bool caps_logged = false;
            if (!caps_logged) {
                caps_logged = true;
                LogDeviceCaps(*device);
            }
        }
    }
    return result;
}

// Patches the trace slots on the vtable a device currently uses. Called at
// device creation and from the hot-patched SetTexture/SetTextureStageState
// hooks, which see every device even after the runtime switched its vtable.
void PatchTraceDevice(void* device) {
    void** vtable = *reinterpret_cast<void***>(device);
    if (vtable[26] == reinterpret_cast<void*>(&Hook_DrawIndexedPrimitive)) {
        return;
    }
    // With the census on, each vtable once: its thunks sit in the slots
    // (wrapping the hooks below), so the slot check above does not match.
    static void** patched_vtables[64];
    static int patched_count = 0;
    if (g_d3d_census) {
        for (int i = 0; i < patched_count; ++i) {
            if (patched_vtables[i] == vtable) {
                return;
            }
        }
        if (patched_count < 64) {
            patched_vtables[patched_count++] = vtable;
        }
    }
    PatchTrace(vtable, 37, reinterpret_cast<void*>(&Hook_SetTextureStageState),
               reinterpret_cast<void**>(&g_original_set_tss));
    PatchTrace(vtable, 35, reinterpret_cast<void*>(&Hook_SetTexture),
               reinterpret_cast<void**>(&g_original_set_texture));
    PatchTrace(vtable, 20, reinterpret_cast<void*>(&Hook_SetRenderState),
               reinterpret_cast<void**>(&g_original_set_render_state));
    PatchTrace(vtable, 25, reinterpret_cast<void*>(&Hook_DrawPrimitive),
               reinterpret_cast<void**>(&g_original_draw_prim));
    PatchTrace(vtable, 38, reinterpret_cast<void*>(&Hook_ValidateDevice),
               reinterpret_cast<void**>(&g_original_validate));
    PatchTrace(vtable, 31, reinterpret_cast<void*>(&Hook_DrawPrimitiveVB),
               reinterpret_cast<void**>(&g_original_draw_prim_vb));
    PatchTrace(vtable, 32, reinterpret_cast<void*>(&Hook_DrawIndexedPrimitiveVB),
               reinterpret_cast<void**>(&g_original_draw_idx_vb));
    PatchTrace(vtable, 26, reinterpret_cast<void*>(&Hook_DrawIndexedPrimitive),
               reinterpret_cast<void**>(&g_original_draw_idx));
    static int logged = 0;
    if (logged < 16) {
        ++logged;
        Log("d3d trace: device %p vtable %p patched\n", device, vtable);
    }
}

HRESULT WINAPI Hook_DDQueryInterface(void* self, REFIID iid, void** out) {
    HRESULT result = g_original_dd_qi(self, iid, out);
    if (g_d3d_trace && SUCCEEDED(result) && out && *out) {
        Log("DD QI %p iid %08lX -> %p vtable %p\n", self, iid.Data1, *out,
            *reinterpret_cast<void***>(*out));
    }
    mw4census::NoteQueryInterface("DirectDraw7", iid);
    static const GUID kIID_DirectDraw1 = {0x6C14DB80, 0xA733, 0x11CE,
                                          {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
    if (g_d3d_census && SUCCEEDED(result) && out && *out && IsEqualGUID(iid, kIID_DirectDraw1)) {
        mw4census::Interface(mw4census::Kind::DirectDraw1, *out);
    }
    if (g_d3d_census && SUCCEEDED(result) && out && *out && IsEqualGUID(iid, kIID_IDirect3D7)) {
        // A vertex buffer of our own reveals that interface's vtable (made
        // before IDirect3D7 is instrumented, so it is not counted).
        auto* d3d = static_cast<IDirect3D7*>(*out);
        D3DVERTEXBUFFERDESC vb_desc = {sizeof(vb_desc), D3DVBCAPS_SYSTEMMEMORY, D3DFVF_XYZRHW, 4};
        IDirect3DVertexBuffer7* vb = nullptr;
        if (SUCCEEDED(d3d->CreateVertexBuffer(&vb_desc, &vb, 0)) && vb) {
            mw4census::Interface(mw4census::Kind::VertexBuffer7, vb);
            vb->Release();
        }
    }
    if (SUCCEEDED(result) && out && *out && IsEqualGUID(iid, kIID_IDirect3D7)) {
        // A slot the census wrapped does not hold the hook itself; it is set
        // again here and wrapped again below (the same thunk).
        void** vtable = *reinterpret_cast<void***>(*out);
        if (vtable[4] != reinterpret_cast<void*>(&Hook_D3DCreateDevice)) {
            if (!g_original_create_device) {
                g_original_create_device = reinterpret_cast<D3DCreateDevice_t>(vtable[4]);
            }
            PatchSlot(vtable, 4, reinterpret_cast<void*>(&Hook_D3DCreateDevice));
        }
        if (vtable[3] != reinterpret_cast<void*>(&Hook_D3DEnumDevices)) {
            if (!g_original_d3d_enum) {
                g_original_d3d_enum = reinterpret_cast<D3DEnumDevices_t>(vtable[3]);
            }
            PatchSlot(vtable, 3, reinterpret_cast<void*>(&Hook_D3DEnumDevices));
        }
        mw4census::Interface(mw4census::Kind::Direct3D7, *out);
    }
    return result;
}

// The IDirectDraw7 vtable is shared by every DirectDraw object, but the hooks
// written into it do not stay there: by the time GameOS creates its next
// DirectDraw object (display rebuild, resolution change, mission start) the
// slots hold the original functions again. Every DirectDraw object is
// therefore checked, and the hooks re-applied when they are gone; otherwise
// the mission device never gets the Clear and depth-buffer fixes (per-frame
// display rebuild and see-through terrain come back).
void PatchDirectDrawVtable(IDirectDraw7* ddraw) {
    if (!ddraw) {
        return;
    }
    auto* vtable = *reinterpret_cast<void***>(ddraw);
    if (!vtable) {
        return;
    }
    if (g_original_dd_vtable[6]) {
        if (vtable[0] == reinterpret_cast<void*>(&Hook_DDQueryInterface)) {
            return;
        }
        const bool ok = PatchSlot(vtable, 0, reinterpret_cast<void*>(&Hook_DDQueryInterface)) &&
                        PatchSlot(vtable, 6, reinterpret_cast<void*>(&Hook_CreateSurface)) &&
                        PatchSlot(vtable, 14, reinterpret_cast<void*>(&Hook_GetGDISurface)) &&
                        PatchSlot(vtable, 23, reinterpret_cast<void*>(&Hook_GetAvailableVidMem));
        static unsigned repatched = 0;
        const unsigned n = ++repatched;
        if ((n & (n - 1)) == 0) {
            Log("DirectDraw vtable %p had lost its hooks; re-applied %s (time %u)\n", vtable,
                ok ? "ok" : "FAILED", n);
        }
        return;
    }
    memcpy(g_original_dd_vtable, vtable, sizeof(g_original_dd_vtable));
    g_original_create_surface =
        reinterpret_cast<CreateSurface_t>(g_original_dd_vtable[6]);
    g_original_get_gdi_surface =
        reinterpret_cast<GetGDISurface_t>(g_original_dd_vtable[14]);

    void* patched[30] = {};
    memcpy(patched, g_original_dd_vtable, sizeof(patched));
    patched[6] = reinterpret_cast<void*>(&Hook_CreateSurface);
    patched[14] = reinterpret_cast<void*>(&Hook_GetGDISurface);
    g_original_dd_qi = reinterpret_cast<QueryInterface_t>(g_original_dd_vtable[0]);
    patched[0] = reinterpret_cast<void*>(&Hook_DDQueryInterface);
    g_original_get_vidmem = reinterpret_cast<GetAvailableVidMem_t>(g_original_dd_vtable[23]);
    patched[23] = reinterpret_cast<void*>(&Hook_GetAvailableVidMem);

    DWORD old_protect = 0;
    if (!VirtualProtect(vtable, sizeof(patched), PAGE_READWRITE, &old_protect)) {
        return;
    }
    memcpy(vtable, patched, sizeof(patched));
    VirtualProtect(vtable, sizeof(patched), old_protect, &old_protect);
}

}  // namespace

extern "C" {
void* g_pfn_AcquireDDThreadLock = nullptr;
void* g_pfn_CompleteCreateSysmemSurface = nullptr;
void* g_pfn_D3DParseUnknownCommand = nullptr;
void* g_pfn_DDGetAttachedSurfaceLcl = nullptr;
void* g_pfn_DDInternalLock = nullptr;
void* g_pfn_DDInternalUnlock = nullptr;
void* g_pfn_DSoundHelp = nullptr;
void* g_pfn_DirectDrawCreateClipper = nullptr;
void* g_pfn_DirectDrawEnumerateA = nullptr;
void* g_pfn_DirectDrawEnumerateExA = nullptr;
void* g_pfn_DirectDrawEnumerateExW = nullptr;
void* g_pfn_DirectDrawEnumerateW = nullptr;
void* g_pfn_DllCanUnloadNow = nullptr;
void* g_pfn_DllGetClassObject = nullptr;
void* g_pfn_GetDDSurfaceLocal = nullptr;
void* g_pfn_GetOLEThunkData = nullptr;
void* g_pfn_GetSurfaceFromDC = nullptr;
void* g_pfn_RegisterSpecialCase = nullptr;
void* g_pfn_ReleaseDDThreadLock = nullptr;
void* g_pfn_SetAppCompatData = nullptr;
}  // extern "C"

// Initialization is lazy (on first exported call), not in DllMain: loading
// system ddraw/d3dim700, reading the ini and patching code under the loader
// lock could deadlock. INIT_ONCE serializes concurrent first calls.
namespace {
HINSTANCE g_instance = nullptr;
INIT_ONCE g_ddraw_init_once = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK DdrawInitOnce(PINIT_ONCE, PVOID, PVOID*) {
    LoadConfig();
    Log("ddraw proxy attached\n");
    if (g_d3d_census) {
        mw4census::Init(&Log, g_instance);
    }
    PatchD3DimLimit();
    Resolve("DirectDrawCreate");
    g_pfn_AcquireDDThreadLock = reinterpret_cast<void*>(Resolve("AcquireDDThreadLock"));
    g_pfn_CompleteCreateSysmemSurface = reinterpret_cast<void*>(Resolve("CompleteCreateSysmemSurface"));
    g_pfn_D3DParseUnknownCommand = reinterpret_cast<void*>(Resolve("D3DParseUnknownCommand"));
    g_pfn_DDGetAttachedSurfaceLcl = reinterpret_cast<void*>(Resolve("DDGetAttachedSurfaceLcl"));
    g_pfn_DDInternalLock = reinterpret_cast<void*>(Resolve("DDInternalLock"));
    g_pfn_DDInternalUnlock = reinterpret_cast<void*>(Resolve("DDInternalUnlock"));
    g_pfn_DSoundHelp = reinterpret_cast<void*>(Resolve("DSoundHelp"));
    g_pfn_DirectDrawCreateClipper = reinterpret_cast<void*>(Resolve("DirectDrawCreateClipper"));
    g_pfn_DirectDrawEnumerateA = reinterpret_cast<void*>(Resolve("DirectDrawEnumerateA"));
    g_pfn_DirectDrawEnumerateExA = reinterpret_cast<void*>(Resolve("DirectDrawEnumerateExA"));
    g_pfn_DirectDrawEnumerateExW = reinterpret_cast<void*>(Resolve("DirectDrawEnumerateExW"));
    g_pfn_DirectDrawEnumerateW = reinterpret_cast<void*>(Resolve("DirectDrawEnumerateW"));
    g_pfn_DllCanUnloadNow = reinterpret_cast<void*>(Resolve("DllCanUnloadNow"));
    g_pfn_DllGetClassObject = reinterpret_cast<void*>(Resolve("DllGetClassObject"));
    g_pfn_GetDDSurfaceLocal = reinterpret_cast<void*>(Resolve("GetDDSurfaceLocal"));
    g_pfn_GetOLEThunkData = reinterpret_cast<void*>(Resolve("GetOLEThunkData"));
    g_pfn_GetSurfaceFromDC = reinterpret_cast<void*>(Resolve("GetSurfaceFromDC"));
    g_pfn_RegisterSpecialCase = reinterpret_cast<void*>(Resolve("RegisterSpecialCase"));
    g_pfn_ReleaseDDThreadLock = reinterpret_cast<void*>(Resolve("ReleaseDDThreadLock"));
    g_pfn_SetAppCompatData = reinterpret_cast<void*>(Resolve("SetAppCompatData"));
    return TRUE;
}
}  // namespace

extern "C" void EnsureDdrawInit() {
    InitOnceExecuteOnce(&g_ddraw_init_once, DdrawInitOnce, nullptr, nullptr);
}

#define MW4_DDRAW_THUNK(name)                      \
    extern "C" __declspec(naked) void Proxy_##name() { \
        __asm { pushad }                           \
        __asm { call EnsureDdrawInit }             \
        __asm { popad }                            \
        __asm { jmp dword ptr[g_pfn_##name] }      \
    }

MW4_DDRAW_THUNK(AcquireDDThreadLock)
MW4_DDRAW_THUNK(CompleteCreateSysmemSurface)
MW4_DDRAW_THUNK(D3DParseUnknownCommand)
MW4_DDRAW_THUNK(DDGetAttachedSurfaceLcl)
MW4_DDRAW_THUNK(DDInternalLock)
MW4_DDRAW_THUNK(DDInternalUnlock)
MW4_DDRAW_THUNK(DSoundHelp)
MW4_DDRAW_THUNK(DirectDrawCreateClipper)
MW4_DDRAW_THUNK(DirectDrawEnumerateA)
MW4_DDRAW_THUNK(DirectDrawEnumerateExA)
MW4_DDRAW_THUNK(DirectDrawEnumerateExW)
MW4_DDRAW_THUNK(DirectDrawEnumerateW)
MW4_DDRAW_THUNK(DllCanUnloadNow)
MW4_DDRAW_THUNK(DllGetClassObject)
MW4_DDRAW_THUNK(GetDDSurfaceLocal)
MW4_DDRAW_THUNK(GetOLEThunkData)
MW4_DDRAW_THUNK(GetSurfaceFromDC)
MW4_DDRAW_THUNK(RegisterSpecialCase)
MW4_DDRAW_THUNK(ReleaseDDThreadLock)
MW4_DDRAW_THUNK(SetAppCompatData)

namespace {

// Fullscreen presents with Flip. The menus use the original 800x600 display
// mode there, so nothing is scaled; the hook only serves frame capture.
HRESULT WINAPI Hook_Flip(IDirectDrawSurface7* self, IDirectDrawSurface7* target,
                         DWORD flags) {
    if (g_capture_enabled) {
        wchar_t path[MAX_PATH];
        if (TakeShotRequest(path, MAX_PATH)) {
            IDirectDrawSurface7* back = target;
            bool release = false;
            if (!back) {
                DDSCAPS2 caps{};
                caps.dwCaps = DDSCAPS_BACKBUFFER;
                release = SUCCEEDED(self->GetAttachedSurface(&caps, &back)) && back;
            }
            DDSURFACEDESC2 desc{};
            desc.dwSize = sizeof(desc);
            HDC dc = nullptr;
            if (back && SUCCEEDED(back->GetSurfaceDesc(&desc)) && SUCCEEDED(back->GetDC(&dc))) {
                RECT all = {0, 0, static_cast<LONG>(desc.dwWidth), static_cast<LONG>(desc.dwHeight)};
                WriteShot(path, dc, all.right, all.bottom, all, all);
                back->ReleaseDC(dc);
            }
            if (release) {
                back->Release();
            }
        }
    }
    return g_original_flip(self, target, flags);
}

}  // namespace
// Reports where the picture was last drawn scaled (view, client coordinates)
// and its own size in render pixels. Returns FALSE when recent frames were not
// scaled, so callers leave the cursor untouched.
extern "C" BOOL WINAPI Mw4FrontendViewport(RECT* view, SIZE* content) {
    EnsureDdrawInit();
    EnterCriticalSection(&g_view_lock);
    const bool recent = g_view_time != 0 && GetTickCount() - g_view_time < 500;
    if (recent) {
        *view = g_view;
        *content = g_view_content;
    }
    LeaveCriticalSection(&g_view_lock);
    return recent ? TRUE : FALSE;
}

extern "C" HRESULT WINAPI Proxy_DirectDrawCreate(GUID* guid, IDirectDraw** out,
                                                 IUnknown* outer) {
    EnsureDdrawInit();
    if (g_backend_d3d11) {
        return mw4d3d11::CreateDirectDrawV1(guid, out);
    }
    auto fn = reinterpret_cast<DirectDrawCreate_t>(Resolve("DirectDrawCreate"));
    if (!fn) {
        return E_FAIL;
    }
    HRESULT result = fn(guid, out, outer);
    if (SUCCEEDED(result) && out && *out) {
        PatchDirectDrawVtable(reinterpret_cast<IDirectDraw7*>(*out));
        if (g_d3d_trace) {
            void** vt = *reinterpret_cast<void***>(*out);
            Log("DirectDrawCreate -> %p vtable %p (QI slot %s)\n", *out, vt,
                vt[0] == reinterpret_cast<void*>(&Hook_DDQueryInterface) ? "hooked" : "NOT hooked");
        }
    }
    return result;
}

extern "C" HRESULT WINAPI Proxy_DirectDrawCreateEx(GUID* guid, void** out,
                                                   REFIID iid, IUnknown* outer) {
    EnsureDdrawInit();
    if (g_backend_d3d11) {
        return mw4d3d11::CreateDirectDraw(guid, iid, out);
    }
    auto fn =
        reinterpret_cast<DirectDrawCreateEx_t>(Resolve("DirectDrawCreateEx"));
    if (!fn) {
        return E_FAIL;
    }
    HRESULT result = fn(guid, out, iid, outer);
    static const GUID kIID_DirectDraw7 = {0x15e65ec0, 0x3b9c, 0x11d2,
                                          {0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b}};
    if (g_d3d_census && SUCCEEDED(result) && out && *out && IsEqualGUID(iid, kIID_DirectDraw7)) {
        auto* ddraw = static_cast<IDirectDraw7*>(*out);
        static bool clipper_seen = false;
        if (!clipper_seen) {
            // A clipper of our own reveals that interface's vtable (made
            // before IDirectDraw7 is instrumented, so it is not counted).
            IDirectDrawClipper* clipper = nullptr;
            if (SUCCEEDED(ddraw->CreateClipper(0, &clipper, nullptr)) && clipper) {
                clipper_seen = true;
                mw4census::Interface(mw4census::Kind::Clipper, clipper);
                clipper->Release();
            }
        }
    }
    if (SUCCEEDED(result) && out && *out) {
        PatchDirectDrawVtable(reinterpret_cast<IDirectDraw7*>(*out));
        if (g_d3d_trace) {
            void** vt = *reinterpret_cast<void***>(*out);
            Log("DirectDrawCreateEx -> %p vtable %p (QI slot %s)\n", *out, vt,
                vt[0] == reinterpret_cast<void*>(&Hook_DDQueryInterface) ? "hooked" : "NOT hooked");
        }
    }
    if (g_d3d_census && SUCCEEDED(result) && out && *out && IsEqualGUID(iid, kIID_DirectDraw7)) {
        // After this hook's own slots, so the census counts the game's calls
        // to them too. (PatchDirectDrawVtable then finds a thunk where it
        // looks for its QueryInterface hook, sets the hooks again, and they
        // are wrapped again here with the same thunks.)
        mw4census::Interface(mw4census::Kind::DirectDraw7, *out);
    }
    return result;
}

extern "C" __declspec(dllexport) int Mw4D3DLimitRemoved() {
    EnsureDdrawInit();
    // Direct3D 11 has no 2048-pixel render target limit.
    return (g_d3d_limit_removed || g_backend_d3d11) ? 1 : 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        g_instance = instance;
        InitializeCriticalSection(&g_view_lock);
    } else if (reason == DLL_PROCESS_DETACH) {
        mw4census::Finish();
    }
    return TRUE;
}
// The proxy's log, for hdmovie.cpp.
void DdrawLog(const char* fmt, ...) {
    if (g_log == INVALID_HANDLE_VALUE) {
        return;
    }
    char buffer[1024];
    va_list args;
    va_start(args, fmt);
    int n = _vsnprintf_s(buffer, sizeof(buffer), _TRUNCATE, fmt, args);
    va_end(args);
    if (n > 0) {
        DWORD written = 0;
        WriteFile(g_log, buffer, static_cast<DWORD>(n), &written, nullptr);
    }
}

// Services for the Direct3D 11 backend (d3d11_backend.h).
namespace mw4ddraw {
void Log(const char* fmt, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, fmt);
    int n = _vsnprintf_s(buffer, sizeof(buffer), _TRUNCATE, fmt, args);
    va_end(args);
    if (n != 0) {  // -1: truncated, still logged
        ::Log("%s", buffer);
    }
}
FARPROC RealExport(const char* name) { return ::Resolve(name); }
RECT FitAspect(int width, int height, int content_w, int content_h) {
    return ::FitAspect(width, height, content_w, content_h);
}
void PublishFrontendView(const RECT& view, int content_w, int content_h) {
    ::PublishFrontendView(view, content_w, content_h);
}
int ShellMode() { return ::ShellModeFromHook(); }
bool CaptureEnabled() { return g_capture_enabled; }
bool TakeShotRequest(wchar_t* out_path, size_t cch) { return ::TakeShotRequest(out_path, cch); }
bool AimMarker(const RECT& area, AimGeometry* out) { return ::ComputeAimMarker(area, out); }
bool MenuLanczos() { return g_stretch_enabled && g_filter_lanczos; }
bool NativeRes() { return g_native_res; }
bool SharpText() { return g_sharp_text; }
bool SmoothIcons() { return g_smooth_icons; }

bool SafeWriteCode(void* address, const void* data, size_t size) {
    if (!address || !data || size == 0) {
        return false;
    }
    const DWORD self = GetCurrentProcessId();
    const DWORD self_tid = GetCurrentThreadId();
    const uintptr_t lo = reinterpret_cast<uintptr_t>(address);
    const uintptr_t hi = lo + size;
    for (int attempt = 0; attempt < 20; ++attempt) {
        HANDLE threads[512] = {};
        int count = 0;
        bool conflict = false;
        bool failed = false;
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            break;
        }
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        if (Thread32First(snapshot, &entry)) {
            do {
                if (entry.th32OwnerProcessID != self || entry.th32ThreadID == self_tid) {
                    continue;
                }
                HANDLE thread = OpenThread(
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                    entry.th32ThreadID);
                if (!thread) {
                    continue;
                }
                if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
                    CloseHandle(thread);
                    continue;
                }
                CONTEXT context{};
                context.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(thread, &context) && context.Eip >= lo && context.Eip < hi) {
                    ResumeThread(thread);
                    CloseHandle(thread);
                    conflict = true;
                    break;
                }
                if (count >= 512) {
                    ResumeThread(thread);
                    CloseHandle(thread);
                    failed = true;
                    break;
                }
                threads[count++] = thread;
            } while (Thread32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
        if (conflict || failed) {
            for (int i = 0; i < count; ++i) {
                ResumeThread(threads[i]);
                CloseHandle(threads[i]);
            }
            if (conflict && attempt < 19) {
                Sleep(1);
                continue;
            }
            break;
        }
        DWORD old = 0;
        bool ok = VirtualProtect(address, size, PAGE_READWRITE, &old) != FALSE;
        if (ok) {
            memcpy(address, data, size);
            VirtualProtect(address, size, old, &old);
            FlushInstructionCache(GetCurrentProcess(), address, size);
        }
        for (int i = 0; i < count; ++i) {
            ResumeThread(threads[i]);
            CloseHandle(threads[i]);
        }
        return ok;
    }
    DWORD old = 0;
    if (!VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    memcpy(address, data, size);
    VirtualProtect(address, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), address, size);
    return true;
}
}  // namespace mw4ddraw
