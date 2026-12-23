// Development-only DirectDraw / Direct3D 7 API census ([debug] d3d_census=1),
// issue #70.
//
// Counts every method call on every DirectDraw and Direct3D 7 interface the
// game touches, split by caller (the game executable, or anything else: this
// hook's own calls, other modules) and by phase (the 800x600 shell or a
// mission). The result is the exact API surface a replacement Direct3D 11
// backend has to implement.
//
// Each vtable slot is replaced with a counting thunk that continues to what
// the slot held, so the slots this hook already replaced (Blt, Clear, ...)
// are counted with the game as their caller. Most ddraw.dll / d3dim700.dll
// functions on current Windows have no hot-patch prologue, so the functions
// themselves are not patched.
//
// The surface and DirectDraw vtables are shared by every object of their
// kind; the runtime puts the original DirectDraw slots back when it creates
// another DirectDraw object, so every object seen is checked again. Each
// Direct3D device has its own vtable copy, and the runtime can switch a
// device to another copy: the device's SetTexture (hot-patchable) is
// watched, and a device arriving there with a vtable not seen yet gets it
// instrumented.
//
// Output: mw4hook-census-<pid>.txt in the game directory, rewritten every few
// seconds while counts change and when the process detaches.
//
// This is a runtime hook only. No file on disk is modified.

#include <windows.h>
#include <ddraw.h>
#include <d3d.h>

#include <intrin.h>
#include <stdio.h>
#include <string.h>

#include "d3d_census.h"

namespace mw4census {
namespace {

bool GamePath(const wchar_t* leaf, wchar_t* out, size_t cch) {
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

// Method names in vtable order, generated from the Windows SDK's ddraw.h and
// d3d.h (DECLARE_INTERFACE_ blocks).
const char* const kIDirectDraw7[] = {  // 30
    "QueryInterface", "AddRef", "Release", "Compact", "CreateClipper", "CreatePalette",
    "CreateSurface", "DuplicateSurface", "EnumDisplayModes", "EnumSurfaces", "FlipToGDISurface",
    "GetCaps", "GetDisplayMode", "GetFourCCCodes", "GetGDISurface", "GetMonitorFrequency",
    "GetScanLine", "GetVerticalBlankStatus", "Initialize", "RestoreDisplayMode",
    "SetCooperativeLevel", "SetDisplayMode", "WaitForVerticalBlank", "GetAvailableVidMem",
    "GetSurfaceFromDC", "RestoreAllSurfaces", "TestCooperativeLevel", "GetDeviceIdentifier",
    "StartModeTest", "EvaluateMode",
};
const char* const kIDirectDrawSurface7[] = {  // 49
    "QueryInterface", "AddRef", "Release", "AddAttachedSurface", "AddOverlayDirtyRect", "Blt",
    "BltBatch", "BltFast", "DeleteAttachedSurface", "EnumAttachedSurfaces", "EnumOverlayZOrders",
    "Flip", "GetAttachedSurface", "GetBltStatus", "GetCaps", "GetClipper", "GetColorKey", "GetDC",
    "GetFlipStatus", "GetOverlayPosition", "GetPalette", "GetPixelFormat", "GetSurfaceDesc",
    "Initialize", "IsLost", "Lock", "ReleaseDC", "Restore", "SetClipper", "SetColorKey",
    "SetOverlayPosition", "SetPalette", "Unlock", "UpdateOverlay", "UpdateOverlayDisplay",
    "UpdateOverlayZOrder", "GetDDInterface", "PageLock", "PageUnlock", "SetSurfaceDesc",
    "SetPrivateData", "GetPrivateData", "FreePrivateData", "GetUniquenessValue",
    "ChangeUniquenessValue", "SetPriority", "GetPriority", "SetLOD", "GetLOD",
};
const char* const kIDirect3D7[] = {  // 8
    "QueryInterface", "AddRef", "Release", "EnumDevices", "CreateDevice", "CreateVertexBuffer",
    "EnumZBufferFormats", "EvictManagedTextures",
};
const char* const kIDirect3DDevice7[] = {  // 49
    "QueryInterface", "AddRef", "Release", "GetCaps", "EnumTextureFormats", "BeginScene",
    "EndScene", "GetDirect3D", "SetRenderTarget", "GetRenderTarget", "Clear", "SetTransform",
    "GetTransform", "SetViewport", "MultiplyTransform", "GetViewport", "SetMaterial",
    "GetMaterial", "SetLight", "GetLight", "SetRenderState", "GetRenderState", "BeginStateBlock",
    "EndStateBlock", "PreLoad", "DrawPrimitive", "DrawIndexedPrimitive", "SetClipStatus",
    "GetClipStatus", "DrawPrimitiveStrided", "DrawIndexedPrimitiveStrided", "DrawPrimitiveVB",
    "DrawIndexedPrimitiveVB", "ComputeSphereVisibility", "GetTexture", "SetTexture",
    "GetTextureStageState", "SetTextureStageState", "ValidateDevice", "ApplyStateBlock",
    "CaptureStateBlock", "DeleteStateBlock", "CreateStateBlock", "Load", "LightEnable",
    "GetLightEnable", "SetClipPlane", "GetClipPlane", "GetInfo",
};
const char* const kIDirect3DVertexBuffer7[] = {  // 9
    "QueryInterface", "AddRef", "Release", "Lock", "Unlock", "ProcessVertices",
    "GetVertexBufferDesc", "Optimize", "ProcessVerticesStrided",
};
const char* const kIDirectDrawClipper[] = {  // 9
    "QueryInterface", "AddRef", "Release", "GetClipList", "GetHWnd", "Initialize",
    "IsClipListChanged", "SetClipList", "SetHWnd",
};
const char* const kIDirectDrawPalette[] = {  // 7
    "QueryInterface", "AddRef", "Release", "GetCaps", "GetEntries", "Initialize", "SetEntries",
};
const char* const kIDirectDrawGammaControl[] = {  // 5
    "QueryInterface", "AddRef", "Release", "GetGammaRamp", "SetGammaRamp",
};

struct InterfaceInfo {
    const char* name;
    const char* const* methods;
    int count;
};

const InterfaceInfo kInterfaces[] = {
    {"IDirectDraw7", kIDirectDraw7, 30},
    {"IDirectDrawSurface7", kIDirectDrawSurface7, 49},
    {"IDirect3D7", kIDirect3D7, 8},
    {"IDirect3DDevice7", kIDirect3DDevice7, 49},
    {"IDirect3DVertexBuffer7", kIDirect3DVertexBuffer7, 9},
    {"IDirectDrawClipper", kIDirectDrawClipper, 9},
    {"IDirectDrawPalette", kIDirectDrawPalette, 7},
    {"IDirectDrawGammaControl", kIDirectDrawGammaControl, 5},
    // The older interfaces blade.dll asks for: their methods are the first
    // ones of the version 7 interfaces, in the same order.
    {"IDirectDraw", kIDirectDraw7, 23},
    {"IDirectDrawSurface", kIDirectDrawSurface7, 36},
    {"IDirectDrawSurface2", kIDirectDrawSurface7, 39},
};
constexpr int kInterfaceCount = 11;
constexpr int kSlotsPerInterface = 64;
constexpr int kCounters = kInterfaceCount * kSlotsPerInterface;
constexpr int kThunkSize = 64;
constexpr int kThunkArea = 256 * 1024;
constexpr int kPhases = 3;  // shell, mission, unknown

// Live counters, written by the thunks: [interface * 64 + slot][0 = game
// exe, 1 = other caller].
volatile LONG g_live[kCounters][2];
// Totals per phase, folded in from the live counters.
LONGLONG g_total[kPhases][kCounters][2];
LONG g_folded[kCounters][2];
LONGLONG g_frames[kPhases];
int g_phase = 2;
// The last caller outside the game exe, per counter (written by the thunks),
// and the distinct modules seen there.
volatile DWORD g_last_other[kCounters];
HMODULE g_other_modules[kCounters][4];

// Per-call detail for the calls whose arguments decide the backend design:
// CreateSurface (caps), Blt (destination / source caps, flags, stretched),
// Lock (caps, flags) and GetDC (caps).
enum DetailOp { kCreateSurface, kBlt, kLock, kGetDC, kDraw, kDetailOps };
const char* const kDetailNames[kDetailOps] = {"CreateSurface", "Blt", "Lock", "GetDC", "Draw"};
struct Detail {
    int op;
    DWORD caps;
    DWORD flags;
    DWORD extra;  // Blt: source caps; Lock: 1 = rect given
    DWORD size;   // Blt: 1 = stretched; Draw: render target width << 16 | height
    LONG game;
    LONG other;
    HMODULE other_module;  // the first caller outside the game exe
};
Detail g_details[1024];
int g_detail_count = 0;
SRWLOCK g_detail_lock = SRWLOCK_INIT;

using GetCaps_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, DDSCAPS2*);
GetCaps_t g_real_get_caps = nullptr;  // the surface GetCaps behind any thunk

// The slot contents a detail hook continues to, per vtable.
struct Next {
    void** vtable;
    int iface;
    int slot;
    void* next;
};
Next g_next[256];
int g_next_count = 0;

// One thunk per (counter, target); reused when a slot is patched again.
struct Thunk {
    int counter;
    void* target;
    unsigned char* code;
};
Thunk g_thunk_list[kThunkArea / kThunkSize];
int g_thunk_count = 0;

void** g_vtables[256];
int g_vtable_kind[256];
int g_vtable_count = 0;

bool g_enabled = false;
LogFn g_log = nullptr;
unsigned char* g_thunks = nullptr;
DWORD g_exe_lo = 0;
DWORD g_exe_hi = 0;
CRITICAL_SECTION g_lock;
DWORD g_last_write = 0;
bool g_dirty = false;

struct IidSeen {
    char who[24];
    GUID iid;
    LONG count;
};
IidSeen g_iids[64];
int g_iid_count = 0;

void Log(const char* fmt, ...) {
    if (!g_log) {
        return;
    }
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    _vsnprintf_s(buffer, sizeof(buffer), _TRUNCATE, fmt, args);
    va_end(args);
    g_log("%s", buffer);
}

bool IsThunk(const void* p) {
    const auto* b = static_cast<const unsigned char*>(p);
    return g_thunks && b >= g_thunks && b < g_thunks + kThunkArea;
}

// The counting thunk for |counter| that continues at |target|:
//   push eax; mov eax,[esp+4]            ; the caller's return address
//   cmp eax,exe_lo; jb other; cmp eax,exe_hi; jae other
//   lock inc [game]; pop eax; jmp target
// other:
//   mov [last_other],eax; lock inc [other]; pop eax; jmp target
unsigned char* GetThunk(int counter, void* target) {
    for (int i = 0; i < g_thunk_count; ++i) {
        if (g_thunk_list[i].counter == counter && g_thunk_list[i].target == target) {
            return g_thunk_list[i].code;
        }
    }
    if (!g_thunks || (g_thunk_count + 1) * kThunkSize > kThunkArea) {
        return nullptr;
    }
    unsigned char* t = g_thunks + g_thunk_count * kThunkSize;
    unsigned char* p = t;
    auto put8 = [&p](unsigned char b) { *p++ = b; };
    auto put32 = [&p](DWORD v) {
        memcpy(p, &v, 4);
        p += 4;
    };
    auto jmp = [&](void* to) {
        put8(0xE9);
        put32(static_cast<DWORD>(static_cast<unsigned char*>(to) - (p + 4)));
    };
    put8(0x50);                                    // push eax
    put8(0x8B), put8(0x44), put8(0x24), put8(4);   // mov eax,[esp+4]
    put8(0x3D), put32(g_exe_lo);                   // cmp eax,lo
    put8(0x72);                                    // jb other
    unsigned char* jb = p++;
    put8(0x3D), put32(g_exe_hi);                   // cmp eax,hi
    put8(0x73);                                    // jae other
    unsigned char* jae = p++;
    put8(0xF0), put8(0xFF), put8(0x05);            // lock inc [game]
    put32(reinterpret_cast<DWORD>(&g_live[counter][0]));
    put8(0x58);                                    // pop eax
    jmp(target);
    unsigned char* other = p;
    *jb = static_cast<unsigned char>(other - (jb + 1));
    *jae = static_cast<unsigned char>(other - (jae + 1));
    put8(0xA3);                                    // mov [last_other],eax
    put32(reinterpret_cast<DWORD>(&g_last_other[counter]));
    put8(0xF0), put8(0xFF), put8(0x05);            // lock inc [other]
    put32(reinterpret_cast<DWORD>(&g_live[counter][1]));
    put8(0x58);                                    // pop eax
    jmp(target);
    FlushInstructionCache(GetCurrentProcess(), t, kThunkSize);
    g_thunk_list[g_thunk_count++] = {counter, target, t};
    return t;
}

bool FromGame(const void* caller) {
    const DWORD a = reinterpret_cast<DWORD>(caller);
    return a >= g_exe_lo && a < g_exe_hi;
}

void Note(int op, DWORD caps, DWORD flags, DWORD extra, DWORD size, const void* caller) {
    const bool game = FromGame(caller);
    AcquireSRWLockExclusive(&g_detail_lock);
    int i = 0;
    for (; i < g_detail_count; ++i) {
        const Detail& d = g_details[i];
        if (d.op == op && d.caps == caps && d.flags == flags && d.extra == extra && d.size == size) {
            break;
        }
    }
    if (i == g_detail_count && g_detail_count < 1024) {
        g_details[i] = {op, caps, flags, extra, size, 0, 0, nullptr};
        ++g_detail_count;
    }
    if (i < g_detail_count) {
        ++(game ? g_details[i].game : g_details[i].other);
        if (!game && !g_details[i].other_module) {
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCWSTR>(caller), &g_details[i].other_module);
        }
    }
    ReleaseSRWLockExclusive(&g_detail_lock);
}

DWORD CapsOf(IDirectDrawSurface7* surface) {
    DDSCAPS2 caps{};
    if (!surface || !g_real_get_caps || FAILED(g_real_get_caps(surface, &caps))) {
        return 0;
    }
    return caps.dwCaps;
}

// What a detail hook continues to for |self|'s vtable. The Direct3D runtime
// makes new device vtables by copying one (thunks included), so a vtable
// can arrive here that was never patched: it then continues where the last
// vtable patched for that slot did (the same runtime function, or the d3d
// trace's hook in front of it). A call is never dropped.
void SetNext(void** vtable, int iface, int slot, void* next);

void* NextFor(const void* self, int iface, int slot) {
    void** vtable = *static_cast<void** const*>(self);
    void* last = nullptr;
    for (int i = 0; i < g_next_count; ++i) {
        if (g_next[i].iface == iface && g_next[i].slot == slot) {
            if (g_next[i].vtable == vtable) {
                return g_next[i].next;
            }
            last = g_next[i].next;
        }
    }
    if (last) {
        EnterCriticalSection(&g_lock);
        SetNext(vtable, iface, slot, last);
        LeaveCriticalSection(&g_lock);
        Log("d3d census: %s::%s: vtable %p copied with thunks; continuing at %p\n",
            kInterfaces[iface].name, kInterfaces[iface].methods[slot], vtable, last);
    }
    return last;
}

using CreateSurface_t = HRESULT(WINAPI*)(IDirectDraw7*, DDSURFACEDESC2*, IDirectDrawSurface7**,
                                         IUnknown*);
using Blt_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, RECT*, IDirectDrawSurface7*, RECT*, DWORD,
                               DDBLTFX*);
using Lock_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, RECT*, DDSURFACEDESC2*, DWORD, HANDLE);
using GetDC_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, HDC*);

// System-memory textures that are also render targets (blade.dll writes
// them itself): kept to be saved as pictures, and their binds counted.
IDirectDrawSurface7* volatile g_soft_targets[4];
volatile LONG g_soft_binds[4];

// The thunk jumps (not calls) here, so _ReturnAddress() is the game's call.
HRESULT WINAPI Detail_CreateSurface(IDirectDraw7* self, DDSURFACEDESC2* desc,
                                    IDirectDrawSurface7** out, IUnknown* outer) {
    auto next = reinterpret_cast<CreateSurface_t>(NextFor(self, 0, 6));
    if (!next) {
        Log("d3d census: no continuation for a detail hook; call failed\n");
        return DDERR_GENERIC;
    }
    const HRESULT result = next(self, desc, out, outer);
    const DWORD soft = DDSCAPS_TEXTURE | DDSCAPS_3DDEVICE | DDSCAPS_SYSTEMMEMORY;
    if (SUCCEEDED(result) && desc && out && *out && (desc->ddsCaps.dwCaps & soft) == soft) {
        for (auto& t : g_soft_targets) {
            if (!t) {
                (*out)->AddRef();  // kept alive for the picture dumps (debug only)
                t = *out;
                Log("d3d census: software render target %p %lux%lu\n", *out, desc->dwWidth,
                    desc->dwHeight);
                break;
            }
        }
    }
    if (desc) {
        const DWORD pf = (desc->dwFlags & DDSD_PIXELFORMAT)
                             ? (desc->ddpfPixelFormat.dwRGBBitCount << 16) |
                                   (desc->ddpfPixelFormat.dwFlags & 0xFFFF)
                             : 0;
        Note(kCreateSurface, desc->ddsCaps.dwCaps, desc->dwFlags, pf, 0, _ReturnAddress());
    }
    return result;
}

HRESULT WINAPI Detail_Blt(IDirectDrawSurface7* self, RECT* dest_rect, IDirectDrawSurface7* src,
                          RECT* src_rect, DWORD flags, DDBLTFX* fx) {
    auto next = reinterpret_cast<Blt_t>(NextFor(self, 1, 5));
    if (!next) {
        Log("d3d census: no continuation for a detail hook; call failed\n");
        return DDERR_GENERIC;
    }
    DWORD stretched = 0;
    if (dest_rect && src_rect) {
        stretched = (dest_rect->right - dest_rect->left != src_rect->right - src_rect->left ||
                     dest_rect->bottom - dest_rect->top != src_rect->bottom - src_rect->top)
                        ? 1
                        : 0;
    } else if (dest_rect || src_rect) {
        stretched = 2;  // one rect given: compared against a whole surface
    }
    Note(kBlt, CapsOf(self), flags, CapsOf(src), stretched, _ReturnAddress());
    return next(self, dest_rect, src, src_rect, flags, fx);
}

HRESULT WINAPI Detail_Lock(IDirectDrawSurface7* self, RECT* rect, DDSURFACEDESC2* desc,
                           DWORD flags, HANDLE event) {
    auto next = reinterpret_cast<Lock_t>(NextFor(self, 1, 25));
    if (!next) {
        Log("d3d census: no continuation for a detail hook; call failed\n");
        return DDERR_GENERIC;
    }
    Note(kLock, CapsOf(self), flags, rect ? 1 : 0, 0, _ReturnAddress());
    return next(self, rect, desc, flags, event);
}

HRESULT WINAPI Detail_GetDC(IDirectDrawSurface7* self, HDC* dc) {
    auto next = reinterpret_cast<GetDC_t>(NextFor(self, 1, 17));
    if (!next) {
        Log("d3d census: no continuation for a detail hook; call failed\n");
        return DDERR_GENERIC;
    }
    Note(kGetDC, CapsOf(self), 0, 0, 0, _ReturnAddress());
    return next(self, dc);
}

// Devices by object: the device type (CLSID Data1) and its render target.
struct DeviceInfo {
    void* device;
    DWORD clsid;
    DWORD caps;
    DWORD size;
};
DeviceInfo g_devices[64];
volatile LONG g_device_count = 0;

void DrawNote(void* device, DWORD type, const void* caller) {
    DWORD clsid = 0, caps = 0, size = 0;
    for (LONG i = g_device_count - 1; i >= 0; --i) {
        if (g_devices[i].device == device) {
            clsid = g_devices[i].clsid;
            caps = g_devices[i].caps;
            size = g_devices[i].size;
            break;
        }
    }
    Note(kDraw, caps, clsid, type, size, caller);
}

using DrawPrim_t = HRESULT(WINAPI*)(void*, DWORD, DWORD, void*, DWORD, DWORD);
using DrawIdx_t = HRESULT(WINAPI*)(void*, DWORD, DWORD, void*, DWORD, WORD*, DWORD, DWORD);

HRESULT WINAPI Detail_DrawPrimitive(void* device, DWORD type, DWORD fvf, void* vertices,
                                    DWORD count, DWORD flags) {
    auto next = reinterpret_cast<DrawPrim_t>(NextFor(device, 3, 25));
    if (!next) {
        Log("d3d census: no continuation for a detail hook; call failed\n");
        return DDERR_GENERIC;
    }
    DrawNote(device, type, _ReturnAddress());
    return next(device, type, fvf, vertices, count, flags);
}

HRESULT WINAPI Detail_DrawIndexedPrimitive(void* device, DWORD type, DWORD fvf, void* vertices,
                                           DWORD vcount, WORD* indices, DWORD icount,
                                           DWORD flags) {
    auto next = reinterpret_cast<DrawIdx_t>(NextFor(device, 3, 26));
    if (!next) {
        Log("d3d census: no continuation for a detail hook; call failed\n");
        return DDERR_GENERIC;
    }
    DrawNote(device, 0x100 | type, _ReturnAddress());
    return next(device, type, fvf, vertices, vcount, indices, icount, flags);
}

void* DetailHook(int iface, int slot) {
    if (iface == 3 && slot == 25) {
        return reinterpret_cast<void*>(&Detail_DrawPrimitive);
    }
    if (iface == 3 && slot == 26) {
        return reinterpret_cast<void*>(&Detail_DrawIndexedPrimitive);
    }
    if (iface == 0 && slot == 6) {
        return reinterpret_cast<void*>(&Detail_CreateSurface);
    }
    if (iface == 1 && slot == 5) {
        return reinterpret_cast<void*>(&Detail_Blt);
    }
    if (iface == 1 && slot == 25) {
        return reinterpret_cast<void*>(&Detail_Lock);
    }
    if (iface == 1 && slot == 17) {
        return reinterpret_cast<void*>(&Detail_GetDC);
    }
    return nullptr;
}

void SetNext(void** vtable, int iface, int slot, void* next) {
    for (int i = 0; i < g_next_count; ++i) {
        if (g_next[i].vtable == vtable && g_next[i].iface == iface && g_next[i].slot == slot) {
            g_next[i].next = next;
            return;
        }
    }
    if (g_next_count < 256) {
        g_next[g_next_count] = {vtable, iface, slot, next};
        MemoryBarrier();
        ++g_next_count;
    }
}

// Puts a counting thunk in every slot of |vtable| that does not hold one.
// Returns the number of slots patched.
int PatchVtable(int iface, void** vtable) {
    int patched = 0;
    const int slots = kInterfaces[iface].count;
    for (int slot = 0; slot < slots; ++slot) {
        void* current = vtable[slot];
        if (!current || IsThunk(current)) {
            continue;
        }
        if (iface == 1 && slot == 14 && !g_real_get_caps) {
            g_real_get_caps = reinterpret_cast<GetCaps_t>(current);
        }
        void* target = current;
        if (void* detail = DetailHook(iface, slot)) {
            SetNext(vtable, iface, slot, current);
            target = detail;
        }
        unsigned char* thunk = GetThunk(iface * kSlotsPerInterface + slot, target);
        if (!thunk) {
            break;
        }
        DWORD old = 0;
        if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &old)) {
            continue;
        }
        InterlockedExchangePointer(&vtable[slot], thunk);
        VirtualProtect(&vtable[slot], sizeof(void*), old, &old);
        ++patched;
    }
    bool known = false;
    for (int i = 0; i < g_vtable_count; ++i) {
        known = known || g_vtables[i] == vtable;
    }
    if (!known && g_vtable_count < 256) {
        g_vtables[g_vtable_count] = vtable;
        g_vtable_kind[g_vtable_count++] = iface;
    }
    if (patched) {
        Log("d3d census: %s vtable %p: %d slot(s) %s\n", kInterfaces[iface].name, vtable, patched,
            known ? "patched again" : "patched");
    }
    return patched;
}

// Device watcher: IDirect3DDevice7::SetTexture is hot-patched (or chained in
// front of the d3d trace's hot-patch) so devices whose vtable the runtime
// switched get the new copy instrumented.
using SetTexture_t = HRESULT(WINAPI*)(void*, DWORD, void*);
SetTexture_t g_watch_next = nullptr;
void** volatile g_watch_last_vtable = nullptr;

HRESULT WINAPI Watch_SetTexture(void* device, DWORD stage, void* texture) {
    for (int i = 0; i < 4; ++i) {
        if (texture && g_soft_targets[i] == texture) {
            InterlockedIncrement(&g_soft_binds[i]);
        }
    }
    void** vtable = *static_cast<void***>(device);
    if (vtable == g_watch_last_vtable) {
        return g_watch_next(device, stage, texture);
    }
    EnterCriticalSection(&g_lock);
    PatchVtable(3, vtable);
    LeaveCriticalSection(&g_lock);
    // The d3d trace (behind this watcher) patches a new vtable's slots too;
    // wrap what it set as well.
    const HRESULT result = g_watch_next(device, stage, texture);
    EnterCriticalSection(&g_lock);
    PatchVtable(3, vtable);
    LeaveCriticalSection(&g_lock);
    g_watch_last_vtable = vtable;
    return result;
}

// Hot-patches |fn| ("mov edi,edi" with five padding bytes before it) to
// |hook|, or chains in front of a hot-patch already there. Returns what the
// hook must call to continue, or nullptr.
void* HotPatchOrChain(void* fn, void* hook) {
    auto* p = static_cast<unsigned char*>(fn);
    if (p[0] == 0xEB && p[1] == 0xF9 && p[-5] == 0xE9) {
        LONG rel = 0;
        memcpy(&rel, p - 4, 4);
        void* existing = p + rel;
        if (existing == hook) {
            return nullptr;
        }
        DWORD old = 0;
        if (!VirtualProtect(p - 4, 4, PAGE_EXECUTE_READWRITE, &old)) {
            return nullptr;
        }
        InterlockedExchange(reinterpret_cast<volatile LONG*>(p - 4),
                            static_cast<LONG>(static_cast<unsigned char*>(hook) - p));
        VirtualProtect(p - 4, 4, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p - 5, 7);
        return existing;
    }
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
    *reinterpret_cast<LONG*>(p - 4) = static_cast<LONG>(static_cast<unsigned char*>(hook) - p);
    *reinterpret_cast<volatile WORD*>(p) = 0xF9EB;  // jmp short -7
    VirtualProtect(p - 5, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p - 5, 7);
    return p + 2;
}

void WatchDevices(void** vtable) {
    if (g_watch_next) {
        return;
    }
    void* fn = vtable[35];
    if (IsThunk(fn)) {
        // Already counted: find the function behind the thunk.
        for (int i = 0; i < g_thunk_count; ++i) {
            if (g_thunk_list[i].code == fn) {
                fn = g_thunk_list[i].target;
                break;
            }
        }
    }
    void* next = HotPatchOrChain(fn, reinterpret_cast<void*>(&Watch_SetTexture));
    if (next) {
        g_watch_next = reinterpret_cast<SetTexture_t>(next);
        Log("d3d census: device watcher on SetTexture %p\n", fn);
    } else {
        Log("d3d census: no device watcher (SetTexture %p not hot-patchable); devices whose "
            "vtable changes are counted only from creation\n", fn);
    }
}

// DDSCAPS_* bits as names, e.g. "TEXTURE|SYSMEM|MIPMAP|COMPLEX".
void DecodeCaps(DWORD caps, char* out, size_t size) {
    static const struct {
        DWORD bit;
        const char* name;
    } kBits[] = {
        {DDSCAPS_PRIMARYSURFACE, "PRIMARY"}, {DDSCAPS_BACKBUFFER, "BACKBUF"},
        {DDSCAPS_OFFSCREENPLAIN, "OFFSCREEN"}, {DDSCAPS_TEXTURE, "TEXTURE"},
        {DDSCAPS_3DDEVICE, "3DDEVICE"}, {DDSCAPS_ZBUFFER, "ZBUFFER"},
        {DDSCAPS_SYSTEMMEMORY, "SYSMEM"}, {DDSCAPS_VIDEOMEMORY, "VIDMEM"},
        {DDSCAPS_LOCALVIDMEM, "LOCAL"}, {DDSCAPS_NONLOCALVIDMEM, "AGP"},
        {DDSCAPS_MIPMAP, "MIPMAP"}, {DDSCAPS_COMPLEX, "COMPLEX"},
        {DDSCAPS_FLIP, "FLIP"}, {DDSCAPS_FRONTBUFFER, "FRONTBUF"},
        {DDSCAPS_WRITEONLY, "WRITEONLY"}, {DDSCAPS_OWNDC, "OWNDC"},
        {DDSCAPS_ALLOCONLOAD, "ALLOCONLOAD"}, {0x00800000 /* execute buffer (DDSCAPS_RESERVED2) */, "EXECBUF"},
        {DDSCAPS_ALPHA, "ALPHA"}, {DDSCAPS_PALETTE, "PALETTE"},
    };
    out[0] = '\0';
    if (!caps) {
        strncpy_s(out, size, "-", _TRUNCATE);
        return;
    }
    DWORD rest = caps;
    for (const auto& b : kBits) {
        if (caps & b.bit) {
            if (out[0]) {
                strncat_s(out, size, "|", _TRUNCATE);
            }
            strncat_s(out, size, b.name, _TRUNCATE);
            rest &= ~b.bit;
        }
    }
    if (rest) {
        char hex[16];
        _snprintf_s(hex, sizeof(hex), _TRUNCATE, "%s0x%lX", out[0] ? "|" : "", rest);
        strncat_s(out, size, hex, _TRUNCATE);
    }
}

void WriteReport(const char* why) {
    wchar_t dir[MAX_PATH];
    if (!GamePath(L"", dir, MAX_PATH)) {
        return;
    }
    wchar_t path[MAX_PATH];
    if (swprintf_s(path, MAX_PATH, L"%smw4hook-census-%lu.txt", dir, GetCurrentProcessId()) <= 0) {
        return;
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"w") != 0 || !f) {
        return;
    }
    fprintf(f, "# MW4 DirectDraw/Direct3D 7 census (%s)\n", why);
    fprintf(f, "# frames presented: shell %lld, mission %lld, unknown %lld\n", g_frames[0],
            g_frames[1], g_frames[2]);
    fprintf(f, "# calls per phase; game = called from MW4Mercs.exe, other = any other caller\n");
    fprintf(f, "%-48s %12s %12s %12s %12s %12s %12s\n", "method", "shell.game", "shell.other",
            "mission.game", "mission.other", "unk.game", "unk.other");
    for (int iface = 0; iface < kInterfaceCount; ++iface) {
        bool seen = false;
        for (int v = 0; v < g_vtable_count; ++v) {
            seen = seen || g_vtable_kind[v] == iface;
        }
        int never = 0;
        for (int slot = 0; slot < kInterfaces[iface].count; ++slot) {
            const int c = iface * kSlotsPerInterface + slot;
            LONGLONG sum = 0;
            for (int ph = 0; ph < kPhases; ++ph) {
                sum += g_total[ph][c][0] + g_total[ph][c][1];
            }
            if (sum == 0) {
                ++never;
                continue;
            }
            char label[96];
            _snprintf_s(label, sizeof(label), _TRUNCATE, "%s::%s", kInterfaces[iface].name,
                        kInterfaces[iface].methods[slot]);
            fprintf(f, "%-48s %12lld %12lld %12lld %12lld %12lld %12lld\n", label,
                    g_total[0][c][0], g_total[0][c][1], g_total[1][c][0], g_total[1][c][1],
                    g_total[2][c][0], g_total[2][c][1]);
        }
        if (!seen) {
            fprintf(f, "# %s: no object seen (not instrumented)\n", kInterfaces[iface].name);
        } else if (never) {
            fprintf(f, "# %s: %d method(s) never called:", kInterfaces[iface].name, never);
            for (int slot = 0; slot < kInterfaces[iface].count; ++slot) {
                const int c = iface * kSlotsPerInterface + slot;
                LONGLONG sum = 0;
                for (int ph = 0; ph < kPhases; ++ph) {
                    sum += g_total[ph][c][0] + g_total[ph][c][1];
                }
                if (sum == 0) {
                    fprintf(f, " %s", kInterfaces[iface].methods[slot]);
                }
            }
            fprintf(f, "\n");
        }
    }
    fprintf(f, "\n# callers outside the game exe (modules seen, sampled)\n");
    for (int c = 0; c < kCounters; ++c) {
        if (!g_other_modules[c][0]) {
            continue;
        }
        fprintf(f, "  %s::%s:", kInterfaces[c / kSlotsPerInterface].name,
                kInterfaces[c / kSlotsPerInterface].methods[c % kSlotsPerInterface]);
        for (HMODULE m : g_other_modules[c]) {
            wchar_t file[MAX_PATH] = L"?";
            if (m && GetModuleFileNameW(m, file, MAX_PATH)) {
                fprintf(f, " %ls", file);
            }
        }
        fprintf(f, "\n");
    }
    fprintf(f, "\n# call detail: op, surface caps, flags, extra, game calls, other calls\n");
    fprintf(f, "#   CreateSurface: caps = requested caps, flags = DDSD_*, extra = bits << 16 | DDPF_*\n");
    fprintf(f, "#   Blt: caps = destination, flags = DDBLT_*, extra = source caps, stretched 1/0 (2: one rect)\n");
    fprintf(f, "#   Lock: flags = DDLOCK_*, extra = 1 when a rect is given\n");
    fprintf(f, "#   Draw: caps = the device's render target, flags = device CLSID Data1 (84E63DE0 HAL,\n"
               "#         F5049E78 T&L HAL, A4665C60 RGB software), extra = primitive type\n"
               "#         (0x100 + type: indexed), then the render target size\n");
    fprintf(f, "#   the last column is the first caller outside the game exe\n");
    AcquireSRWLockShared(&g_detail_lock);
    for (int op = 0; op < kDetailOps; ++op) {
        for (int i = 0; i < g_detail_count; ++i) {
            const Detail& d = g_details[i];
            if (d.op != op) {
                continue;
            }
            char caps[160];
            char extra[160];
            DecodeCaps(d.caps, caps, sizeof(caps));
            if (op == kBlt) {
                DecodeCaps(d.extra, extra, sizeof(extra));
            } else {
                _snprintf_s(extra, sizeof(extra), _TRUNCATE, "0x%08lX", d.extra);
            }
            char note[16] = "       ";
            if (op == kBlt) {
                strcpy_s(note, d.size == 1 ? "stretch" : d.size == 2 ? "onerect" : "1:1    ");
            } else if (op == kDraw) {
                _snprintf_s(note, sizeof(note), _TRUNCATE, "%lux%lu", d.size >> 16, d.size & 0xFFFF);
            }
            wchar_t module[MAX_PATH] = L"";
            if (d.other_module) {
                GetModuleFileNameW(d.other_module, module, MAX_PATH);
            }
            fprintf(f, "  %-13s caps %-44s flags 0x%08lX extra %-44s %-9s %10ld %10ld %ls\n",
                    kDetailNames[op], caps, d.flags, extra, note, d.game, d.other, module);
        }
    }
    ReleaseSRWLockShared(&g_detail_lock);
    for (int i = 0; i < 4; ++i) {
        if (g_soft_targets[i]) {
            fprintf(f, "\n# software render target %d (%p): bound as a texture %ld time(s)\n", i,
                    static_cast<void*>(g_soft_targets[i]), g_soft_binds[i]);
        }
    }
    fprintf(f, "\n# vtables instrumented: %d\n", g_vtable_count);
    fprintf(f, "# QueryInterface requests (by the interface asked)\n");
    for (int i = 0; i < g_iid_count; ++i) {
        const GUID& g = g_iids[i].iid;
        fprintf(f, "  %-20s {%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X} x%ld\n",
                g_iids[i].who, g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2],
                g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7], g_iids[i].count);
    }
    fclose(f);
}

// Saves a software render target as mw4hook-census-soft<index>-<phase>.bmp
// (24-bit, any RGB format), overwritten at each dump.
void DumpSurface(IDirectDrawSurface7* surface, int index, int phase) {
    if (!surface) {
        return;
    }
    DDSURFACEDESC2 desc{};
    desc.dwSize = sizeof(desc);
    if (FAILED(surface->Lock(nullptr, &desc, DDLOCK_READONLY | DDLOCK_WAIT, nullptr))) {
        return;
    }
    const DWORD w = desc.dwWidth;
    const DWORD h = desc.dwHeight;
    const DDPIXELFORMAT& pf = desc.ddpfPixelFormat;
    const DWORD bpp = pf.dwRGBBitCount / 8;
    auto channel = [](DWORD pixel, DWORD mask) -> unsigned char {
        if (!mask) {
            return 0;
        }
        DWORD shift = 0;
        while (!((mask >> shift) & 1)) {
            ++shift;
        }
        const DWORD max = mask >> shift;
        return static_cast<unsigned char>(((pixel & mask) >> shift) * 255 / max);
    };
    const DWORD row = (w * 3 + 3) & ~3u;
    unsigned char* pixels = static_cast<unsigned char*>(calloc(row, h));
    if (pixels && (bpp == 2 || bpp == 4)) {
        for (DWORD y = 0; y < h; ++y) {
            const auto* src = static_cast<const unsigned char*>(desc.lpSurface) + y * desc.lPitch;
            unsigned char* dst = pixels + (h - 1 - y) * row;
            for (DWORD x = 0; x < w; ++x) {
                DWORD p = 0;
                memcpy(&p, src + x * bpp, bpp);
                dst[x * 3 + 0] = channel(p, pf.dwBBitMask);
                dst[x * 3 + 1] = channel(p, pf.dwGBitMask);
                dst[x * 3 + 2] = channel(p, pf.dwRBitMask);
            }
        }
    }
    surface->Unlock(nullptr);
    if (!pixels) {
        return;
    }
    wchar_t dir[MAX_PATH];
    if (GamePath(L"", dir, MAX_PATH)) {
        wchar_t path[MAX_PATH];
        if (swprintf_s(path, MAX_PATH, L"%smw4hook-census-soft%d-%s.bmp", dir, index,
                       phase == 0 ? L"shell" : L"mission") <= 0) {
            return;
        }
        FILE* f = nullptr;
        if (_wfopen_s(&f, path, L"wb") == 0 && f) {
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof(fh) + sizeof(ih);
            fh.bfSize = fh.bfOffBits + row * h;
            ih.biSize = sizeof(ih);
            ih.biWidth = static_cast<LONG>(w);
            ih.biHeight = static_cast<LONG>(h);
            ih.biPlanes = 1;
            ih.biBitCount = 24;
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&ih, sizeof(ih), 1, f);
            fwrite(pixels, row, h, f);
            fclose(f);
        }
    }
    free(pixels);
}

// Folds the live counters into the current phase's totals.
void Fold() {
    for (int c = 0; c < kCounters; ++c) {
        for (int k = 0; k < 2; ++k) {
            const LONG now = g_live[c][k];
            const LONG delta = now - g_folded[c][k];
            if (delta) {
                g_total[g_phase][c][k] += delta;
                g_folded[c][k] = now;
                g_dirty = true;
            }
        }
        const DWORD caller = g_last_other[c];
        HMODULE module = nullptr;
        if (caller &&
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &module) &&
            module) {
            for (HMODULE& m : g_other_modules[c]) {
                if (m == module) {
                    break;
                }
                if (!m) {
                    m = module;
                    break;
                }
            }
        }
    }
}

}  // namespace

void Init(LogFn log, HMODULE) {
    g_log = log;
    g_enabled = true;
    InitializeCriticalSection(&g_lock);
    const auto base = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    g_exe_lo = reinterpret_cast<DWORD>(base);
    g_exe_hi = g_exe_lo + nt->OptionalHeader.SizeOfImage;
    g_thunks = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, kThunkArea, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    Log("d3d census: on (exe %08lX-%08lX, thunks %p)\n", g_exe_lo, g_exe_hi, g_thunks);
}

bool Enabled() { return g_enabled; }

void Interface(Kind kind, void* object) {
    if (!g_enabled || !object) {
        return;
    }
    void** vtable = *static_cast<void***>(object);
    if (!vtable) {
        return;
    }
    EnterCriticalSection(&g_lock);
    PatchVtable(static_cast<int>(kind), vtable);
    if (kind == Kind::Device7) {
        WatchDevices(vtable);
    }
    LeaveCriticalSection(&g_lock);
}

void NoteDevice(void* device, DWORD clsid, IDirectDrawSurface7* target) {
    if (!g_enabled || !device) {
        return;
    }
    DDSURFACEDESC2 desc{};
    desc.dwSize = sizeof(desc);
    DWORD size = 0;
    if (target && SUCCEEDED(target->GetSurfaceDesc(&desc))) {
        size = (desc.dwWidth << 16) | (desc.dwHeight & 0xFFFF);
    }
    EnterCriticalSection(&g_lock);
    const LONG n = g_device_count;
    if (n < 64) {
        g_devices[n] = {device, clsid, CapsOf(target), size};
        MemoryBarrier();
        g_device_count = n + 1;
    } else {
        // Reuse the oldest slot (devices of earlier display setups).
        g_devices[0] = {device, clsid, CapsOf(target), size};
    }
    LeaveCriticalSection(&g_lock);
    Log("d3d census: device %p clsid %08lX target %lux%lu\n", device, clsid, size >> 16,
        size & 0xFFFF);
}

void NoteQueryInterface(const char* who, const GUID& iid) {
    if (!g_enabled) {
        return;
    }
    EnterCriticalSection(&g_lock);
    int i = 0;
    for (; i < g_iid_count; ++i) {
        if (IsEqualGUID(g_iids[i].iid, iid) && strcmp(g_iids[i].who, who) == 0) {
            break;
        }
    }
    if (i == g_iid_count && g_iid_count < 64) {
        strncpy_s(g_iids[i].who, who, _TRUNCATE);
        g_iids[i].iid = iid;
        g_iids[i].count = 0;
        ++g_iid_count;
    }
    if (i < g_iid_count) {
        ++g_iids[i].count;
    }
    LeaveCriticalSection(&g_lock);
}

void Present(int shell_mode) {
    if (!g_enabled) {
        return;
    }
    const int phase = shell_mode == 1 ? 0 : shell_mode == 0 ? 1 : 2;
    EnterCriticalSection(&g_lock);
    if (phase != g_phase) {
        Fold();  // the calls so far belong to the phase that just ended
        g_phase = phase;
    }
    ++g_frames[phase];
    const DWORD now = GetTickCount();
    if (now - g_last_write > 5000) {
        Fold();
        if (g_dirty) {
            WriteReport("running");
            g_dirty = false;
        }
        g_last_write = now;
        for (int i = 0; i < 4; ++i) {
            DumpSurface(g_soft_targets[i], i, phase);
        }
    }
    LeaveCriticalSection(&g_lock);
}

void Finish() {
    if (!g_enabled) {
        return;
    }
    EnterCriticalSection(&g_lock);
    Fold();
    WriteReport("process detach");
    LeaveCriticalSection(&g_lock);
}

}  // namespace mw4census
