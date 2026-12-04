// Direct3D 11 backend (issue #70, docs/D3D11.md).
//
// With [graphics] backend=d3d11 the ddraw proxy does not forward
// DirectDrawCreate/Ex to the system DirectDraw; it hands out the objects in
// d3d11_backend.cpp (IDirectDraw7 / IDirectDraw, surfaces, clipper,
// IDirect3D7, IDirect3DDevice7, vertex buffers), which draw through
// Direct3D 11 (d3d11_render.cpp). Only what the game uses (the API census in
// docs/D3D11.md) is implemented; anything else is logged once.
//
// No new shaders in the sense of the fidelity rule: the shaders here only
// reproduce Direct3D 7's fixed-function result for the states the game sets.
#pragma once

#include <windows.h>

#include <d3d11.h>
#include <ddraw.h>
#include <d3d.h>

namespace mw4ddraw {
// The aim marker's shapes on a frame (ddraw_proxy.cpp, issue #15).
struct AimGeometry {
    static constexpr int kDots = 48;
    static constexpr DWORD kGreen = 0x0040FF40;
    static constexpr DWORD kOutline = 0x00101010;
    RECT area;
    bool line;  // a line from the reticle (rx, ry) to the ring's edge (ex, ey)
    int rx, ry, ex, ey;
    int cx, cy, radius, thick;
    RECT dots[kDots];  // the ring: squares of thick x thick pixels
};

// Provided by ddraw_proxy.cpp.
void Log(const char* fmt, ...);
FARPROC RealExport(const char* name);
RECT FitAspect(int width, int height, int content_w, int content_h);
void PublishFrontendView(const RECT& view, int content_w, int content_h);
int ShellMode();  // 1 shell, 0 mission, -1 unknown
bool CaptureEnabled();
bool TakeShotRequest(wchar_t* out_path, size_t cch);
bool AimMarker(const RECT& area, AimGeometry* out);  // false: nothing to draw
bool MenuLanczos();  // [frontend] stretch=1 and filter=lanczos
}  // namespace mw4ddraw

// menu_scaler.cpp and hdmovie.cpp: the same code the Direct3D 7 path uses.
namespace mw4scale {
bool ScaleLanczos(const unsigned char* src, int src_pitch, int sw, int sh, unsigned char* dst,
                  int dst_pitch, int dw, int dh);
}
namespace mw4movie {
bool Present(unsigned char* dst, int w, int h, const RECT& content, const unsigned char* frame,
             int frame_pitch, bool full);
}

namespace mw4d3d11 {

// d3d11_backend.cpp: the DirectDraw entry points in backend mode.
HRESULT CreateDirectDraw(GUID* guid, REFIID iid, void** out);
HRESULT CreateDirectDrawV1(GUID* guid, IDirectDraw** out);

// ---------------------------------------------------------------------------
// d3d11_render.cpp
// ---------------------------------------------------------------------------

enum class GpuKind { Texture, RenderTarget, Depth, Upload };

struct GpuTexture {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    UINT width = 0;
    UINT height = 0;
    UINT levels = 0;
    GpuKind kind = GpuKind::Texture;
};

// Device state as Direct3D 7 holds it (only what the shaders and state
// objects read). Indices are the D3D7 enum values.
struct DrawState {
    DWORD rs[256];
    DWORD tss[8][32];
    GpuTexture* texture[8];
    D3DVIEWPORT7 viewport;
    GpuTexture* target;
    GpuTexture* depth;
};

bool RenderInit();
void InitDrawState(DrawState* state, bool has_depth);

bool CreateGpuTexture(GpuKind kind, UINT width, UINT height, UINT levels, GpuTexture* out);
void ReleaseGpuTexture(GpuTexture* texture);

// Writes 32-bit BGRA pixels into |level| of |texture| at |rect| (nullptr = whole level).
void UploadBgra(GpuTexture* texture, UINT level, const RECT* rect, const void* pixels, UINT pitch);
// Reads level 0 of |texture| as 32-bit BGRA (width x height).
bool ReadBgra(GpuTexture* texture, void* pixels, UINT pitch);

// Copies src_rect of |src| (level 0) into dst_rect of |dst| (a render target).
void BltQuad(GpuTexture* dst, const RECT& dst_rect, GpuTexture* src, const RECT& src_rect,
             bool linear);
void FillRect(GpuTexture* dst, const RECT& rect, DWORD argb);
void ClearDepth(GpuTexture* depth, const RECT* rect, float z);

HRESULT Draw(DrawState* state, D3DPRIMITIVETYPE type, DWORD fvf, const void* vertices,
             DWORD vertex_count, const WORD* indices, DWORD index_count);
HRESULT Clear(DrawState* state, DWORD count, const D3DRECT* rects, DWORD flags, DWORD color,
              float z, DWORD stencil);

// Presents src_rect of the render target |src| into |hwnd|'s client area.
HRESULT Present(HWND hwnd, GpuTexture* src, const RECT& src_rect);

// Solid-colour rectangles and a thick line drawn into a render target (the
// aim marker), clipped to |clip|. Colours are 0x00RRGGBB.
void FillRects(GpuTexture* dst, const RECT& clip, const RECT* rects, int count, int grow,
               DWORD rgb);
void DrawLine(GpuTexture* dst, const RECT& clip, float x0, float y0, float x1, float y1,
              float width, DWORD rgb);

// Pixel helpers (d3d11_backend.cpp uses them for format conversion).
int BitsPerPixel(const DDPIXELFORMAT& format);
void ToBgra(const DDPIXELFORMAT& format, const BYTE* src, int src_pitch, int width, int height,
            BYTE* dst, int dst_pitch);
void FromBgra(const DDPIXELFORMAT& format, const BYTE* src, int src_pitch, int width, int height,
              BYTE* dst, int dst_pitch);

}  // namespace mw4d3d11
