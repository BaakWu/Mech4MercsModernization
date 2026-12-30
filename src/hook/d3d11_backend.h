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
#include <vector>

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
bool NativeRes();  // [frontend] native_res=1: the 800x600 shell drawn at N x its size
bool SharpText();
bool SmoothIcons();
// Suspends other threads while writing code (issue #205); no RWX page on the
// normal path.
bool SafeWriteCode(void* address, const void* data, size_t size);
}  // namespace mw4ddraw

// menu_scaler.cpp and hdmovie.cpp: the same code the Direct3D 7 path uses.
namespace mw4scale {
bool ScaleLanczos(const unsigned char* src, int src_pitch, int sw, int sh, unsigned char* dst,
                  int dst_pitch, int dw, int dh);
}
namespace mw4d3d11 { struct GpuTexture; }
namespace mw4movie {
enum class MenuMovies { None, Cpu, Gpu };
MenuMovies MoviesThisFrame();
void PresentBoxes(mw4d3d11::GpuTexture* menu, const RECT& view, const RECT& content);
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
enum class FireSheet { None, Fx3, Fx45, Blast, Mushroom };

struct MenuCell {
    RECT rect;
    UINT index, rows;
};

struct GpuTexture {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    UINT width = 0;
    UINT height = 0;
    // [frontend] native_res (issue #172): the shell's 800x600 render target
    // and depth buffer are allocated at |scale| times that size; the surface
    // keeps its logical 800x600 size for GameOS.
    UINT scale = 1;
    UINT LogicalWidth() const { return scale > 1 ? width / scale : width; }
    UINT LogicalHeight() const { return scale > 1 ? height / scale : height; }
    UINT levels = 0;
    GpuKind kind = GpuKind::Texture;
    bool shell_font = false;  // full upload matches a 3.1c .d3f alpha sheet
    std::vector<MenuCell> menu_cells;  // invalidated by overlapping uploads
    // Upscaled copy of this texture's picture (issue #69, hdtex_pack.cpp);
    // shared, owned by the pack cache.
    ID3D11ShaderResourceView* hd = nullptr;
    unsigned long long hd_key = 0;
    bool hd_alpha = false;
    bool hd_skin = false;  // composited 'Mech skin: alpha stores fixed detail coverage
    bool hd_terrain = false;  // a composited terrain tile blended again (hd_terrain_lod_bias)
    UINT terrain_tile = 0;    // same map tile at either texture resolution
    bool hd_page = false;     // baked terrain page in the same map's recipe
    bool hd_headlamp = false; // native projected beam, including tone-matched copies
    bool hd_point_projection = false; // additive terrain light from an effect
    FireSheet fire_sheet = FireSheet::None;
    // A cut-out sprite whose copy keeps a smooth alpha on every level: drawn
    // with linear mips and the alpha test at one half (index flag 'c').
    bool hd_cutout = false;
    // The mission portrait is the exception to the flat-interface guard.
    bool hd_portrait = false;
    // Normal map of a painted 'Mech skin's base (issue #173, per-pixel
    // lighting relief); shared, owned by the pack cache.
    ID3D11ShaderResourceView* hd_normal = nullptr;
    // The pack file of a plain upscaled copy (its normal map is
    // <normal_maps_dir>\<same name>), and whether that was looked for.
    const wchar_t* hd_file = nullptr;
    bool hd_normal_tried = false;
    // The game's tone for this texture when it uploaded it changed (found by
    // signature): the copy is drawn as gain * colour ^ gamma to match.
    float hd_gain = 1.0f;
    float hd_gamma = 1.0f;
    int sig_tries = 0;  // signature lookups that found nothing (a changing texture)
    unsigned long sig_last = 0;  // GetTickCount of the last one
    // Anti-aliasing ([graphics] antialias, issue #71): a multisampled twin
    // of a render target or depth buffer the mission draws into. Draws go to
    // the twin; anything else that reads the target resolves it first
    // (ms_newer), and anything that writes the target itself marks it newer
    // (single_newer) so the next draw copies it into the twin.
    ID3D11Texture2D* ms_tex = nullptr;
    ID3D11RenderTargetView* ms_rtv = nullptr;
    ID3D11DepthStencilView* ms_dsv = nullptr;
    UINT ms_samples = 0;
    UINT ms_failed_samples = 0;  // don't retry a failed twin every draw
    bool ms_newer = false;
    bool single_newer = false;
};

// One pair per movie player, reused across frames on the render thread.
struct MovieLayer {
    GpuTexture snapshot, decoded;
    RECT area{};  // logical pixels of the unscaled shell
    unsigned uploaded = 0;
};
bool SnapshotMovie(IDirectDrawSurface7* dest, const RECT& area, MovieLayer* layer);
bool CopyMovieBox(GpuTexture* src, const RECT& area, MovieLayer* layer);
void DrawMovieBox(MovieLayer* layer, GpuTexture* menu, const RECT& view, const RECT& box,
                  const BYTE* pixels, int w, int h, int crop_x, int crop_y, unsigned serial);
void DrawMovieFull(MovieLayer* layer, const RECT& view, const RECT& box, const BYTE* pixels,
                   int w, int h, int crop_x, int crop_y, unsigned serial);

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
ID3D11Device* RenderDevice();
// Drops |srv| from the bound-state cache (it is about to be released).
void ForgetBound(ID3D11ShaderResourceView* srv);
void InitDrawState(DrawState* state, bool has_depth);

bool CreateGpuTexture(GpuKind kind, UINT width, UINT height, UINT levels, GpuTexture* out);
void ReleaseGpuTexture(GpuTexture* texture);

// Writes 32-bit BGRA pixels into |level| of |texture| at |rect| (nullptr = whole level).
void UploadBgra(GpuTexture* texture, UINT level, const RECT* rect, const void* pixels, UINT pitch);
// Reads level 0 of |texture| as 32-bit BGRA (width x height).
bool ReadBgra(GpuTexture* texture, void* pixels, UINT pitch);
// As above, box-filtered to the surface's logical size, tightly packed.
bool ReadLogicalBgra(GpuTexture* texture, BYTE* pixels);

// Copies src_rect of |src| (level 0) into dst_rect of |dst| (a render target).
void BltQuad(GpuTexture* dst, const RECT& dst_rect, GpuTexture* src, const RECT& src_rect,
             bool linear);
void FillRect(GpuTexture* dst, const RECT& rect, DWORD argb);
// A new size x size texture (with mips): lerp(camo, base, base alpha), the
// game's painted 'Mech skin (issue #69). nullptr if it cannot be made.
// One step of the game's terrain compositing (issue #69,
// tools/hdtextures/compost.py recipe): kind 0 the background colour, 1 a
// colour layer through its mask, 2 the lightmap (colour) times tint, 3 an
// unmasked piece (overwrites its rect), 4 a picture (stretched over its
// rect, cut by its alpha with flag 16), 5 an unmasked piece multiplied in,
// 6 a constant (tint: the bake's ambient offset) added. x0..y1: the map-unit rect drawn;
// mx0..my1: the mask's (picture's) rect; cox, coy, cpx, cpy: the colour's
// origin and repeat in map units; flags: 1 / 2 colour mirrored x / y, 4 / 8
// mask mirrored x / y, 16 alpha. offset: the mask's half-texel offset in uv.
struct CompostDraw {
    ID3D11ShaderResourceView* colour;
    ID3D11ShaderResourceView* mask;
    int kind;
    float x0, y0, x1, y1;
    float offset;
    float tint[4];
    float mx0, my0, mx1, my1;
    float cox, coy, cpx, cpy;
    int flags;
};
// The composited terrain tile at map units tile_x, tile_y (tile_units
// across) drawn again from the steps at size x size, with mips. With game
// (the game's own tile, 32-bit BGRA, game_w across) its broad colour is the
// game's and only the fine detail the steps' (ps_tmatch).
ID3D11ShaderResourceView* ComposeTerrain(const CompostDraw* draws, size_t count, float tile_x,
                                         float tile_y, float tile_units, UINT size,
                                         unsigned long long* bytes, const BYTE* game = nullptr,
                                         int game_w = 0, int match_px = 64);
// game: the skin the game painted (game_size across): where it differs
// from base + camouflage (the pilot's insignia, decals) it is kept.
ID3D11ShaderResourceView* ComposeCamo(ID3D11ShaderResourceView* camo,
                                      ID3D11ShaderResourceView* base, UINT size,
                                      ID3D11ShaderResourceView* game, UINT game_size,
                                      const float* offset, unsigned long long* bytes);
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

// hdtex_pack.cpp: upscaled textures (issue #69).
namespace mw4hdtex {
// menu_icons.cpp: matches are independent of the current Ctrl+F10 state.
void LoadMenuIcons(const wchar_t* path, bool pilot_portraits);
bool MenuIconsLoaded();
void FindMenuIcons(mw4d3d11::GpuTexture* t, const void* pixels, UINT pitch, UINT width, UINT height,
                   LONG offset_x = 0, LONG offset_y = 0);
ID3D11ShaderResourceView* MenuIcon(ID3D11Device* device, const mw4d3d11::GpuTexture& t, RECT* area, UINT* rows);
unsigned long long HdKey(const BYTE* bgra, int width, int height, int pitch);
// The game wrote |rect| of mip |level| of |t| (BGRA, rect-sized, tightly packed).
void OnUpload(mw4d3d11::GpuTexture* t, UINT level, const RECT& rect, const BYTE* bgra, int bpp);
// The game changed |level| of |t| some other way (fill, Lock).
void OnChanged(mw4d3d11::GpuTexture* t, UINT level);
void OnRelease(mw4d3d11::GpuTexture* t);
// The view to sample for |t|; *hd tells whether it is the upscaled copy.
ID3D11ShaderResourceView* Pick(const mw4d3d11::GpuTexture* t, bool* hd);
// True while the upscaled mode is shown (a pack is loaded and the switch is
// on): the draw path then also filters anisotropically.
bool Enhanced();
// A per-pixel-lit draw uses |t|: its normal map (a plain pack file's) is
// looked for once; one missing is logged ("lit without a normal map").
void WantNormal(mw4d3d11::GpuTexture* t);
// [debug] tex_dump: |t| is the 'Mech shadow mask (its draws are logged).
bool Traced(const mw4d3d11::GpuTexture* t);
bool Tracing();  // [debug] tex_dump is on
// [graphics] hd_terrain_lod_bias: mip bias for composited terrain tiles in the
// upscaled mode (their fine detail fades out with distance).
float TerrainLodBias();
// [graphics] antialias (issue #71): samples per pixel for missions while the
// enhanced look is shown (Ctrl+F10); 0 or 1 = off (the original picture).
unsigned Antialias();
// [debug] light_fit (issue #71 experiment): fit the game's sun from the
// vertex lighting of mission draws and log it (no change to the picture).
bool LightFit();
// [debug] tex_dump: writes |t|'s level 0 among the dumps (5ba9<tag>.bmp).
void Snapshot(mw4d3d11::GpuTexture* t, unsigned tag);
bool PackLoaded();
void LogSelection();
}  // namespace mw4hdtex

// effects.cpp: new shader effects (issue #71), switched with Ctrl+F10, and
// the game's own lighting (per-pixel lighting groundwork).
namespace mw4fx {
void Start();
// One switch for all configured enhancements, including texture-only installs.
bool Remastered();
// [graphics] shadow_size: local shadow map edge in texels (default 3072).
int LocalShadowSize();
// [debug] light_log: the game's lighting is logged (read only).
bool LightLog();
// Per-pixel lighting is drawn now ([graphics] lighting, effects on).
bool Lighting();
// The light of the frame being drawn, as the per-pixel lighting uses it:
// the direction to the sun in view space, the sun's colour, its fraction in
// the game's terrain shadow and the ambient colour (already re-balanced by
// [graphics] lighting_strength). False when none was captured.
struct FrameLight {
    float to_sun[3];
    float up[3];  // world +Y in view space
    float east[3];  // world +X, stable basis for a vertical sun
    float origin[3];  // world origin in view space, for shadow texel snapping
    float sun[3];
    float shadow;
    float ambient[3];
    // The game's projection in pixels: view x = (px - cx) * w / fx, y =
    // (py - cy) * w / fy (w the view depth), the space the normals are in.
    float fx, fy, cx, cy;
    // The game's terrain shadow map per pixel (the sun's MLRLookUpLight):
    // u = (shm[0] - world x) * shm[2], v = (shm[1] - world z) * shm[3];
    // world x / z from view space by v2w (rows 0 and 2 of view-to-world);
    // cell = one shadow cell in world units. shm_on: a map is uploaded.
    float shm[4];
    float v2w[2][4];
    float cell;
    bool shm_on;
};
bool GetFrameLight(FrameLight* out);
// Current-frame inset projection for sampling the main view's shadow maps.
bool GetInsetCamera(const RECT& bounds, FrameLight* out);
// Draw time: keeps a vertex's normal (in its specular colour) only where
// its colour is what the game's lighting gives for that normal; the others
// get white (no normal). Returns the normals kept.
DWORD CheckNormals(BYTE* vertices, UINT stride, UINT diffuse_at, UINT spec_at, DWORD count, bool* projected);
// Marked vertices (diffuse alpha 0x80..0xFE: given a normal) in a draw that
// keeps the game's light get the game's alpha back.
bool AnyMarked(const BYTE* vertices, UINT stride, UINT diffuse_at, UINT spec_at, DWORD count);
bool UnmarkVertices(BYTE* vertices, UINT stride, UINT diffuse_at, UINT spec_at, DWORD count);
// The point lights of the frame (explosions, weapon fire) in view space,
// as the game lights a vertex with one (MLRPointLight::LightVertex):
// colour * (1 inside |inner|, (outer - d) * k up to |outer|) * max(0, n . l).
struct PointLight {
    float pos[3];
    float outer;
    float color[3];  // colour * intensity
    float inner;
    float k;
    const void* id;
    float axis[3];  // cone direction, or glow radius and fade for a sprite source
    float cutoff;   // cone cosine, -1 omnidirectional, -2 reactor blast, -3 fire
    bool projector; // the game already draws the projected image on terrain
};
constexpr int kMaxPointLights = 8;
constexpr int kMaxLocalLights = kMaxPointLights + 4;
int GetPointLights(PointLight* out, bool ground);
// Lights in the same view as FrameCasters, including native projectors.
int ShadowLights(const PointLight** out);
// Scene lighting and shadows are suppressed in diagnostic views.
bool SceneLighting();
float TerrainRelief();  // lighting_strength on remastered terrain
// Last complete main-camera geometry. Each vertex supplies either a mesh position
// (w = 0) and mesh-to-view rows, or the clipped GameOS XYZRHW fallback.
struct CasterVertex { float pos[4], view[3][4]; };
struct Casters {
    const CasterVertex* vertices;
    const UINT* indices;
    UINT vertex_count, index_count;
};
Casters FrameCasters(FrameLight* camera);
// Other opaque lit meshes (including buildings) cast into searchlights only.
Casters FrameStructures();
bool IdentifyCasters(const BYTE* vertices, UINT stride, DWORD count, bool structure);
// [graphics] lighting_relief: strength of the skins' normal maps (0 off;
// negative turns them over).
float Relief();
float Specular();
// The terrain shadow map texture (R8, 1 = in the sun), or null.
ID3D11ShaderResourceView* ShadowMapView();
void ShadowMapSize(UINT* width, UINT* height);
// [debug] light_view (0 the lighting itself).
int DebugView();
// Mission draws: the specular colours of |count| vertices |stride| apart.
void NoteVertices(const DWORD* specular, UINT stride, DWORD count);
// Once per presented frame: the switch hotkey and its badge.
void OnPresent(mw4d3d11::GpuTexture* frame, const RECT& area);
}  // namespace mw4fx
