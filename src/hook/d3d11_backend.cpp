// DirectDraw / Direct3D 7 objects for the Direct3D 11 backend (issue #70).
//
// docs/D3D11.md has the API census these follow. In short:
// - blade.dll creates every surface and the devices; GameOS (MW4Mercs.exe)
//   fills system-memory surfaces (Lock, GetDC), uploads textures with Blt,
//   draws pre-transformed triangles and lines, and presents with a Blt onto
//   the primary surface; DirectShow (amstream.dll) writes movie frames into
//   system-memory surfaces through IDirectDrawSurface (v1).
// - System-memory surfaces are plain memory. Video-memory textures, the
//   render target and the depth buffer are Direct3D 11 resources
//   (d3d11_render.cpp). The primary surface is a swap chain on the clipper's
//   window.
// - What the game only asks about (display modes, device caps, z-buffer and
//   texture formats, video memory, the device identifier) is answered by a
//   real DirectDraw object kept for that, so GameOS and blade.dll take the
//   same branches as on the Direct3D 7 path.
//
// Every method the census did not see is a stub that logs its name once.
#include "d3d11_backend.h"

#include <float.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace mw4d3d11 {
namespace {

using mw4ddraw::Log;

CRITICAL_SECTION g_cs;
INIT_ONCE g_cs_once = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK InitLock(PINIT_ONCE, PVOID, PVOID*) {
    InitializeCriticalSection(&g_cs);
    return TRUE;
}

struct Guard {
    Guard() {
        InitOnceExecuteOnce(&g_cs_once, InitLock, nullptr, nullptr);
        EnterCriticalSection(&g_cs);
    }
    ~Guard() { LeaveCriticalSection(&g_cs); }
};

void LogOnceName(const char* name) {
    static const char* seen[256];
    static int count = 0;
    for (int i = 0; i < count; ++i) {
        if (seen[i] == name) {
            return;
        }
    }
    if (count < 256) {
        seen[count++] = name;
    }
    Log("d3d11: not implemented: %s\n", name);
}

#define STUB_RETURN(value)        \
    do {                          \
        LogOnceName(__FUNCTION__); \
        return value;             \
    } while (0)

void LogIid(const char* where, REFIID iid) {
    Log("d3d11: %s: no interface {%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}\n", where,
        iid.Data1, iid.Data2, iid.Data3, iid.Data4[0], iid.Data4[1], iid.Data4[2], iid.Data4[3],
        iid.Data4[4], iid.Data4[5], iid.Data4[6], iid.Data4[7]);
}

class DirectDraw;
class DirectDrawV1;
class Direct3D;
class Surface;
class SurfaceV1;
class Device;

// ---------------------------------------------------------------------------
// Answers taken from the real DirectDraw / Direct3D 7.
// ---------------------------------------------------------------------------

struct DeviceInfo {
    GUID guid;
    D3DDEVICEDESC7 desc;
};
std::vector<DeviceInfo> g_devices;
std::vector<DDPIXELFORMAT> g_texture_formats;
bool g_texture_formats_done = false;

HRESULT CALLBACK CollectDevice(LPSTR, LPSTR, LPD3DDEVICEDESC7 desc, LPVOID) {
    for (const DeviceInfo& d : g_devices) {
        if (IsEqualGUID(d.guid, desc->deviceGUID)) {
            return D3DENUMRET_OK;
        }
    }
    g_devices.push_back({desc->deviceGUID, *desc});
    return D3DENUMRET_OK;
}

HRESULT CALLBACK CollectFormat(LPDDPIXELFORMAT format, LPVOID) {
    g_texture_formats.push_back(*format);
    return D3DENUMRET_OK;
}

// ---------------------------------------------------------------------------
// Clipper
// ---------------------------------------------------------------------------

class Clipper final : public IDirectDrawClipper {
   public:
    LONG refs = 1;
    HWND hwnd = nullptr;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, IID_IDirectDrawClipper)) {
            AddRef();
            *out = this;
            return S_OK;
        }
        LogIid("Clipper::QueryInterface", iid);
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&refs);
        if (n == 0) {
            delete this;
        }
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetClipList(LPRECT, LPRGNDATA, LPDWORD) override {
        STUB_RETURN(DDERR_NOCLIPLIST);
    }
    HRESULT STDMETHODCALLTYPE GetHWnd(HWND* out) override {
        if (!out) {
            return DDERR_INVALIDPARAMS;
        }
        *out = hwnd;
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE Initialize(LPDIRECTDRAW, DWORD) override {
        return DDERR_ALREADYINITIALIZED;
    }
    HRESULT STDMETHODCALLTYPE IsClipListChanged(BOOL* changed) override {
        if (changed) {
            *changed = FALSE;
        }
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE SetClipList(LPRGNDATA, DWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE SetHWnd(DWORD, HWND window) override {
        hwnd = window;
        return DD_OK;
    }
};

// ---------------------------------------------------------------------------
// Surfaces
// ---------------------------------------------------------------------------

enum class Kind { Primary, RenderTarget, Depth, VidTexture, Sys };

const char* KindName(Kind k) {
    switch (k) {
        case Kind::Primary: return "primary";
        case Kind::RenderTarget: return "render target";
        case Kind::Depth: return "depth";
        case Kind::VidTexture: return "texture";
        default: return "system memory";
    }
}

void* g_surface_vtable = nullptr;
void* g_surface_v1_vtable = nullptr;

Surface* AsSurface(void* p);

class SurfaceV1 final : public IDirectDrawSurface2 {
   public:
    explicit SurfaceV1(Surface* owner) : owner_(owner) {}
    Surface* owner_;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE AddAttachedSurface(LPDIRECTDRAWSURFACE2 s) override;
    HRESULT STDMETHODCALLTYPE AddOverlayDirtyRect(LPRECT) override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE Blt(LPRECT dr, LPDIRECTDRAWSURFACE2 src, LPRECT sr, DWORD flags,
                                  LPDDBLTFX fx) override;
    HRESULT STDMETHODCALLTYPE BltBatch(LPDDBLTBATCH, DWORD, DWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE BltFast(DWORD x, DWORD y, LPDIRECTDRAWSURFACE2 src, LPRECT sr,
                                      DWORD flags) override;
    HRESULT STDMETHODCALLTYPE DeleteAttachedSurface(DWORD flags, LPDIRECTDRAWSURFACE2 s) override;
    HRESULT STDMETHODCALLTYPE EnumAttachedSurfaces(LPVOID, LPDDENUMSURFACESCALLBACK) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE EnumOverlayZOrders(DWORD, LPVOID, LPDDENUMSURFACESCALLBACK) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE Flip(LPDIRECTDRAWSURFACE2, DWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE GetAttachedSurface(LPDDSCAPS caps, LPDIRECTDRAWSURFACE2* out) override;
    HRESULT STDMETHODCALLTYPE GetBltStatus(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetCaps(LPDDSCAPS caps) override;
    HRESULT STDMETHODCALLTYPE GetClipper(LPDIRECTDRAWCLIPPER* out) override;
    HRESULT STDMETHODCALLTYPE GetColorKey(DWORD flags, LPDDCOLORKEY key) override;
    HRESULT STDMETHODCALLTYPE GetDC(HDC* dc) override;
    HRESULT STDMETHODCALLTYPE GetFlipStatus(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetOverlayPosition(LPLONG, LPLONG) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE GetPalette(LPDIRECTDRAWPALETTE* out) override {
        if (out) {
            *out = nullptr;
        }
        return DDERR_NOPALETTEATTACHED;
    }
    HRESULT STDMETHODCALLTYPE GetPixelFormat(LPDDPIXELFORMAT format) override;
    HRESULT STDMETHODCALLTYPE GetSurfaceDesc(LPDDSURFACEDESC desc) override;
    HRESULT STDMETHODCALLTYPE Initialize(LPDIRECTDRAW, LPDDSURFACEDESC) override {
        return DDERR_ALREADYINITIALIZED;
    }
    HRESULT STDMETHODCALLTYPE IsLost() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE Lock(LPRECT rect, LPDDSURFACEDESC desc, DWORD flags,
                                   HANDLE event) override;
    HRESULT STDMETHODCALLTYPE ReleaseDC(HDC dc) override;
    HRESULT STDMETHODCALLTYPE Restore() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE SetClipper(LPDIRECTDRAWCLIPPER clipper) override;
    HRESULT STDMETHODCALLTYPE SetColorKey(DWORD flags, LPDDCOLORKEY key) override;
    HRESULT STDMETHODCALLTYPE SetOverlayPosition(LONG, LONG) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE SetPalette(LPDIRECTDRAWPALETTE) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE Unlock(LPVOID) override;
    HRESULT STDMETHODCALLTYPE UpdateOverlay(LPRECT, LPDIRECTDRAWSURFACE2, LPRECT, DWORD,
                                            LPDDOVERLAYFX) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE UpdateOverlayDisplay(DWORD) override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE UpdateOverlayZOrder(DWORD, LPDIRECTDRAWSURFACE2) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE GetDDInterface(LPVOID* out) override;
    HRESULT STDMETHODCALLTYPE PageLock(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE PageUnlock(DWORD) override { return DD_OK; }
};

class Surface final : public IDirectDrawSurface7 {
   public:
    LONG refs = 1;
    Surface* root = this;
    Surface* next = nullptr;  // next mip level (the root's chain owns them)
    UINT level = 0;
    DirectDraw* dd = nullptr;
    Kind kind = Kind::Sys;
    DDSURFACEDESC2 desc{};

    BYTE* mem = nullptr;  // system memory (Kind::Sys)
    bool own_mem = false;
    LONG pitch = 0;

    GpuTexture gpu;  // root: texture / render target / depth; Sys: upload copy
    UINT cpu_version = 1;
    UINT gpu_version = 0;

    Surface* zbuffer = nullptr;
    IDirectDrawClipper* clipper = nullptr;
    SurfaceV1* v1 = nullptr;
    DDCOLORKEY keys[4] = {};
    DWORD key_set = 0;

    // Lock / GetDC of surfaces without CPU memory.
    std::vector<BYTE> shadow;
    DWORD lock_flags = 0;
    bool locked = false;
    HDC dc = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ dib_old = nullptr;
    BYTE* dib_bits = nullptr;
    LONG dib_pitch = 0;

    Surface() {
        if (!g_surface_vtable) {
            g_surface_vtable = *reinterpret_cast<void**>(this);
        }
    }
    ~Surface();

    UINT Width() const { return desc.dwWidth; }
    UINT Height() const { return desc.dwHeight; }
    int Bpp() const { return BitsPerPixel(desc.ddpfPixelFormat); }
    RECT Full() const { return {0, 0, static_cast<LONG>(Width()), static_cast<LONG>(Height())}; }

    // The Direct3D 11 resource to draw from or into (nullptr when none).
    GpuTexture* Gpu() {
        switch (kind) {
            case Kind::RenderTarget:
            case Kind::Depth:
            case Kind::VidTexture:
                return root->gpu.tex ? &root->gpu : nullptr;
            case Kind::Sys:
                return SyncUpload() ? &gpu : nullptr;
            default:
                return nullptr;
        }
    }

    // System memory: refresh the GPU copy after the CPU wrote.
    bool SyncUpload() {
        if (kind != Kind::Sys || !mem) {
            return false;
        }
        if (!gpu.tex && !CreateGpuTexture(GpuKind::Upload, Width(), Height(), 1, &gpu)) {
            return false;
        }
        if (gpu_version != cpu_version) {
            std::vector<BYTE> bgra(static_cast<size_t>(Width()) * Height() * 4);
            ToBgra(desc.ddpfPixelFormat, mem, pitch, Width(), Height(), bgra.data(), Width() * 4);
            UploadBgra(&gpu, 0, nullptr, bgra.data(), Width() * 4);
            gpu_version = cpu_version;
        }
        return true;
    }

    SurfaceV1* V1() {
        if (!v1) {
            v1 = new SurfaceV1(this);
            if (!g_surface_v1_vtable) {
                g_surface_v1_vtable = *reinterpret_cast<void**>(v1);
            }
        }
        return v1;
    }

    // Reads the surface's pixels in its own format (for Lock / GetDC of
    // Direct3D 11 resources).
    bool ReadPixels(BYTE* dst, LONG dst_pitch) {
        GpuTexture* g = Gpu();
        if (!g || kind == Kind::VidTexture) {
            return false;
        }
        if (g->scale > 1) {
            // The shell's high-resolution target: box-filter down to the
            // logical 800x600 picture GameOS expects.
            const UINT sw = g->width, sh = g->height, sc = g->scale;
            const UINT dw = sw / sc, dh = sh / sc;
            std::vector<BYTE> hi(static_cast<size_t>(sw) * sh * 4);
            if (!ReadBgra(g, hi.data(), sw * 4)) {
                return false;
            }
            std::vector<BYTE> lo(static_cast<size_t>(dw) * dh * 4);
            const UINT n = sc * sc;
            for (UINT y = 0; y < dh; ++y) {
                for (UINT x = 0; x < dw; ++x) {
                    unsigned sum[4] = {};
                    for (UINT yy = y * sc; yy < (y + 1) * sc; ++yy) {
                        for (UINT xx = x * sc; xx < (x + 1) * sc; ++xx) {
                            const BYTE* p = &hi[(static_cast<size_t>(yy) * sw + xx) * 4];
                            for (int c = 0; c < 4; ++c) sum[c] += p[c];
                        }
                    }
                    BYTE* q = &lo[(static_cast<size_t>(y) * dw + x) * 4];
                    for (int c = 0; c < 4; ++c) q[c] = static_cast<BYTE>((sum[c] + n / 2) / n);
                }
            }
            FromBgra(desc.ddpfPixelFormat, lo.data(), static_cast<LONG>(dw) * 4, dw, dh, dst,
                     dst_pitch);
            return true;
        }
        std::vector<BYTE> bgra(static_cast<size_t>(g->width) * g->height * 4);
        if (!ReadBgra(g, bgra.data(), g->width * 4)) {
            return false;
        }
        FromBgra(desc.ddpfPixelFormat, bgra.data(), g->width * 4, Width(), Height(), dst,
                 dst_pitch);
        return true;
    }

    void WritePixels(const BYTE* src, LONG src_pitch, const RECT* rect) {
        RECT r = rect ? *rect : Full();
        const int w = r.right - r.left;
        const int h = r.bottom - r.top;
        if (w <= 0 || h <= 0) {
            return;
        }
        std::vector<BYTE> bgra(static_cast<size_t>(w) * h * 4);
        const BYTE* origin = src + static_cast<size_t>(src_pitch) * r.top + r.left * (Bpp() / 8);
        ToBgra(desc.ddpfPixelFormat, origin, src_pitch, w, h, bgra.data(), w * 4);
        if (kind == Kind::VidTexture || kind == Kind::RenderTarget) {
            const UINT sc = kind == Kind::RenderTarget ? root->gpu.scale : 1;
            if (sc > 1) {
                const UINT pw = static_cast<UINT>(w) * sc, ph = static_cast<UINT>(h) * sc;
                std::vector<BYTE> up(static_cast<size_t>(pw) * ph * 4);
                for (UINT y = 0; y < ph; ++y) {
                    const UINT sy = y / sc;
                    for (UINT x = 0; x < pw; ++x) {
                        const UINT sx = x / sc;
                        memcpy(&up[(static_cast<size_t>(y) * pw + x) * 4],
                               &bgra[(static_cast<size_t>(sy) * w + sx) * 4], 4);
                    }
                }
                const RECT pr = {r.left * static_cast<LONG>(sc), r.top * static_cast<LONG>(sc),
                                 r.right * static_cast<LONG>(sc), r.bottom * static_cast<LONG>(sc)};
                UploadBgra(&root->gpu, level, &pr, up.data(), pw * 4);
            } else {
                UploadBgra(&root->gpu, level, &r, bgra.data(), w * 4);
            }
            mw4hdtex::OnChanged(&root->gpu, level);
        }
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) {
            return E_POINTER;
        }
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, IID_IDirectDrawSurface7)) {
            AddRef();
            *out = static_cast<IDirectDrawSurface7*>(this);
            return S_OK;
        }
        if (IsEqualGUID(iid, IID_IDirectDrawSurface) || IsEqualGUID(iid, IID_IDirectDrawSurface2)) {
            AddRef();
            *out = V1();
            return S_OK;
        }
        LogIid("Surface::QueryInterface", iid);
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&root->refs); }
    ULONG STDMETHODCALLTYPE Release() override;

    // IDirectDrawSurface7
    HRESULT STDMETHODCALLTYPE AddAttachedSurface(LPDIRECTDRAWSURFACE7 s) override {
        Guard g;
        Surface* z = AsSurface(s);
        if (!z || z->kind != Kind::Depth) {
            Log("d3d11: AddAttachedSurface of a %s surface to a %s surface\n",
                z ? KindName(z->kind) : "foreign", KindName(kind));
            return DDERR_CANNOTATTACHSURFACE;
        }
        if (zbuffer == z) {
            return DDERR_SURFACEALREADYATTACHED;
        }
        z->AddRef();
        if (zbuffer) {
            zbuffer->Release();
        }
        zbuffer = z;
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE AddOverlayDirtyRect(LPRECT) override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE Blt(LPRECT dr, LPDIRECTDRAWSURFACE7 src, LPRECT sr, DWORD flags,
                                  LPDDBLTFX fx) override;
    HRESULT STDMETHODCALLTYPE BltBatch(LPDDBLTBATCH, DWORD, DWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE BltFast(DWORD x, DWORD y, LPDIRECTDRAWSURFACE7 src, LPRECT sr,
                                      DWORD) override {
        Surface* s = AsSurface(src);
        if (!s) {
            return DDERR_INVALIDPARAMS;
        }
        RECT from = sr ? *sr : s->Full();
        RECT to = {static_cast<LONG>(x), static_cast<LONG>(y),
                   static_cast<LONG>(x) + from.right - from.left,
                   static_cast<LONG>(y) + from.bottom - from.top};
        return Blt(&to, src, &from, DDBLT_WAIT, nullptr);
    }
    HRESULT STDMETHODCALLTYPE DeleteAttachedSurface(DWORD, LPDIRECTDRAWSURFACE7 s) override {
        Guard g;
        Surface* z = AsSurface(s);
        if (!zbuffer || (z && z != zbuffer)) {
            return DDERR_SURFACENOTATTACHED;
        }
        zbuffer->Release();
        zbuffer = nullptr;
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumAttachedSurfaces(LPVOID, LPDDENUMSURFACESCALLBACK7) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE EnumOverlayZOrders(DWORD, LPVOID, LPDDENUMSURFACESCALLBACK7) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE Flip(LPDIRECTDRAWSURFACE7, DWORD) override {
        STUB_RETURN(DDERR_NOTFLIPPABLE);
    }
    HRESULT STDMETHODCALLTYPE GetAttachedSurface(LPDDSCAPS2 caps, LPDIRECTDRAWSURFACE7* out) override {
        if (!caps || !out) {
            return DDERR_INVALIDPARAMS;
        }
        *out = nullptr;
        Surface* found = nullptr;
        if (caps->dwCaps & DDSCAPS_ZBUFFER) {
            found = zbuffer;
        } else if ((caps->dwCaps & (DDSCAPS_MIPMAP | DDSCAPS_TEXTURE)) && next) {
            found = next;
        }
        if (!found) {
            return DDERR_NOTFOUND;
        }
        found->AddRef();
        *out = found;
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE GetBltStatus(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetCaps(LPDDSCAPS2 caps) override {
        if (!caps) {
            return DDERR_INVALIDPARAMS;
        }
        *caps = desc.ddsCaps;
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE GetClipper(LPDIRECTDRAWCLIPPER* out) override {
        if (!out) {
            return DDERR_INVALIDPARAMS;
        }
        *out = clipper;
        if (!clipper) {
            return DDERR_NOCLIPPERATTACHED;
        }
        clipper->AddRef();
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE GetColorKey(DWORD flags, LPDDCOLORKEY key) override {
        for (int i = 0; i < 4; ++i) {
            if ((flags & (DDCKEY_DESTBLT << i)) && (key_set & (1u << i))) {
                *key = keys[i];
                return DD_OK;
            }
        }
        return DDERR_NOCOLORKEY;
    }
    HRESULT STDMETHODCALLTYPE GetDC(HDC* out) override;
    HRESULT STDMETHODCALLTYPE GetFlipStatus(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetOverlayPosition(LPLONG, LPLONG) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE GetPalette(LPDIRECTDRAWPALETTE* out) override {
        if (out) {
            *out = nullptr;
        }
        return DDERR_NOPALETTEATTACHED;
    }
    HRESULT STDMETHODCALLTYPE GetPixelFormat(LPDDPIXELFORMAT format) override {
        if (!format) {
            return DDERR_INVALIDPARAMS;
        }
        *format = desc.ddpfPixelFormat;
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSurfaceDesc(LPDDSURFACEDESC2 out) override {
        if (!out || out->dwSize != sizeof(DDSURFACEDESC2)) {
            return DDERR_INVALIDPARAMS;
        }
        *out = desc;
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE Initialize(LPDIRECTDRAW, LPDDSURFACEDESC2) override {
        return DDERR_ALREADYINITIALIZED;
    }
    HRESULT STDMETHODCALLTYPE IsLost() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE Lock(LPRECT rect, LPDDSURFACEDESC2 out, DWORD flags, HANDLE) override;
    HRESULT STDMETHODCALLTYPE ReleaseDC(HDC dc) override;
    HRESULT STDMETHODCALLTYPE Restore() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE SetClipper(LPDIRECTDRAWCLIPPER c) override {
        Guard g;
        if (c) {
            c->AddRef();
        }
        if (clipper) {
            clipper->Release();
        }
        clipper = c;
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE SetColorKey(DWORD flags, LPDDCOLORKEY key) override {
        for (int i = 0; i < 4; ++i) {
            if (flags & (DDCKEY_DESTBLT << i)) {
                if (key) {
                    keys[i] = *key;
                    key_set |= 1u << i;
                } else {
                    key_set &= ~(1u << i);
                }
            }
        }
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOverlayPosition(LONG, LONG) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE SetPalette(LPDIRECTDRAWPALETTE) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE Unlock(LPRECT) override;
    HRESULT STDMETHODCALLTYPE UpdateOverlay(LPRECT, LPDIRECTDRAWSURFACE7, LPRECT, DWORD,
                                            LPDDOVERLAYFX) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE UpdateOverlayDisplay(DWORD) override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE UpdateOverlayZOrder(DWORD, LPDIRECTDRAWSURFACE7) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE GetDDInterface(LPVOID* out) override;
    HRESULT STDMETHODCALLTYPE PageLock(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE PageUnlock(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE SetSurfaceDesc(LPDDSURFACEDESC2, DWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, LPVOID, DWORD, DWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, LPVOID, LPDWORD) override {
        STUB_RETURN(DDERR_NOTFOUND);
    }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { STUB_RETURN(DDERR_NOTFOUND); }
    HRESULT STDMETHODCALLTYPE GetUniquenessValue(LPDWORD value) override {
        if (value) {
            *value = root->cpu_version;
        }
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE ChangeUniquenessValue() override {
        ++root->cpu_version;
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPriority(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetPriority(LPDWORD value) override {
        if (value) {
            *value = 0;
        }
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE SetLOD(DWORD) override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetLOD(LPDWORD value) override {
        if (value) {
            *value = 0;
        }
        return DD_OK;
    }
};

Surface* AsSurface(void* p) {
    if (!p) {
        return nullptr;
    }
    void* vt = *static_cast<void**>(p);
    if (vt == g_surface_vtable) {
        return static_cast<Surface*>(static_cast<IDirectDrawSurface7*>(p));
    }
    if (vt == g_surface_v1_vtable) {
        return static_cast<SurfaceV1*>(static_cast<IDirectDrawSurface2*>(p))->owner_;
    }
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("d3d11: a surface that is not the backend's was passed in (%p)\n", p);
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// DirectDraw
// ---------------------------------------------------------------------------

class DirectDrawV1 final : public IDirectDraw {
   public:
    explicit DirectDrawV1(DirectDraw* owner) : owner_(owner) {}
    DirectDraw* owner_;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE Compact() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE CreateClipper(DWORD flags, LPDIRECTDRAWCLIPPER* out,
                                            IUnknown* outer) override;
    HRESULT STDMETHODCALLTYPE CreatePalette(DWORD, LPPALETTEENTRY, LPDIRECTDRAWPALETTE*,
                                            IUnknown*) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE CreateSurface(LPDDSURFACEDESC desc, LPDIRECTDRAWSURFACE* out,
                                            IUnknown* outer) override;
    HRESULT STDMETHODCALLTYPE DuplicateSurface(LPDIRECTDRAWSURFACE, LPDIRECTDRAWSURFACE*) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE EnumDisplayModes(DWORD flags, LPDDSURFACEDESC desc, LPVOID ctx,
                                               LPDDENUMMODESCALLBACK cb) override;
    HRESULT STDMETHODCALLTYPE EnumSurfaces(DWORD, LPDDSURFACEDESC, LPVOID,
                                           LPDDENUMSURFACESCALLBACK) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE FlipToGDISurface() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetCaps(LPDDCAPS hal, LPDDCAPS hel) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(LPDDSURFACEDESC desc) override;
    HRESULT STDMETHODCALLTYPE GetFourCCCodes(LPDWORD count, LPDWORD codes) override;
    HRESULT STDMETHODCALLTYPE GetGDISurface(LPDIRECTDRAWSURFACE* out) override;
    HRESULT STDMETHODCALLTYPE GetMonitorFrequency(LPDWORD freq) override;
    HRESULT STDMETHODCALLTYPE GetScanLine(LPDWORD line) override;
    HRESULT STDMETHODCALLTYPE GetVerticalBlankStatus(LPBOOL status) override;
    HRESULT STDMETHODCALLTYPE Initialize(GUID*) override { return DDERR_ALREADYINITIALIZED; }
    HRESULT STDMETHODCALLTYPE RestoreDisplayMode() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE SetCooperativeLevel(HWND hwnd, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE SetDisplayMode(DWORD w, DWORD h, DWORD bpp) override;
    HRESULT STDMETHODCALLTYPE WaitForVerticalBlank(DWORD flags, HANDLE event) override;
};

class Direct3D final : public IDirect3D7 {
   public:
    explicit Direct3D(DirectDraw* owner) : owner_(owner) {}
    DirectDraw* owner_;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE EnumDevices(LPD3DENUMDEVICESCALLBACK7 cb, LPVOID ctx) override;
    HRESULT STDMETHODCALLTYPE CreateDevice(REFCLSID clsid, LPDIRECTDRAWSURFACE7 target,
                                           LPDIRECT3DDEVICE7* out) override;
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(LPD3DVERTEXBUFFERDESC desc,
                                                 LPDIRECT3DVERTEXBUFFER7* out, DWORD) override;
    HRESULT STDMETHODCALLTYPE EnumZBufferFormats(REFCLSID clsid, LPD3DENUMPIXELFORMATSCALLBACK cb,
                                                 LPVOID ctx) override;
    HRESULT STDMETHODCALLTYPE EvictManagedTextures() override { return D3D_OK; }
};

class DirectDraw final : public IDirectDraw7 {
   public:
    LONG refs = 1;
    IDirectDraw7* real = nullptr;  // answers queries only
    IDirectDraw* real1 = nullptr;
    IDirect3D7* real3d = nullptr;
    DirectDrawV1 v1{this};
    Direct3D d3d{this};
    HWND coop_hwnd = nullptr;
    DWORD coop_flags = 0;
    Surface* primary = nullptr;  // not owned

    ~DirectDraw() {
        if (real3d) real3d->Release();
        if (real1) real1->Release();
        if (real) real->Release();
    }

    bool Init(GUID* guid) {
        using Create_t = HRESULT(WINAPI*)(GUID*, void**, REFIID, IUnknown*);
        auto create = reinterpret_cast<Create_t>(mw4ddraw::RealExport("DirectDrawCreateEx"));
        if (!create || FAILED(create(guid, reinterpret_cast<void**>(&real), IID_IDirectDraw7,
                                     nullptr))) {
            Log("d3d11: the system DirectDraw could not be created for queries\n");
            return false;
        }
        real->SetCooperativeLevel(nullptr, DDSCL_NORMAL);
        real->QueryInterface(IID_IDirectDraw, reinterpret_cast<void**>(&real1));
        real->QueryInterface(IID_IDirect3D7, reinterpret_cast<void**>(&real3d));
        if (real3d && g_devices.empty()) {
            real3d->EnumDevices(CollectDevice, nullptr);
            Log("d3d11: %u Direct3D 7 devices listed by the system\n",
                static_cast<unsigned>(g_devices.size()));
        }
        return true;
    }

    HRESULT CreateSurfaceImpl(const DDSURFACEDESC2& in, Surface** out);

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) {
            return E_POINTER;
        }
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, IID_IDirectDraw7)) {
            AddRef();
            *out = static_cast<IDirectDraw7*>(this);
            return S_OK;
        }
        if (IsEqualGUID(iid, IID_IDirectDraw)) {
            AddRef();
            *out = &v1;
            return S_OK;
        }
        if (IsEqualGUID(iid, IID_IDirect3D7)) {
            AddRef();
            *out = &d3d;
            return S_OK;
        }
        LogIid("DirectDraw::QueryInterface", iid);
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&refs);
        if (n == 0) {
            Log("d3d11: DirectDraw %p released\n", this);
            delete this;
        }
        return n;
    }

    // IDirectDraw7
    HRESULT STDMETHODCALLTYPE Compact() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE CreateClipper(DWORD, LPDIRECTDRAWCLIPPER* out, IUnknown*) override {
        if (!out) {
            return DDERR_INVALIDPARAMS;
        }
        *out = new Clipper();
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE CreatePalette(DWORD, LPPALETTEENTRY, LPDIRECTDRAWPALETTE*,
                                            IUnknown*) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE CreateSurface(LPDDSURFACEDESC2 desc, LPDIRECTDRAWSURFACE7* out,
                                            IUnknown*) override {
        if (!desc || !out) {
            return DDERR_INVALIDPARAMS;
        }
        Surface* s = nullptr;
        HRESULT hr = CreateSurfaceImpl(*desc, &s);
        *out = s;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE DuplicateSurface(LPDIRECTDRAWSURFACE7, LPDIRECTDRAWSURFACE7*) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE EnumDisplayModes(DWORD flags, LPDDSURFACEDESC2 desc, LPVOID ctx,
                                               LPDDENUMMODESCALLBACK2 cb) override {
        return real ? real->EnumDisplayModes(flags, desc, ctx, cb) : DDERR_GENERIC;
    }
    HRESULT STDMETHODCALLTYPE EnumSurfaces(DWORD, LPDDSURFACEDESC2, LPVOID,
                                           LPDDENUMSURFACESCALLBACK7) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE FlipToGDISurface() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetCaps(LPDDCAPS hal, LPDDCAPS hel) override {
        return real ? real->GetCaps(hal, hel) : DDERR_GENERIC;
    }
    HRESULT STDMETHODCALLTYPE GetDisplayMode(LPDDSURFACEDESC2 desc) override {
        return real ? real->GetDisplayMode(desc) : DDERR_GENERIC;
    }
    HRESULT STDMETHODCALLTYPE GetFourCCCodes(LPDWORD count, LPDWORD codes) override {
        return real ? real->GetFourCCCodes(count, codes) : DDERR_GENERIC;
    }
    HRESULT STDMETHODCALLTYPE GetGDISurface(LPDIRECTDRAWSURFACE7* out) override {
        if (!out) {
            return DDERR_INVALIDPARAMS;
        }
        *out = primary;
        if (!primary) {
            return DDERR_NOTFOUND;
        }
        primary->AddRef();
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMonitorFrequency(LPDWORD freq) override {
        return real ? real->GetMonitorFrequency(freq) : DDERR_GENERIC;
    }
    HRESULT STDMETHODCALLTYPE GetScanLine(LPDWORD line) override {
        return real ? real->GetScanLine(line) : DDERR_GENERIC;
    }
    HRESULT STDMETHODCALLTYPE GetVerticalBlankStatus(LPBOOL status) override {
        return real ? real->GetVerticalBlankStatus(status) : DDERR_GENERIC;
    }
    HRESULT STDMETHODCALLTYPE Initialize(GUID*) override { return DDERR_ALREADYINITIALIZED; }
    HRESULT STDMETHODCALLTYPE RestoreDisplayMode() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE SetCooperativeLevel(HWND hwnd, DWORD flags) override {
        coop_hwnd = hwnd;
        coop_flags = flags;
        Log("d3d11: SetCooperativeLevel(%p, 0x%lX)\n", hwnd, flags);
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE SetDisplayMode(DWORD w, DWORD h, DWORD bpp, DWORD, DWORD) override {
        // The patch always runs the game windowed; no mode change.
        Log("d3d11: SetDisplayMode(%lu, %lu, %lu) ignored\n", w, h, bpp);
        return DD_OK;
    }
    HRESULT STDMETHODCALLTYPE WaitForVerticalBlank(DWORD flags, HANDLE event) override {
        return real ? real->WaitForVerticalBlank(flags, event) : DD_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAvailableVidMem(LPDDSCAPS2 caps, LPDWORD total,
                                                 LPDWORD free_mem) override {
        return real ? real->GetAvailableVidMem(caps, total, free_mem) : DDERR_GENERIC;
    }
    HRESULT STDMETHODCALLTYPE GetSurfaceFromDC(HDC, LPDIRECTDRAWSURFACE7*) override {
        STUB_RETURN(DDERR_NOTFOUND);
    }
    HRESULT STDMETHODCALLTYPE RestoreAllSurfaces() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return DD_OK; }
    HRESULT STDMETHODCALLTYPE GetDeviceIdentifier(LPDDDEVICEIDENTIFIER2 id, DWORD flags) override {
        return real ? real->GetDeviceIdentifier(id, flags) : DDERR_GENERIC;
    }
    HRESULT STDMETHODCALLTYPE StartModeTest(LPSIZE, DWORD, DWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE EvaluateMode(DWORD, DWORD*) override { STUB_RETURN(DDERR_UNSUPPORTED); }
};

// ---------------------------------------------------------------------------
// Surface creation
// ---------------------------------------------------------------------------

DDPIXELFORMAT Xrgb32() {
    DDPIXELFORMAT f{};
    f.dwSize = sizeof(f);
    f.dwFlags = DDPF_RGB;
    f.dwRGBBitCount = 32;
    f.dwRBitMask = 0xFF0000;
    f.dwGBitMask = 0xFF00;
    f.dwBBitMask = 0xFF;
    return f;
}

UINT ShellScale(HWND hwnd, UINT fallback) {
    RECT client{};
    if (!hwnd || IsIconic(hwnd) || !GetClientRect(hwnd, &client) ||
        client.right <= 0 || client.bottom <= 0) {
        return fallback;
    }
    const RECT view = mw4ddraw::FitAspect(client.right, client.bottom, 800, 600);
    const LONG width = view.right - view.left;
    return width > 1600 ? 3 : width > 800 ? 2 : 1;
}

// Alt+Enter and Maximize resize the window without recreating GameOS'
// logical surfaces. Replace their backing stores together between frames.
void ResizeShell(Surface* target, HWND hwnd) {
    if (!mw4ddraw::NativeRes() || target->kind != Kind::RenderTarget ||
        target->Width() != 800 || target->Height() != 600 || mw4ddraw::ShellMode() != 1) {
        return;
    }
    GpuTexture& old = target->gpu;
    Surface* z = target->zbuffer;
    const UINT scale = ShellScale(hwnd, old.scale);
    if (scale == old.scale && (!z || z->gpu.scale == scale)) {
        return;
    }
    if (target->locked || target->dc || (z && (z->Width() != 800 || z->Height() != 600))) {
        return;
    }
    const UINT w = 800 * scale, h = 600 * scale;
    GpuTexture color, depth;
    if (!CreateGpuTexture(GpuKind::RenderTarget, w, h, 1, &color)) {
        return;
    }
    if (z && !CreateGpuTexture(GpuKind::Depth, w, h, 1, &depth)) {
        ReleaseGpuTexture(&color);
        return;
    }
    color.scale = depth.scale = scale;
    // Preserve panels that the next frame may only partially repaint.
    BltQuad(&color, target->Full(), &old, target->Full(), true);
    ReleaseGpuTexture(&old);
    old = color;
    if (z) {
        ReleaseGpuTexture(&z->gpu);
        z->gpu = depth;
    }
    Log("d3d11: shell resized %ux%u at %ux (depth %s)\n", w, h, scale, z ? "attached" : "none");
}

HRESULT DirectDraw::CreateSurfaceImpl(const DDSURFACEDESC2& in, Surface** out) {
    Guard g;
    *out = nullptr;
    if (!RenderInit()) {
        return DDERR_GENERIC;
    }
    DWORD caps = (in.dwFlags & DDSD_CAPS) ? in.ddsCaps.dwCaps : DDSCAPS_OFFSCREENPLAIN;
    DWORD caps2 = (in.dwFlags & DDSD_CAPS) ? in.ddsCaps.dwCaps2 : 0;
    Kind kind;
    if (caps & DDSCAPS_PRIMARYSURFACE) {
        kind = Kind::Primary;
    } else if (caps & DDSCAPS_SYSTEMMEMORY) {
        kind = Kind::Sys;
    } else if (caps & DDSCAPS_ZBUFFER) {
        kind = Kind::Depth;
    } else if (caps & DDSCAPS_3DDEVICE) {
        kind = Kind::RenderTarget;
    } else if (caps & DDSCAPS_TEXTURE) {
        kind = Kind::VidTexture;
    } else {
        kind = Kind::RenderTarget;  // video-memory offscreen plain
    }

    DDSURFACEDESC2 d{};
    d.dwSize = sizeof(d);
    d.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT | DDSD_PITCH;
    if (kind == Kind::Primary) {
        DDSURFACEDESC2 mode{};
        mode.dwSize = sizeof(mode);
        if (real && SUCCEEDED(real->GetDisplayMode(&mode))) {
            d.dwWidth = mode.dwWidth;
            d.dwHeight = mode.dwHeight;
            d.ddpfPixelFormat = mode.ddpfPixelFormat;
        } else {
            d.dwWidth = GetSystemMetrics(SM_CXSCREEN);
            d.dwHeight = GetSystemMetrics(SM_CYSCREEN);
            d.ddpfPixelFormat = Xrgb32();
        }
    } else {
        if (!(in.dwFlags & DDSD_WIDTH) || !(in.dwFlags & DDSD_HEIGHT) || !in.dwWidth ||
            !in.dwHeight) {
            Log("d3d11: CreateSurface without a size (caps 0x%lX)\n", caps);
            return DDERR_INVALIDPARAMS;
        }
        d.dwWidth = in.dwWidth;
        d.dwHeight = in.dwHeight;
        if (in.dwFlags & DDSD_PIXELFORMAT) {
            d.ddpfPixelFormat = in.ddpfPixelFormat;
        } else if (kind == Kind::Depth) {
            d.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
            d.ddpfPixelFormat.dwFlags = DDPF_ZBUFFER;
            d.ddpfPixelFormat.dwZBufferBitDepth =
                (in.dwFlags & DDSD_ZBUFFERBITDEPTH) ? in.dwMipMapCount : 16;
            d.ddpfPixelFormat.dwZBitMask = 0xFFFF;
        } else {
            d.ddpfPixelFormat = Xrgb32();
        }
    }
    const int bpp = BitsPerPixel(d.ddpfPixelFormat);

    UINT levels = 1;
    if ((caps & DDSCAPS_MIPMAP) && kind != Kind::Primary && kind != Kind::Depth) {
        if (in.dwFlags & DDSD_MIPMAPCOUNT) {
            levels = in.dwMipMapCount ? in.dwMipMapCount : 1;
        } else {
            UINT size = d.dwWidth > d.dwHeight ? d.dwWidth : d.dwHeight;
            levels = 1;
            while (size > 1) {
                size >>= 1;
                ++levels;
            }
        }
        d.dwFlags |= DDSD_MIPMAPCOUNT;
    }

    DWORD mem_caps;
    if (kind == Kind::Sys) {
        mem_caps = DDSCAPS_SYSTEMMEMORY;
    } else {
        mem_caps = DDSCAPS_VIDEOMEMORY |
                   ((caps & DDSCAPS_NONLOCALVIDMEM) ? DDSCAPS_NONLOCALVIDMEM : DDSCAPS_LOCALVIDMEM);
    }
    caps = (caps & ~(DDSCAPS_SYSTEMMEMORY | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM |
                     DDSCAPS_NONLOCALVIDMEM)) |
           mem_caps;
    if (kind == Kind::Primary) {
        caps |= DDSCAPS_VISIBLE;
    }

    Surface* top = nullptr;
    Surface* prev = nullptr;
    UINT w = d.dwWidth;
    UINT h = d.dwHeight;
    for (UINT level = 0; level < levels; ++level) {
        Surface* s = new Surface();
        s->dd = this;
        s->kind = kind;
        s->level = level;
        s->desc = d;
        s->desc.dwWidth = w;
        s->desc.dwHeight = h;
        s->desc.ddsCaps.dwCaps = caps;
        s->desc.ddsCaps.dwCaps2 = caps2 | (level > 0 ? DDSCAPS2_MIPMAPSUBLEVEL : 0);
        if (levels > 1) {
            s->desc.dwMipMapCount = levels - level;
        }
        LONG pitch = static_cast<LONG>(((w * ((bpp + 7) / 8)) + 7) & ~7u);
        if (kind == Kind::Sys) {
            if (level == 0 && (in.dwFlags & DDSD_LPSURFACE) && in.lpSurface) {
                s->mem = static_cast<BYTE*>(in.lpSurface);
                if (in.dwFlags & DDSD_PITCH) {
                    pitch = in.lPitch;
                }
                s->desc.lpSurface = in.lpSurface;
                s->desc.dwFlags |= DDSD_LPSURFACE;
            } else {
                s->mem = static_cast<BYTE*>(calloc(static_cast<size_t>(pitch) * h, 1));
                s->own_mem = true;
                if (!s->mem) {
                    delete s;
                    if (top) {
                        top->Release();
                    }
                    return DDERR_OUTOFMEMORY;
                }
            }
        } else if (kind == Kind::RenderTarget || kind == Kind::Depth || kind == Kind::VidTexture) {
            if (level == 0) {
                const GpuKind gk = kind == Kind::Depth           ? GpuKind::Depth
                                   : kind == Kind::RenderTarget ? GpuKind::RenderTarget
                                                                : GpuKind::Texture;
                // [frontend] native_res (issue #172): the 800x600 shell
                // target and its depth buffer get N times the pixels; GameOS
                // still sees (and addresses) 800x600.
                UINT scale = 1;
                if (mw4ddraw::NativeRes() && mw4ddraw::ShellMode() == 1 && w == 800 && h == 600 &&
                    (kind == Kind::RenderTarget || kind == Kind::Depth)) {
                    scale = ShellScale(coop_hwnd, 1);
                }
                if (!CreateGpuTexture(gk, w * scale, h * scale, levels, &s->gpu)) {
                    delete s;
                    return DDERR_OUTOFVIDEOMEMORY;
                }
                s->gpu.scale = scale;
                if (scale > 1) {
                    Log("d3d11: shell %s %ux%u at %ux (logical %ux%u)\n",
                        kind == Kind::Depth ? "depth" : "target", w * scale, h * scale, scale, w, h);
                }
            }
        }
        s->pitch = pitch;
        s->desc.lPitch = pitch;
        AddRef();  // each surface keeps its DirectDraw object
        if (!top) {
            top = s;
        } else {
            s->root = top;
            s->refs = 0;
            prev->next = s;
        }
        prev = s;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    if (kind == Kind::Primary) {
        primary = top;
    }
    static int logged = 0;
    if (logged < 400) {
        ++logged;
        Log("d3d11: CreateSurface %s %lux%lu %dbpp levels %u caps 0x%lX -> %p\n", KindName(kind),
            d.dwWidth, d.dwHeight, bpp, levels, caps, top);
    }
    *out = top;
    return DD_OK;
}

Surface::~Surface() {
    if (dc) {
        SelectObject(dc, dib_old);
        DeleteDC(dc);
        DeleteObject(dib);
    }
    ReleaseGpuTexture(&gpu);
    if (own_mem) {
        free(mem);
    }
    delete v1;
}

ULONG Surface::Release() {
    Surface* r = root;
    const LONG n = InterlockedDecrement(&r->refs);
    if (n == 0) {
        Guard g;
        DirectDraw* owner = r->dd;
        if (owner && owner->primary == r) {
            owner->primary = nullptr;
        }
        if (r->zbuffer) {
            r->zbuffer->Release();
        }
        if (r->clipper) {
            r->clipper->Release();
        }
        Surface* s = r;
        while (s) {
            Surface* following = s->next;
            DirectDraw* dd_ref = s->dd;
            delete s;
            if (dd_ref) {
                dd_ref->Release();
            }
            s = following;
        }
    }
    return n;
}

HRESULT Surface::GetDDInterface(LPVOID* out) {
    if (!out) {
        return DDERR_INVALIDPARAMS;
    }
    dd->AddRef();
    *out = static_cast<IDirectDraw7*>(dd);
    return DD_OK;
}

// ---------------------------------------------------------------------------
// Lock / GetDC
// ---------------------------------------------------------------------------

HRESULT Surface::Lock(LPRECT rect, LPDDSURFACEDESC2 out, DWORD flags, HANDLE) {
    Guard g;
    if (!out) {
        return DDERR_INVALIDPARAMS;
    }
    if (locked) {
        return DDERR_SURFACEBUSY;
    }
    BYTE* base = nullptr;
    LONG row = pitch;
    switch (kind) {
        case Kind::Sys:
            base = mem;
            break;
        case Kind::RenderTarget:
        case Kind::VidTexture: {
            shadow.assign(static_cast<size_t>(pitch) * Height(), 0);
            if (kind == Kind::VidTexture) {
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    Log("d3d11: Lock of a video-memory texture (contents not kept)\n");
                }
            } else if (!(flags & DDLOCK_WRITEONLY) && !ReadPixels(shadow.data(), pitch)) {
                Log("d3d11: Lock: read-back failed\n");
            }
            base = shadow.data();
            break;
        }
        default:
            LogOnceName(kind == Kind::Primary ? "Lock of the primary surface"
                                              : "Lock of a depth buffer");
            return DDERR_UNSUPPORTED;
    }
    locked = true;
    lock_flags = flags;
    const DWORD size = out->dwSize;
    if (size == sizeof(DDSURFACEDESC2)) {
        *out = desc;
    } else if (size == sizeof(DDSURFACEDESC)) {
        // Filled by SurfaceV1::Lock.
    } else {
        locked = false;
        return DDERR_INVALIDPARAMS;
    }
    if (rect) {
        base += static_cast<size_t>(row) * rect->top + rect->left * (Bpp() / 8);
    }
    out->lpSurface = base;
    out->lPitch = row;
    out->dwFlags |= DDSD_LPSURFACE | DDSD_PITCH;
    return DD_OK;
}

HRESULT Surface::Unlock(LPRECT) {
    Guard g;
    if (!locked) {
        return DDERR_NOTLOCKED;
    }
    locked = false;
    if (kind == Kind::Sys) {
        ++cpu_version;
    } else if (!(lock_flags & DDLOCK_READONLY) && !shadow.empty()) {
        WritePixels(shadow.data(), pitch, nullptr);
    }
    return DD_OK;
}

HRESULT Surface::GetDC(HDC* out) {
    Guard g;
    if (!out) {
        return DDERR_INVALIDPARAMS;
    }
    if (dc) {
        return DDERR_DCALREADYCREATED;
    }
    const int bpp = Bpp();
    if ((kind != Kind::Sys && kind != Kind::RenderTarget) || (bpp != 16 && bpp != 24 && bpp != 32)) {
        LogOnceName(kind == Kind::Sys ? "GetDC of an 8-bit surface" : "GetDC of this surface kind");
        return DDERR_CANTCREATEDC;
    }
    struct {
        BITMAPINFOHEADER h;
        DWORD masks[3];
    } info{};
    info.h.biSize = sizeof(info.h);
    info.h.biWidth = static_cast<LONG>(Width());
    info.h.biHeight = -static_cast<LONG>(Height());
    info.h.biPlanes = 1;
    info.h.biBitCount = static_cast<WORD>(bpp);
    const DDPIXELFORMAT& f = desc.ddpfPixelFormat;
    if (bpp == 16 || (bpp == 32 && f.dwRBitMask != 0xFF0000)) {
        info.h.biCompression = BI_BITFIELDS;
        info.masks[0] = f.dwRBitMask;
        info.masks[1] = f.dwGBitMask;
        info.masks[2] = f.dwBBitMask;
    } else {
        info.h.biCompression = BI_RGB;
    }
    void* bits = nullptr;
    HDC mem_dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = CreateDIBSection(mem_dc, reinterpret_cast<BITMAPINFO*>(&info), DIB_RGB_COLORS,
                                      &bits, nullptr, 0);
    if (!bitmap) {
        DeleteDC(mem_dc);
        return DDERR_CANTCREATEDC;
    }
    dib_pitch = ((static_cast<LONG>(Width()) * bpp + 31) / 32) * 4;
    dib_bits = static_cast<BYTE*>(bits);
    if (kind == Kind::Sys) {
        const size_t row = static_cast<size_t>(Width()) * (bpp / 8);
        for (UINT y = 0; y < Height(); ++y) {
            memcpy(dib_bits + static_cast<size_t>(dib_pitch) * y,
                   mem + static_cast<size_t>(pitch) * y, row);
        }
    } else {
        ReadPixels(dib_bits, dib_pitch);
    }
    dib = bitmap;
    dib_old = SelectObject(mem_dc, bitmap);
    dc = mem_dc;
    *out = mem_dc;
    return DD_OK;
}

HRESULT Surface::ReleaseDC(HDC released) {
    Guard g;
    if (!dc || released != dc) {
        return DDERR_INVALIDPARAMS;
    }
    GdiFlush();
    const int bpp = Bpp();
    if (kind == Kind::Sys) {
        const size_t row = static_cast<size_t>(Width()) * (bpp / 8);
        for (UINT y = 0; y < Height(); ++y) {
            memcpy(mem + static_cast<size_t>(pitch) * y,
                   dib_bits + static_cast<size_t>(dib_pitch) * y, row);
        }
        ++cpu_version;
    } else {
        WritePixels(dib_bits, dib_pitch, nullptr);
    }
    SelectObject(dc, dib_old);
    DeleteDC(dc);
    DeleteObject(dib);
    dc = nullptr;
    dib = nullptr;
    dib_bits = nullptr;
    return DD_OK;
}

// ---------------------------------------------------------------------------
// Blt
// ---------------------------------------------------------------------------

// Nearest-neighbour copy of src_rect (BGRA) into a dst_w x dst_h BGRA image.
void StretchBgra(const BYTE* src, int src_pitch, const RECT& sr, BYTE* dst, int dst_w, int dst_h) {
    const int sw = sr.right - sr.left;
    const int sh = sr.bottom - sr.top;
    for (int y = 0; y < dst_h; ++y) {
        const int sy = sr.top + static_cast<int>((static_cast<long long>(y) * sh) / dst_h);
        const DWORD* s = reinterpret_cast<const DWORD*>(src + static_cast<size_t>(src_pitch) * sy);
        DWORD* d = reinterpret_cast<DWORD*>(dst + static_cast<size_t>(dst_w) * 4 * y);
        for (int x = 0; x < dst_w; ++x) {
            d[x] = s[sr.left + static_cast<int>((static_cast<long long>(x) * sw) / dst_w)];
        }
    }
}

// The source rectangle as BGRA pixels at the destination size.
bool SourceBgra(Surface* src, const RECT& sr, int dst_w, int dst_h, std::vector<BYTE>* out) {
    const int sw = sr.right - sr.left;
    const int sh = sr.bottom - sr.top;
    std::vector<BYTE> whole;
    const BYTE* pixels = nullptr;
    int pixels_pitch = 0;
    RECT from = sr;
    std::vector<BYTE> part;
    if (src->kind == Kind::Sys) {
        part.resize(static_cast<size_t>(sw) * sh * 4);
        const BYTE* origin = src->mem + static_cast<size_t>(src->pitch) * sr.top +
                             sr.left * (src->Bpp() / 8);
        ToBgra(src->desc.ddpfPixelFormat, origin, src->pitch, sw, sh, part.data(), sw * 4);
        pixels = part.data();
        pixels_pitch = sw * 4;
        from = {0, 0, sw, sh};
    } else {
        GpuTexture* g = src->Gpu();
        if (!g || src->kind == Kind::VidTexture) {
            return false;
        }
        if (g->scale > 1) {
            // A scaled shell target: read the logical 800x600 picture.
            const int bytes = src->Bpp() / 8;
            std::vector<BYTE> fmt(static_cast<size_t>(src->Width()) * src->Height() * bytes);
            if (!src->ReadPixels(fmt.data(), static_cast<LONG>(src->Width()) * bytes)) {
                return false;
            }
            whole.resize(static_cast<size_t>(src->Width()) * src->Height() * 4);
            ToBgra(src->desc.ddpfPixelFormat, fmt.data(), static_cast<LONG>(src->Width()) * bytes,
                   src->Width(), src->Height(), whole.data(), static_cast<LONG>(src->Width()) * 4);
            pixels = whole.data();
            pixels_pitch = static_cast<int>(src->Width()) * 4;
        } else {
            whole.resize(static_cast<size_t>(g->width) * g->height * 4);
            if (!ReadBgra(g, whole.data(), g->width * 4)) {
                return false;
            }
            pixels = whole.data();
            pixels_pitch = static_cast<int>(g->width) * 4;
        }
    }
    out->resize(static_cast<size_t>(dst_w) * dst_h * 4);
    if (from.right - from.left == dst_w && from.bottom - from.top == dst_h) {
        for (int y = 0; y < dst_h; ++y) {
            memcpy(out->data() + static_cast<size_t>(dst_w) * 4 * y,
                   pixels + static_cast<size_t>(pixels_pitch) * (from.top + y) + from.left * 4,
                   static_cast<size_t>(dst_w) * 4);
        }
    } else {
        StretchBgra(pixels, pixels_pitch, from, out->data(), dst_w, dst_h);
    }
    return true;
}

bool ValidRect(const RECT& r, UINT w, UINT h) {
    return r.left >= 0 && r.top >= 0 && r.right <= static_cast<LONG>(w) &&
           r.bottom <= static_cast<LONG>(h) && r.right > r.left && r.bottom > r.top;
}

HWND PresentWindow(Surface* primary) {
    HWND hwnd = nullptr;
    if (primary->clipper) {
        primary->clipper->GetHWnd(&hwnd);
    }
    if (!hwnd && primary->dd) {
        hwnd = primary->dd->coop_hwnd;
    }
    return hwnd;
}

HRESULT Surface::Blt(LPRECT dst_rect, LPDIRECTDRAWSURFACE7 src7, LPRECT src_rect, DWORD flags,
                     LPDDBLTFX fx) {
    Guard g;
    RECT dr = dst_rect ? *dst_rect : Full();
    if (kind != Kind::Primary && !ValidRect(dr, Width(), Height())) {
        RECT all = Full();
        if (!IntersectRect(&dr, &dr, &all)) {
            return DD_OK;
        }
    }
    const DWORD unsupported = flags & ~(DDBLT_WAIT | DDBLT_ASYNC | DDBLT_COLORFILL |
                                        DDBLT_DEPTHFILL | DDBLT_DONOTWAIT | DDBLT_ROP);
    if (unsupported) {
        static DWORD logged = 0;
        if ((logged & unsupported) != unsupported) {
            logged |= unsupported;
            Log("d3d11: Blt flags 0x%lX not emulated\n", unsupported);
        }
    }

    if (flags & DDBLT_COLORFILL) {
        const DWORD value = fx ? fx->dwFillColor : 0;
        const int w = dr.right - dr.left;
        const int h = dr.bottom - dr.top;
        switch (kind) {
            case Kind::Primary:
                return DD_OK;  // the present draws its own borders
            case Kind::Sys: {
                const int bytes = Bpp() / 8;
                for (int y = dr.top; y < dr.bottom; ++y) {
                    BYTE* p = mem + static_cast<size_t>(pitch) * y + dr.left * bytes;
                    for (int x = 0; x < w; ++x, p += bytes) {
                        memcpy(p, &value, bytes);
                    }
                }
                ++cpu_version;
                return DD_OK;
            }
            case Kind::RenderTarget: {
                DWORD argb = 0;
                ToBgra(desc.ddpfPixelFormat, reinterpret_cast<const BYTE*>(&value), 4, 1, 1,
                       reinterpret_cast<BYTE*>(&argb), 4);
                FillRect(&root->gpu, dr, argb);
                return DD_OK;
            }
            case Kind::VidTexture: {
                DWORD argb = 0;
                ToBgra(desc.ddpfPixelFormat, reinterpret_cast<const BYTE*>(&value), 4, 1, 1,
                       reinterpret_cast<BYTE*>(&argb), 4);
                std::vector<DWORD> fill(static_cast<size_t>(w) * h, argb);
                UploadBgra(&root->gpu, level, &dr, fill.data(), w * 4);
                mw4hdtex::OnChanged(&root->gpu, level);
                return DD_OK;
            }
            default:
                return DD_OK;
        }
    }
    if (flags & DDBLT_DEPTHFILL) {
        if (kind == Kind::Depth) {
            const int bits = Bpp();
            const double max = bits >= 32 ? 4294967295.0 : static_cast<double>((1u << bits) - 1);
            ClearDepth(&root->gpu, &dr, static_cast<float>((fx ? fx->dwFillDepth : 0) / max));
        }
        return DD_OK;
    }

    Surface* src = AsSurface(src7);
    if (!src) {
        return DDERR_INVALIDPARAMS;
    }
    RECT sr = src_rect ? *src_rect : src->Full();
    if (!ValidRect(sr, src->Width(), src->Height())) {
        RECT all = src->Full();
        if (!IntersectRect(&sr, &sr, &all)) {
            return DD_OK;
        }
    }
    const int dw = dr.right - dr.left;
    const int dh = dr.bottom - dr.top;
    const bool stretched = dw != sr.right - sr.left || dh != sr.bottom - sr.top;

    switch (kind) {
        case Kind::Primary: {
            GpuTexture* from = src->Gpu();
            if (!from) {
                LogOnceName("present from a surface without a Direct3D 11 copy");
                return DD_OK;
            }
            // The mouse aim marker (issue #15) on mission frames, drawn into
            // the frame as the Direct3D 7 path does, but on the GPU.
            mw4ddraw::AimGeometry aim;
            if (src->kind == Kind::RenderTarget && mw4ddraw::ShellMode() == 0 &&
                mw4ddraw::AimMarker(sr, &aim)) {
                using G = mw4ddraw::AimGeometry;
                if (aim.line) {
                    for (int pass = 0; pass < 2; ++pass) {
                        DrawLine(from, aim.area, static_cast<float>(aim.rx),
                                 static_cast<float>(aim.ry), static_cast<float>(aim.ex),
                                 static_cast<float>(aim.ey),
                                 static_cast<float>(pass == 0 ? aim.thick + 2 : aim.thick),
                                 pass == 0 ? G::kOutline : G::kGreen);
                    }
                }
                FillRects(from, aim.area, aim.dots, G::kDots, 1, G::kOutline);
                FillRects(from, aim.area, aim.dots, G::kDots, 0, G::kGreen);
            }
            if (src->kind == Kind::RenderTarget) {
                mw4fx::OnPresent(from, sr);  // Ctrl+F10 and the remastered status
            }
            HWND hwnd = PresentWindow(this);
            const HRESULT hr = Present(hwnd, from, sr);
            ResizeShell(src, hwnd);
            return hr;
        }
        case Kind::RenderTarget: {
            GpuTexture* from = src->Gpu();
            if (!from || from == &root->gpu) {
                LogOnceName("Blt onto the render target from this source");
                return DD_OK;
            }
            BltQuad(&root->gpu, dr, from, sr, false);
            return DD_OK;
        }
        case Kind::VidTexture: {
            std::vector<BYTE> pixels;
            if (src->kind != Kind::Sys && stretched) {
                LogOnceName("stretched Blt into a texture from video memory");
            }
            if (!SourceBgra(src, sr, dw, dh, &pixels)) {
                LogOnceName("Blt into a texture from this source");
                return DD_OK;
            }
            UploadBgra(&root->gpu, level, &dr, pixels.data(), dw * 4);
            mw4hdtex::OnUpload(&root->gpu, level, dr, pixels.data(), src->Bpp());
            return DD_OK;
        }
        case Kind::Sys: {
            if (src->kind == Kind::Sys && !stretched &&
                memcmp(&src->desc.ddpfPixelFormat, &desc.ddpfPixelFormat, sizeof(DDPIXELFORMAT)) == 0) {
                const int bytes = Bpp() / 8;
                for (int y = 0; y < dh; ++y) {
                    memmove(mem + static_cast<size_t>(pitch) * (dr.top + y) + dr.left * bytes,
                            src->mem + static_cast<size_t>(src->pitch) * (sr.top + y) +
                                sr.left * bytes,
                            static_cast<size_t>(dw) * bytes);
                }
            } else {
                std::vector<BYTE> pixels;
                if (!SourceBgra(src, sr, dw, dh, &pixels)) {
                    LogOnceName("Blt into system memory from this source");
                    return DD_OK;
                }
                FromBgra(desc.ddpfPixelFormat, pixels.data(), dw * 4, dw, dh,
                         mem + static_cast<size_t>(pitch) * dr.top + dr.left * (Bpp() / 8), pitch);
            }
            ++cpu_version;
            return DD_OK;
        }
        default:
            LogOnceName("Blt into a depth buffer");
            return DD_OK;
    }
}

// ---------------------------------------------------------------------------
// SurfaceV1 (IDirectDrawSurface / IDirectDrawSurface2)
// ---------------------------------------------------------------------------

void DescToV1(const DDSURFACEDESC2& in, DDSURFACEDESC* out) {
    memcpy(out, &in, offsetof(DDSURFACEDESC, ddsCaps));
    out->dwSize = sizeof(DDSURFACEDESC);
    out->ddsCaps.dwCaps = in.ddsCaps.dwCaps;
}

void DescFromV1(const DDSURFACEDESC& in, DDSURFACEDESC2* out) {
    memset(out, 0, sizeof(*out));
    memcpy(out, &in, offsetof(DDSURFACEDESC, ddsCaps));
    out->dwSize = sizeof(DDSURFACEDESC2);
    out->ddsCaps.dwCaps = in.ddsCaps.dwCaps;
}

HRESULT SurfaceV1::QueryInterface(REFIID iid, void** out) { return owner_->QueryInterface(iid, out); }
ULONG SurfaceV1::AddRef() { return owner_->AddRef(); }
ULONG SurfaceV1::Release() { return owner_->Release(); }
HRESULT SurfaceV1::AddAttachedSurface(LPDIRECTDRAWSURFACE2 s) {
    Surface* other = AsSurface(s);
    return owner_->AddAttachedSurface(other);
}
HRESULT SurfaceV1::Blt(LPRECT dr, LPDIRECTDRAWSURFACE2 src, LPRECT sr, DWORD flags, LPDDBLTFX fx) {
    return owner_->Blt(dr, AsSurface(src), sr, flags, fx);
}
HRESULT SurfaceV1::BltFast(DWORD x, DWORD y, LPDIRECTDRAWSURFACE2 src, LPRECT sr, DWORD flags) {
    return owner_->BltFast(x, y, AsSurface(src), sr, flags);
}
HRESULT SurfaceV1::DeleteAttachedSurface(DWORD flags, LPDIRECTDRAWSURFACE2 s) {
    return owner_->DeleteAttachedSurface(flags, AsSurface(s));
}
HRESULT SurfaceV1::GetAttachedSurface(LPDDSCAPS caps, LPDIRECTDRAWSURFACE2* out) {
    if (!caps || !out) {
        return DDERR_INVALIDPARAMS;
    }
    DDSCAPS2 caps2{};
    caps2.dwCaps = caps->dwCaps;
    LPDIRECTDRAWSURFACE7 found = nullptr;
    HRESULT hr = owner_->GetAttachedSurface(&caps2, &found);
    *out = SUCCEEDED(hr) ? static_cast<Surface*>(found)->V1() : nullptr;
    return hr;
}
HRESULT SurfaceV1::GetCaps(LPDDSCAPS caps) {
    if (!caps) {
        return DDERR_INVALIDPARAMS;
    }
    caps->dwCaps = owner_->desc.ddsCaps.dwCaps;
    return DD_OK;
}
HRESULT SurfaceV1::GetClipper(LPDIRECTDRAWCLIPPER* out) { return owner_->GetClipper(out); }
HRESULT SurfaceV1::GetColorKey(DWORD flags, LPDDCOLORKEY key) {
    return owner_->GetColorKey(flags, key);
}
HRESULT SurfaceV1::GetDC(HDC* dc) { return owner_->GetDC(dc); }
HRESULT SurfaceV1::GetPixelFormat(LPDDPIXELFORMAT format) { return owner_->GetPixelFormat(format); }
HRESULT SurfaceV1::GetSurfaceDesc(LPDDSURFACEDESC desc) {
    if (!desc || desc->dwSize != sizeof(DDSURFACEDESC)) {
        return DDERR_INVALIDPARAMS;
    }
    DescToV1(owner_->desc, desc);
    return DD_OK;
}
HRESULT SurfaceV1::Lock(LPRECT rect, LPDDSURFACEDESC desc, DWORD flags, HANDLE event) {
    if (!desc || desc->dwSize != sizeof(DDSURFACEDESC)) {
        return DDERR_INVALIDPARAMS;
    }
    DDSURFACEDESC2 d2 = owner_->desc;
    HRESULT hr = owner_->Lock(rect, &d2, flags, event);
    if (SUCCEEDED(hr)) {
        DescToV1(d2, desc);
    }
    return hr;
}
HRESULT SurfaceV1::ReleaseDC(HDC dc) { return owner_->ReleaseDC(dc); }
HRESULT SurfaceV1::SetClipper(LPDIRECTDRAWCLIPPER clipper) { return owner_->SetClipper(clipper); }
HRESULT SurfaceV1::SetColorKey(DWORD flags, LPDDCOLORKEY key) {
    return owner_->SetColorKey(flags, key);
}
HRESULT SurfaceV1::Unlock(LPVOID) { return owner_->Unlock(nullptr); }
HRESULT SurfaceV1::GetDDInterface(LPVOID* out) {
    if (!out) {
        return DDERR_INVALIDPARAMS;
    }
    owner_->dd->v1.AddRef();
    *out = static_cast<IDirectDraw*>(&owner_->dd->v1);
    return DD_OK;
}

// ---------------------------------------------------------------------------
// DirectDrawV1
// ---------------------------------------------------------------------------

HRESULT DirectDrawV1::QueryInterface(REFIID iid, void** out) {
    return owner_->QueryInterface(iid, out);
}
ULONG DirectDrawV1::AddRef() { return owner_->AddRef(); }
ULONG DirectDrawV1::Release() { return owner_->Release(); }
HRESULT DirectDrawV1::CreateClipper(DWORD flags, LPDIRECTDRAWCLIPPER* out, IUnknown* outer) {
    return owner_->CreateClipper(flags, out, outer);
}
HRESULT DirectDrawV1::CreateSurface(LPDDSURFACEDESC desc, LPDIRECTDRAWSURFACE* out, IUnknown*) {
    if (!desc || !out || desc->dwSize != sizeof(DDSURFACEDESC)) {
        return DDERR_INVALIDPARAMS;
    }
    DDSURFACEDESC2 d2;
    DescFromV1(*desc, &d2);
    Surface* s = nullptr;
    HRESULT hr = owner_->CreateSurfaceImpl(d2, &s);
    *out = s ? reinterpret_cast<LPDIRECTDRAWSURFACE>(s->V1()) : nullptr;
    return hr;
}
struct ModeForward {
    LPDDENUMMODESCALLBACK cb;
    LPVOID ctx;
};
HRESULT CALLBACK ModeToV1(LPDDSURFACEDESC2 desc, LPVOID ctx) {
    auto* f = static_cast<ModeForward*>(ctx);
    DDSURFACEDESC d1;
    DescToV1(*desc, &d1);
    return f->cb(&d1, f->ctx);
}
HRESULT DirectDrawV1::EnumDisplayModes(DWORD flags, LPDDSURFACEDESC desc, LPVOID ctx,
                                       LPDDENUMMODESCALLBACK cb) {
    if (!cb) {
        return DDERR_INVALIDPARAMS;
    }
    DDSURFACEDESC2 filter;
    if (desc) {
        DescFromV1(*desc, &filter);
    }
    ModeForward f{cb, ctx};
    return owner_->EnumDisplayModes(flags, desc ? &filter : nullptr, &f, ModeToV1);
}
HRESULT DirectDrawV1::GetCaps(LPDDCAPS hal, LPDDCAPS hel) {
    return owner_->real1 ? owner_->real1->GetCaps(hal, hel) : DDERR_GENERIC;
}
HRESULT DirectDrawV1::GetDisplayMode(LPDDSURFACEDESC desc) {
    return owner_->real1 ? owner_->real1->GetDisplayMode(desc) : DDERR_GENERIC;
}
HRESULT DirectDrawV1::GetFourCCCodes(LPDWORD count, LPDWORD codes) {
    return owner_->real1 ? owner_->real1->GetFourCCCodes(count, codes) : DDERR_GENERIC;
}
HRESULT DirectDrawV1::GetGDISurface(LPDIRECTDRAWSURFACE* out) {
    if (!out) {
        return DDERR_INVALIDPARAMS;
    }
    LPDIRECTDRAWSURFACE7 s = nullptr;
    HRESULT hr = owner_->GetGDISurface(&s);
    *out = SUCCEEDED(hr) ? reinterpret_cast<LPDIRECTDRAWSURFACE>(static_cast<Surface*>(s)->V1())
                         : nullptr;
    return hr;
}
HRESULT DirectDrawV1::GetMonitorFrequency(LPDWORD freq) { return owner_->GetMonitorFrequency(freq); }
HRESULT DirectDrawV1::GetScanLine(LPDWORD line) { return owner_->GetScanLine(line); }
HRESULT DirectDrawV1::GetVerticalBlankStatus(LPBOOL status) {
    return owner_->GetVerticalBlankStatus(status);
}
HRESULT DirectDrawV1::SetCooperativeLevel(HWND hwnd, DWORD flags) {
    return owner_->SetCooperativeLevel(hwnd, flags);
}
HRESULT DirectDrawV1::SetDisplayMode(DWORD w, DWORD h, DWORD bpp) {
    return owner_->SetDisplayMode(w, h, bpp, 0, 0);
}
HRESULT DirectDrawV1::WaitForVerticalBlank(DWORD flags, HANDLE event) {
    return owner_->WaitForVerticalBlank(flags, event);
}

// ---------------------------------------------------------------------------
// Vertex buffer (system memory; the census saw them created, never drawn)
// ---------------------------------------------------------------------------

class VertexBuffer final : public IDirect3DVertexBuffer7 {
   public:
    LONG refs = 1;
    D3DVERTEXBUFFERDESC desc{};
    std::vector<BYTE> data;
    UINT stride = 0;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, IID_IDirect3DVertexBuffer7)) {
            AddRef();
            *out = this;
            return S_OK;
        }
        LogIid("VertexBuffer::QueryInterface", iid);
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&refs);
        if (n == 0) {
            delete this;
        }
        return n;
    }
    HRESULT STDMETHODCALLTYPE Lock(DWORD, LPVOID* out, LPDWORD size) override {
        if (!out) {
            return DDERR_INVALIDPARAMS;
        }
        *out = data.data();
        if (size) {
            *size = static_cast<DWORD>(data.size());
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE Unlock() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE ProcessVertices(DWORD, DWORD, DWORD, LPDIRECT3DVERTEXBUFFER7, DWORD,
                                              LPDIRECT3DDEVICE7, DWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE GetVertexBufferDesc(LPD3DVERTEXBUFFERDESC out) override {
        if (!out) {
            return DDERR_INVALIDPARAMS;
        }
        *out = desc;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE Optimize(LPDIRECT3DDEVICE7, DWORD) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE ProcessVerticesStrided(DWORD, DWORD, DWORD,
                                                     LPD3DDRAWPRIMITIVESTRIDEDDATA, DWORD,
                                                     LPDIRECT3DDEVICE7, DWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
};

UINT FvfStride(DWORD fvf) {
    UINT size = 0;
    switch (fvf & D3DFVF_POSITION_MASK) {
        case D3DFVF_XYZ: size = 12; break;
        case D3DFVF_XYZRHW: size = 16; break;
        case D3DFVF_XYZB1: size = 16; break;
        case D3DFVF_XYZB2: size = 20; break;
        case D3DFVF_XYZB3: size = 24; break;
        case D3DFVF_XYZB4: size = 28; break;
        case D3DFVF_XYZB5: size = 32; break;
    }
    if (fvf & D3DFVF_NORMAL) size += 12;
    if (fvf & D3DFVF_RESERVED1) size += 4;
    if (fvf & D3DFVF_DIFFUSE) size += 4;
    if (fvf & D3DFVF_SPECULAR) size += 4;
    const UINT count = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    for (UINT i = 0; i < count; ++i) {
        const UINT format = (fvf >> (16 + i * 2)) & 3;
        size += (format == 0 ? 2 : format == 1 ? 3 : format == 2 ? 4 : 1) * 4;
    }
    return size;
}

// ---------------------------------------------------------------------------
// Device
// ---------------------------------------------------------------------------

class Device final : public IDirect3DDevice7 {
   public:
    LONG refs = 1;
    DirectDraw* dd = nullptr;
    GUID clsid{};
    Surface* target = nullptr;
    Surface* textures[8] = {};
    DrawState state;
    D3DMATRIX transforms[32] = {};

    ~Device() {
        for (Surface*& t : textures) {
            if (t) {
                t->Release();
            }
        }
        if (target) {
            target->Release();
        }
        dd->Release();
    }

    // Brings the draw state's resources up to date (the depth buffer is the
    // one attached to the render target now, as the depth-buffer fix of the
    // Direct3D 7 path makes it).
    bool Prepare() {
        if (!target || target->kind != Kind::RenderTarget) {
            return false;
        }
        state.target = &target->root->gpu;
        state.depth = (target->zbuffer && target->zbuffer->gpu.dsv) ? &target->zbuffer->gpu
                                                                     : nullptr;
        return state.target->rtv != nullptr;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) {
            return E_POINTER;
        }
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, IID_IDirect3DDevice7)) {
            AddRef();
            *out = this;
            return S_OK;
        }
        LogIid("Device::QueryInterface", iid);
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&refs);
        if (n == 0) {
            Guard g;
            delete this;
        }
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetCaps(LPD3DDEVICEDESC7 out) override {
        if (!out) {
            return DDERR_INVALIDPARAMS;
        }
        for (const DeviceInfo& d : g_devices) {
            if (IsEqualGUID(d.guid, clsid)) {
                *out = d.desc;
                return D3D_OK;
            }
        }
        if (!g_devices.empty()) {
            *out = g_devices.back().desc;
            return D3D_OK;
        }
        return DDERR_GENERIC;
    }
    HRESULT STDMETHODCALLTYPE EnumTextureFormats(LPD3DENUMPIXELFORMATSCALLBACK cb,
                                                 LPVOID ctx) override;
    HRESULT STDMETHODCALLTYPE BeginScene() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE EndScene() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDirect3D(LPDIRECT3D7* out) override {
        if (!out) {
            return DDERR_INVALIDPARAMS;
        }
        dd->AddRef();
        *out = &dd->d3d;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetRenderTarget(LPDIRECTDRAWSURFACE7 s, DWORD) override {
        Guard g;
        Surface* t = AsSurface(s);
        if (!t) {
            return DDERR_INVALIDPARAMS;
        }
        t->AddRef();
        if (target) {
            target->Release();
        }
        target = t;
        state.viewport = {0, 0, t->Width(), t->Height(), 0.0f, 1.0f};
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRenderTarget(LPDIRECTDRAWSURFACE7* out) override {
        if (!out) {
            return DDERR_INVALIDPARAMS;
        }
        *out = target;
        if (target) {
            target->AddRef();
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE Clear(DWORD count, LPD3DRECT rects, DWORD flags, D3DCOLOR color,
                                    D3DVALUE z, DWORD stencil) override {
        Guard g;
        if (!Prepare()) {
            return D3D_OK;
        }
        if ((flags & D3DCLEAR_ZBUFFER) && !state.depth) {
            // What Direct3D 7 answers; GameOS then clears colour only.
            if (!(flags & D3DCLEAR_TARGET)) {
                return D3DERR_ZBUFFER_NOTPRESENT;
            }
        }
        return mw4d3d11::Clear(&state, count, rects, flags, color, z, stencil);
    }
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE type, LPD3DMATRIX m) override {
        if (m && static_cast<DWORD>(type) < 32) {
            transforms[type] = *m;
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE type, LPD3DMATRIX m) override {
        if (m && static_cast<DWORD>(type) < 32) {
            *m = transforms[type];
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetViewport(LPD3DVIEWPORT7 vp) override {
        if (!vp) {
            return DDERR_INVALIDPARAMS;
        }
        state.viewport = *vp;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE, LPD3DMATRIX) override {
        STUB_RETURN(D3D_OK);
    }
    HRESULT STDMETHODCALLTYPE GetViewport(LPD3DVIEWPORT7 vp) override {
        if (!vp) {
            return DDERR_INVALIDPARAMS;
        }
        *vp = state.viewport;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetMaterial(LPD3DMATERIAL7) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetMaterial(LPD3DMATERIAL7 m) override {
        if (m) {
            memset(m, 0, sizeof(*m));
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetLight(DWORD, LPD3DLIGHT7) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetLight(DWORD, LPD3DLIGHT7) override { STUB_RETURN(DDERR_INVALIDPARAMS); }
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE type, DWORD value) override {
        const DWORD index = static_cast<DWORD>(type);
        if (index < 256) {
            state.rs[index] = value;
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE type, LPDWORD value) override {
        const DWORD index = static_cast<DWORD>(type);
        if (!value || index >= 256) {
            return DDERR_INVALIDPARAMS;
        }
        *value = state.rs[index];
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE BeginStateBlock() override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE EndStateBlock(LPDWORD) override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE PreLoad(LPDIRECTDRAWSURFACE7) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE type, DWORD fvf, LPVOID vertices,
                                            DWORD count, DWORD) override {
        Guard g;
        if (!Prepare()) {
            return D3D_OK;
        }
        return Draw(&state, type, fvf, vertices, count, nullptr, 0);
    }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE type, DWORD fvf, LPVOID vertices,
                                                   DWORD vertex_count, LPWORD indices,
                                                   DWORD index_count, DWORD) override {
        Guard g;
        if (!Prepare()) {
            return D3D_OK;
        }
        return Draw(&state, type, fvf, vertices, vertex_count, indices, index_count);
    }
    HRESULT STDMETHODCALLTYPE SetClipStatus(LPD3DCLIPSTATUS) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetClipStatus(LPD3DCLIPSTATUS) override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE DrawPrimitiveStrided(D3DPRIMITIVETYPE, DWORD,
                                                   LPD3DDRAWPRIMITIVESTRIDEDDATA, DWORD,
                                                   DWORD) override {
        STUB_RETURN(D3D_OK);
    }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveStrided(D3DPRIMITIVETYPE, DWORD,
                                                          LPD3DDRAWPRIMITIVESTRIDEDDATA, DWORD,
                                                          LPWORD, DWORD, DWORD) override {
        STUB_RETURN(D3D_OK);
    }
    HRESULT STDMETHODCALLTYPE DrawPrimitiveVB(D3DPRIMITIVETYPE type, LPDIRECT3DVERTEXBUFFER7 vb,
                                              DWORD start, DWORD count, DWORD) override {
        Guard g;
        auto* buffer = static_cast<VertexBuffer*>(vb);
        if (!buffer || !Prepare()) {
            return D3D_OK;
        }
        LogOnceName("DrawPrimitiveVB");
        return Draw(&state, type, buffer->desc.dwFVF, buffer->data.data() + start * buffer->stride,
                    count, nullptr, 0);
    }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveVB(D3DPRIMITIVETYPE type,
                                                     LPDIRECT3DVERTEXBUFFER7 vb, DWORD start,
                                                     DWORD count, LPWORD indices,
                                                     DWORD index_count, DWORD) override {
        Guard g;
        auto* buffer = static_cast<VertexBuffer*>(vb);
        if (!buffer || !Prepare()) {
            return D3D_OK;
        }
        LogOnceName("DrawIndexedPrimitiveVB");
        return Draw(&state, type, buffer->desc.dwFVF, buffer->data.data() + start * buffer->stride,
                    count, indices, index_count);
    }
    HRESULT STDMETHODCALLTYPE ComputeSphereVisibility(LPD3DVECTOR, LPD3DVALUE, DWORD, DWORD,
                                                      LPDWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD stage, LPDIRECTDRAWSURFACE7* out) override {
        if (!out || stage >= 8) {
            return DDERR_INVALIDPARAMS;
        }
        *out = textures[stage];
        if (textures[stage]) {
            textures[stage]->AddRef();
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD stage, LPDIRECTDRAWSURFACE7 s) override {
        Guard g;
        if (stage >= 8) {
            return DDERR_INVALIDPARAMS;
        }
        Surface* t = AsSurface(s);
        if (t == textures[stage]) {
            return D3D_OK;
        }
        if (t) {
            t->AddRef();
        }
        if (textures[stage]) {
            textures[stage]->Release();
        }
        textures[stage] = t;
        GpuTexture* gpu = nullptr;
        if (t && (t->kind == Kind::VidTexture || t->kind == Kind::RenderTarget)) {
            gpu = t->root->gpu.srv ? &t->root->gpu : nullptr;
        } else if (t) {
            LogOnceName("SetTexture with a system-memory surface");
        }
        state.texture[stage] = gpu;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type,
                                                   LPDWORD value) override {
        if (!value || stage >= 8 || static_cast<DWORD>(type) >= 32) {
            return DDERR_INVALIDPARAMS;
        }
        *value = state.tss[stage][type];
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type,
                                                   DWORD value) override {
        if (stage >= 8 || static_cast<DWORD>(type) >= 32) {
            return DDERR_INVALIDPARAMS;
        }
        state.tss[stage][type] = value;
        if (type == D3DTSS_ADDRESS) {
            state.tss[stage][D3DTSS_ADDRESSU] = value;
            state.tss[stage][D3DTSS_ADDRESSV] = value;
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE ValidateDevice(LPDWORD passes) override {
        if (passes) {
            *passes = 1;
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE ApplyStateBlock(DWORD) override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE CaptureStateBlock(DWORD) override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE DeleteStateBlock(DWORD) override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE, LPDWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE Load(LPDIRECTDRAWSURFACE7, LPPOINT, LPDIRECTDRAWSURFACE7, LPRECT,
                                   DWORD) override {
        STUB_RETURN(DDERR_UNSUPPORTED);
    }
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD, BOOL) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD, BOOL* enabled) override {
        if (enabled) {
            *enabled = FALSE;
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD, D3DVALUE*) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD, D3DVALUE*) override { STUB_RETURN(DDERR_UNSUPPORTED); }
    HRESULT STDMETHODCALLTYPE GetInfo(DWORD, LPVOID, DWORD) override { return S_FALSE; }
};

// Texture formats come from a short-lived real Direct3D 7 device, so they
// are exactly what the driver offers on the Direct3D 7 path.
HRESULT Device::EnumTextureFormats(LPD3DENUMPIXELFORMATSCALLBACK cb, LPVOID ctx) {
    if (!cb) {
        return DDERR_INVALIDPARAMS;
    }
    if (!g_texture_formats_done && dd->real && dd->real3d) {
        g_texture_formats_done = true;
        DDSURFACEDESC2 d{};
        d.dwSize = sizeof(d);
        d.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT;
        d.dwWidth = 64;
        d.dwHeight = 64;
        d.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_3DDEVICE | DDSCAPS_VIDEOMEMORY;
        IDirectDrawSurface7* surface = nullptr;
        IDirect3DDevice7* device = nullptr;
        HRESULT hr = dd->real->CreateSurface(&d, &surface, nullptr);
        if (SUCCEEDED(hr)) {
            hr = dd->real3d->CreateDevice(clsid, surface, &device);
            if (FAILED(hr)) {
                hr = dd->real3d->CreateDevice(IID_IDirect3DHALDevice, surface, &device);
            }
        }
        if (SUCCEEDED(hr) && device) {
            device->EnumTextureFormats(CollectFormat, nullptr);
            device->Release();
        } else {
            Log("d3d11: no Direct3D 7 device for the texture formats (%08lX)\n", hr);
        }
        if (surface) {
            surface->Release();
        }
        Log("d3d11: %u texture formats from the system\n",
            static_cast<unsigned>(g_texture_formats.size()));
    }
    if (g_texture_formats.empty()) {
        // What the census saw.
        const DWORD formats[][5] = {
            {32, 0xFF0000, 0xFF00, 0xFF, 0},
            {32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000},
            {16, 0xF800, 0x07E0, 0x001F, 0},
            {16, 0x7C00, 0x03E0, 0x001F, 0x8000},
            {16, 0x0F00, 0x00F0, 0x000F, 0xF000},
        };
        for (const auto& f : formats) {
            DDPIXELFORMAT p{};
            p.dwSize = sizeof(p);
            p.dwFlags = DDPF_RGB | (f[4] ? DDPF_ALPHAPIXELS : 0);
            p.dwRGBBitCount = f[0];
            p.dwRBitMask = f[1];
            p.dwGBitMask = f[2];
            p.dwBBitMask = f[3];
            p.dwRGBAlphaBitMask = f[4];
            g_texture_formats.push_back(p);
        }
    }
    for (DDPIXELFORMAT f : g_texture_formats) {
        if (cb(&f, ctx) != D3DENUMRET_OK) {
            break;
        }
    }
    return D3D_OK;
}

// ---------------------------------------------------------------------------
// Direct3D
// ---------------------------------------------------------------------------

HRESULT Direct3D::QueryInterface(REFIID iid, void** out) { return owner_->QueryInterface(iid, out); }
ULONG Direct3D::AddRef() { return owner_->AddRef(); }
ULONG Direct3D::Release() { return owner_->Release(); }

HRESULT Direct3D::EnumDevices(LPD3DENUMDEVICESCALLBACK7 cb, LPVOID ctx) {
    return owner_->real3d ? owner_->real3d->EnumDevices(cb, ctx) : DDERR_GENERIC;
}

HRESULT Direct3D::EnumZBufferFormats(REFCLSID clsid, LPD3DENUMPIXELFORMATSCALLBACK cb, LPVOID ctx) {
    return owner_->real3d ? owner_->real3d->EnumZBufferFormats(clsid, cb, ctx) : DDERR_GENERIC;
}

HRESULT Direct3D::CreateVertexBuffer(LPD3DVERTEXBUFFERDESC desc, LPDIRECT3DVERTEXBUFFER7* out,
                                     DWORD) {
    if (!desc || !out) {
        return DDERR_INVALIDPARAMS;
    }
    auto* vb = new VertexBuffer();
    vb->desc = *desc;
    vb->stride = FvfStride(desc->dwFVF);
    vb->data.assign(static_cast<size_t>(vb->stride) * desc->dwNumVertices, 0);
    *out = vb;
    return D3D_OK;
}

HRESULT Direct3D::CreateDevice(REFCLSID clsid, LPDIRECTDRAWSURFACE7 s, LPDIRECT3DDEVICE7* out) {
    Guard g;
    if (!out) {
        return DDERR_INVALIDPARAMS;
    }
    *out = nullptr;
    Surface* target = AsSurface(s);
    if (!target) {
        return DDERR_INVALIDPARAMS;
    }
    auto* device = new Device();
    device->dd = owner_;
    owner_->AddRef();
    device->clsid = clsid;
    target->AddRef();
    device->target = target;
    InitDrawState(&device->state, target->zbuffer != nullptr);
    device->state.viewport = {0, 0, target->Width(), target->Height(), 0.0f, 1.0f};
    // Direct3D 7 switches the FPU to single precision when a device is
    // created, unless the application asked it to keep the FPU as it is.
    const DWORD flags = owner_->coop_flags;
    if (!(flags & (DDSCL_FPUPRESERVE | DDSCL_FPUSETUP))) {
        unsigned int current = 0;
        _controlfp_s(&current, _PC_24, _MCW_PC);
    }
    Log("d3d11: CreateDevice {%08lX} on a %s %lux%lu -> %p\n", clsid.Data1, KindName(target->kind),
        target->Width(), target->Height(), device);
    *out = device;
    return D3D_OK;
}

}  // namespace

HRESULT CreateDirectDraw(GUID* guid, REFIID iid, void** out) {
    if (!out) {
        return DDERR_INVALIDPARAMS;
    }
    *out = nullptr;
    if (!RenderInit()) {
        return DDERR_GENERIC;
    }
    mw4fx::Start();  // new effects' settings; hooks the game's lighting when asked
    auto* dd = new DirectDraw();
    if (!dd->Init(guid)) {
        delete dd;
        return DDERR_GENERIC;
    }
    HRESULT hr = dd->QueryInterface(iid, out);
    dd->Release();
    Log("d3d11: DirectDrawCreateEx -> %p (%08lX)\n", *out, hr);
    return hr;
}

HRESULT CreateDirectDrawV1(GUID* guid, IDirectDraw** out) {
    return CreateDirectDraw(guid, IID_IDirectDraw, reinterpret_cast<void**>(out));
}

}  // namespace mw4d3d11
