// New shader effects (issue #71) and the game's lighting (per-pixel lighting
// groundwork). Part of the ddraw proxy; Direct3D 11 backend only.
//
// The switch: every effect that makes the game look different from the
// original is drawn only while it is switched on with [graphics]
// effects_key (default Ctrl+F10). Switched off, the picture is the game's
// own. Since 3.0.0 (owner 2026-12-11) it is the one switch of the whole new
// look: the upscaled textures follow it too, unless [graphics]
// hd_textures_key gives them a key of their own. A square in the top-left
// corner shows the state for a moment: green = the new look, grey = the
// original (amber, next to the textures' square, when they have their own
// key).
//
// The game's lighting: the MidLevelRenderer lights the vertices of its lit
// meshes itself (MLR_I_L_*: the same renderer as MechCommander 2) and hands
// Direct3D pre-lit screen-space vertices, so the normals and lights never
// reach the renderer. Each lit mesh class has a Lighting method (vtable slot
// 14) that, per vertex, adds every light's contribution
// (MLRInfiniteLight::LightVertex: colour * intensity * max(0, -dir . normal)
// with the normal and the light's direction in the mesh's own space) and
// multiplies by the vertex colour. The classes are found by their RTTI names
// in the unpacked image; the slot is checked to hold the expected code
// before anything is touched.
//
// [debug] light_log=1 wraps that method read-only: the game's own lighting
// runs unchanged, and every five seconds in a mission the log shows the
// lights (type, colour, intensity, world direction), how the meshes are lit
// (per vertex from normals, or once per mesh), their vertex colours and
// normals, and what the specular colour of the vertices Direct3D receives
// holds (the slot the normals would travel in: the game never enables
// specular, only its alpha carries the fog).
#include "d3d11_backend.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <iterator>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mw4fx {
namespace {

using mw4ddraw::Log;

bool g_init = false;
bool g_any = false;      // an effect is configured ([graphics] lighting, ...)
bool g_shown = true;     // effects drawn (the hotkey flips it)
bool g_lighting = false; // [graphics] lighting: per-pixel lighting (in progress)
bool g_light_log = false;
bool g_light_tint = false; // [debug] light_tint
bool g_light_views = false; // [debug] light_views: Ctrl+Shift+F9 cycles diagnostic views
int g_debug_view = 0;
long g_resid_meshes = 0, g_resid_failed = 0;  // the other light's runs (ComputeResiduals)
bool g_f9_down = false;
bool g_comparison = true;  // Ctrl+F9, remembered across Ctrl+F10 switches
float g_strength = 0.6f;    // [graphics] lighting_strength
float g_relief = 1.0f;      // [graphics] lighting_relief
float g_specular = 1.0f;    // [graphics] lighting_specular
float g_view = 1.0f;        // [graphics] view_distance: far clip and fog x this with effects on (shelved, #174: off)
// The game's viewport mapping (clip / w -> pixels), read from a transform's
// code: x = cx * scale_x + offset_x, y likewise.
const float* g_vp[4] = {};  // scale x, offset x, scale y, offset y
FrameLight g_frame{};       // the light of the frame being drawn
bool g_frame_valid = false;
long g_lit_meshes = 0, g_lit_vertices = 0, g_lit_mismatch = 0, g_lit_mismatch_total = 0;
long g_checked = 0, g_rejected = 0;  // vertices checked at draw time, normals refused
long g_other_light = 0;  // of those, lit noticeably by lights the shading does not model
// The diffuse alpha of a vertex given a normal: 0x80 + the terrain shadow
// (0 in shadow .. 126 in the sun), where the game had 0xFF.
constexpr DWORD kMarkBase = 0x80;
constexpr DWORD kMarkTop = 0xFE;
bool Marked(DWORD argb) { return (argb >> 24) >= kMarkBase && (argb >> 24) <= kMarkTop; }
// A marked vertex of ours also carries a normal in its specular RGB (at
// most unit length, shorter where clipping blended two); the game's own
// translucent colours share the mark's alpha range (the pause menu's blue
// veil, alpha 0x80..0xFE, went opaque: owner 2026-12-11), and their
// specular is black or white (1.73 long) instead.
bool Ours(DWORD argb, DWORD spec) {
    if (!Marked(argb)) {
        return false;
    }
    const float x = ((spec >> 16) & 255) / 127.5f - 1.0f;
    const float y = ((spec >> 8) & 255) / 127.5f - 1.0f;
    const float z = (spec & 255) / 127.5f - 1.0f;
    return x * x + y * y + z * z < 1.3f * 1.3f;
}
constexpr float kCosSlack = 0.02f;
constexpr float kResidualFloor = 0.04f;  // "other light" below this is dropped  // the cosine's error from an 8-bit normal (and interpolation)
constexpr int kTrialCalls = 4;  // transforms watched before a lit class is trusted
bool g_automation = false;
UINT g_vk = VK_F10;
bool g_need_ctrl = true;
bool g_key_down = false;
DWORD g_badge_until = 0;

std::wstring GameDir() {
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return L"";
    }
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash) {
        slash[1] = L'\0';
    }
    return path;
}

// "ctrl+f10" -> VK_F10 with Ctrl.
void ParseKey(const wchar_t* text, UINT* vk, bool* ctrl) {
    wchar_t key[64] = {};
    wcsncpy_s(key, text, _TRUNCATE);
    _wcslwr_s(key);
    *ctrl = wcsstr(key, L"ctrl+") != nullptr;
    const wchar_t* f = wcsrchr(key, L'f');
    if (f && f[1] >= L'1' && f[1] <= L'9') {
        const int n = _wtoi(f + 1);
        if (n >= 1 && n <= 24) {
            *vk = VK_F1 + n - 1;
        }
    }
}

void InstallLighting();
void ResetWritten();

void Init() {
    if (g_init) {
        return;
    }
    g_init = true;
    const std::wstring ini = GameDir() + L"mw4hook.ini";
    g_lighting = GetPrivateProfileIntW(L"graphics", L"lighting", 0, ini.c_str()) != 0;
    g_light_log = GetPrivateProfileIntW(L"debug", L"light_log", 0, ini.c_str()) != 0;
    g_light_tint = GetPrivateProfileIntW(L"debug", L"light_tint", 0, ini.c_str()) != 0;
    g_light_views = GetPrivateProfileIntW(L"debug", L"light_views", 0, ini.c_str()) != 0;
    {
        wchar_t text[32] = {};
        GetPrivateProfileStringW(L"graphics", L"lighting_strength", L"0.6", text, 32, ini.c_str());
        const float v = static_cast<float>(_wtof(text));
        g_strength = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
        GetPrivateProfileStringW(L"graphics", L"view_distance", L"1", text, 32, ini.c_str());
        const float vd = static_cast<float>(_wtof(text));
        g_view = vd < 1.0f ? 1.0f : vd > 100.0f ? 100.0f : vd;
        GetPrivateProfileStringW(L"graphics", L"lighting_relief", L"1", text, 32, ini.c_str());
        const float r = static_cast<float>(_wtof(text));
        g_relief = r < -4.0f ? -4.0f : r > 4.0f ? 4.0f : r;
        GetPrivateProfileStringW(L"graphics", L"lighting_specular", L"1", text, 32, ini.c_str());
        const float spec = static_cast<float>(_wtof(text));
        g_specular = spec > 0.0f ? min(spec, 2.0f) : 0.0f;
        g_comparison = GetPrivateProfileIntW(L"graphics", L"comparison_shown", 1, ini.c_str()) != 0;
    }
    g_automation = GetPrivateProfileIntW(L"debug", L"automation", 0, ini.c_str()) != 0;
    g_any = g_lighting || GetPrivateProfileIntW(L"graphics", L"view_distance", 1, ini.c_str()) > 1;
    g_shown = GetPrivateProfileIntW(L"graphics", L"effects_shown", 1, ini.c_str()) != 0;
    wchar_t key[64] = {};
    GetPrivateProfileStringW(L"graphics", L"effects_key", L"ctrl+f10", key, 64, ini.c_str());
    ParseKey(key, &g_vk, &g_need_ctrl);
    if (g_any || g_light_log) {
        Log("effects: lighting %d, shown %d, key %ls%s\n", g_lighting ? 1 : 0, g_shown ? 1 : 0, key,
            g_light_log ? ", logging the game's lighting" : "");
    }
    if (g_light_log || g_light_tint || g_lighting || g_view > 1.0f) {
        InstallLighting();
    }
}

// ---------------------------------------------------------------------------
// The game's lit meshes (MidLevelRenderer::MLR_I_L_*).
// ---------------------------------------------------------------------------

constexpr int kLightingSlot = 14;  // MLRPrimitiveBase::Lighting(lights, count, ...)
constexpr int kTypeSlot = 3;       // MLRLight::GetLightType()

// Light types (MLRLight::GetLightType).
const char* const kTypeNames[] = {"ambient", "infinite", "infinite+falloff", "point",
                                  "spot",    "lookup",   "projector",        "shadow"};

struct LitClass {
    const char* name;
    void** vtable = nullptr;
    void* original = nullptr;
    int colors = 0;   // offset of the vertex colours (DynamicArray<DWORD>: data, length)
    int normals = 0;  // offset of the normals (DynamicArray<Vector3D>: data, length)
    int actual = 0;   // offset of the pointer to the colours drawn (the lit ones after Lighting)
    long calls = 0;
    bool plain = false;     // writes 32-byte vertices only (per-pixel lighting handles it)
    int trust = 0;          // transforms checked (kTrialCalls: trusted; -1: left alone)
    void* clip = nullptr;   // the original TransformAndClip / TransformNoClip
    void* noclip = nullptr;
};

LitClass g_classes[] = {
    {"MLR_I_L_PMesh"},    {"MLR_I_L_TMesh"},     {"MLR_I_L_DT_PMesh"},
    {"MLR_I_L_DT_TMesh"}, {"MLR_I_L_DeT_PMesh"}, {"MLR_I_L_DeT_TMesh"},
};
// The TMesh classes with a detail texture also write 40-byte vertices.
const bool kPlain[] = {true, true, true, false, true, false};
constexpr int kClassCount = sizeof(g_classes) / sizeof(g_classes[0]);

// Mesh fields shared by every class (MLRPrimitiveBase / MLRIndexedPrimitiveBase).
constexpr int kCoords = 0x14;      // DynamicArray<Point3D>: data, length (the vertex count)
constexpr int kState = 0x24;       // MLRState: render state, process state
constexpr DWORD kLightModes = 0x3E0;
constexpr DWORD kVertexLighting = 0x100;  // per vertex, from the normals
constexpr DWORD kAllLights = 0x10;         // every light (else the ambient light only)

// Light fields (MLRLight).
constexpr int kIntensity = 0x08;
constexpr int kColor = 0x0C;        // RGB float
constexpr int kLightToWorld = 0x18; // LinearMatrix4D, 3 rows of 4
constexpr int kLightMask = 0x78;    // the lighting modes the light takes part in

// --- Per-period statistics ([debug] light_log) -------------------------------

struct LightSeen {
    int type;
    float intensity;
    float color[3];
    float dir[3];  // world direction (the light's z axis)
};

struct Stats {
    long meshes = 0;
    long by_mode[4] = {};  // 0 none, 1 vertex lighting all lights, 2 vertex ambient-only, 3 other
    // By the exact lighting bits (process state & 0x3F0): meshes, vertices.
    long mode_meshes[64] = {};
    long mode_vertices[64] = {};
    long vertices = 0;     // of the meshes lit per vertex
    long white = 0;        // their vertex colours: 0xFFFFFFFF
    long grey = 0;         // r = g = b, not white
    long coloured = 0;
    double normal_len = 0;
    long normals = 0;
    long bad_normals = 0;  // length off by more than 5 %
    long no_normals = 0;   // meshes without a normals array
    long light_counts[8] = {};
    long lists = 0;
    LightSeen lights[8];
    int light_count = 0;
    DWORD sample_colors[6] = {};
    int samples = 0;
    // Vertices received by Direct3D in missions: their specular colour.
    long spec_vertices = 0;
    long spec_white = 0;   // RGB 0xFFFFFF
    long spec_black = 0;   // RGB 0x000000
    long spec_other = 0;
    DWORD spec_sample[4] = {};
    int spec_samples = 0;
};
Stats g_stats;
DWORD g_period_start = 0;

void NoteLight(const BYTE* light, int type) {
    LightSeen seen{};
    seen.type = type;
    seen.intensity = *reinterpret_cast<const float*>(light + kIntensity);
    memcpy(seen.color, light + kColor, sizeof(seen.color));
    const float* m = reinterpret_cast<const float*>(light + kLightToWorld);
    seen.dir[0] = m[2];
    seen.dir[1] = m[6];
    seen.dir[2] = m[10];
    for (int i = 0; i < g_stats.light_count; ++i) {
        const LightSeen& o = g_stats.lights[i];
        if (o.type == seen.type && fabsf(o.intensity - seen.intensity) < 1e-3f &&
            fabsf(o.color[0] - seen.color[0]) < 1e-3f && fabsf(o.dir[0] - seen.dir[0]) < 1e-3f &&
            fabsf(o.dir[1] - seen.dir[1]) < 1e-3f && fabsf(o.dir[2] - seen.dir[2]) < 1e-3f) {
            return;
        }
    }
    if (g_stats.light_count < 8) {
        g_stats.lights[g_stats.light_count++] = seen;
    }
}

void FlushStats() {
    const Stats& s = g_stats;
    Log("light: %.0f s: %ld lit meshes (per vertex: %ld all lights, %ld ambient only; %ld once per "
        "mesh / other; %ld unlit), %ld without normals\n",
        (GetTickCount() - g_period_start) / 1000.0, s.meshes, s.by_mode[1], s.by_mode[2], s.by_mode[3],
        s.by_mode[0], s.no_normals);
    {
        char text[512] = {};
        size_t at = 0;
        for (int m = 0; m < 64; ++m) {
            if (s.mode_meshes[m]) {
                at += _snprintf_s(text + at, sizeof(text) - at, _TRUNCATE, " %03X: %ld (%ld v)",
                                  m << 4, s.mode_meshes[m], s.mode_vertices[m] / s.mode_meshes[m]);
            }
        }
        Log("light:   by mode (meshes, mean vertices):%s\n", text);
    }
    if (s.vertices) {
        Log("light:   %ld vertices lit per vertex: colours %ld white, %ld grey, %ld coloured; normals "
            "%ld, mean length %.3f, %ld off by > 5%%\n",
            s.vertices, s.white, s.grey, s.coloured, s.normals,
            s.normals ? s.normal_len / s.normals : 0.0, s.bad_normals);
    }
    if (s.samples) {
        char text[128] = {};
        size_t at = 0;
        for (int i = 0; i < s.samples; ++i) {
            at += _snprintf_s(text + at, sizeof(text) - at, _TRUNCATE, " %08lX", s.sample_colors[i]);
        }
        Log("light:   vertex colours seen (not white):%s\n", text);
    }
    if (s.lists) {
        char text[160] = {};
        size_t at = 0;
        for (int t = 0; t < 8; ++t) {
            if (s.light_counts[t]) {
                at += _snprintf_s(text + at, sizeof(text) - at, _TRUNCATE, " %s %.2f", kTypeNames[t],
                                  static_cast<double>(s.light_counts[t]) / s.lists);
            }
        }
        Log("light:   lights per mesh:%s\n", text);
    }
    for (int i = 0; i < s.light_count; ++i) {
        const LightSeen& l = s.lights[i];
        const double elevation =
            asin(fmax(-1.0, fmin(1.0, -static_cast<double>(l.dir[1])))) * 57.29578;
        Log("light:   %s: colour %.3f %.3f %.3f x %.3f, direction %.3f %.3f %.3f (sun height %.1f "
            "deg if y is up)\n",
            kTypeNames[l.type & 7], l.color[0], l.color[1], l.color[2], l.intensity, l.dir[0],
            l.dir[1], l.dir[2], elevation);
    }
    if (g_lighting) {
        Log("light:   per pixel: %ld meshes, %ld vertices given normals, %ld transforms differed; "
            "classes:%s%s%s%s%s%s\n",
            g_lit_meshes, g_lit_vertices, g_lit_mismatch,
            g_classes[0].trust == kTrialCalls ? " PMesh" : "",
            g_classes[1].trust == kTrialCalls ? " TMesh" : "",
            g_classes[2].trust == kTrialCalls ? " DT_PMesh" : "",
            g_classes[3].calls ? " (DT_TMesh lit, not handled)" : "",
            g_classes[4].trust == kTrialCalls ? " DeT_PMesh" : "",
            g_classes[5].calls ? " (DeT_TMesh lit, not handled)" : "");
        Log("light:   at draw time: %ld marked vertices, %ld with a bad normal, %ld also lit by "
            "other lights (worked out at the vertices of %ld meshes, %ld failed)\n", g_checked, g_rejected,
            g_other_light, g_resid_meshes, g_resid_failed);
        g_lit_meshes = g_lit_vertices = g_lit_mismatch = g_checked = g_rejected = g_other_light = 0;
        g_resid_meshes = g_resid_failed = 0;
        if (g_frame_valid) {
            FrameLight f;
            GetFrameLight(&f);
            Log("light:   frame light: to sun %.2f %.2f %.2f, sun %.3f %.3f %.3f (shadow x%.2f), "
                "ambient %.3f %.3f %.3f (strength %.2f)\n",
                f.to_sun[0], f.to_sun[1], f.to_sun[2], f.sun[0], f.sun[1], f.sun[2], f.shadow,
                f.ambient[0], f.ambient[1], f.ambient[2], g_strength);
        }
    }
    if (s.spec_vertices) {
        char text[96] = {};
        size_t at = 0;
        for (int i = 0; i < s.spec_samples; ++i) {
            at += _snprintf_s(text + at, sizeof(text) - at, _TRUNCATE, " %08lX", s.spec_sample[i]);
        }
        Log("light:   Direct3D vertices: %ld, specular RGB white %ld, black %ld, other %ld%s%s\n",
            s.spec_vertices, s.spec_white, s.spec_black, s.spec_other, s.spec_samples ? ":" : "",
            text);
    }
}

void Account(BYTE* mesh, BYTE** lights, int count, const LitClass& c) {
    const DWORD now = GetTickCount();
    if (!g_period_start) {
        g_period_start = now;
    }
    if (now - g_period_start >= 5000) {
        if (g_stats.meshes) {
            FlushStats();
        }
        g_stats = Stats{};
        g_period_start = now;
    }
    Stats& s = g_stats;
    ++s.meshes;
    const DWORD mode = *reinterpret_cast<DWORD*>(mesh + kState + 4);
    const DWORD lighting = mode & kLightModes;
    const BYTE* normals = *reinterpret_cast<BYTE**>(mesh + c.normals);
    const long normal_count = *reinterpret_cast<long*>(mesh + c.normals + 4);
    int kind = 3;
    if (lighting == 0) {
        kind = 0;
    } else if ((lighting & 0x20) && (lighting & kVertexLighting)) {
        kind = (mode & kAllLights) ? 1 : 2;
    }
    ++s.by_mode[kind];
    {
        const int m = (mode & 0x3F0) >> 4;
        ++s.mode_meshes[m];
        s.mode_vertices[m] += *reinterpret_cast<long*>(mesh + kCoords + 4);
    }
    if (!normals || normal_count <= 0) {
        ++s.no_normals;
    }
    if (count > 0 && lights) {
        ++s.lists;
        for (int i = 0; i < count && i < 16; ++i) {
            BYTE* light = lights[i];
            if (!light) {
                continue;
            }
            void** vt = *reinterpret_cast<void***>(light);
            const int type = reinterpret_cast<int(__thiscall*)(void*)>(vt[kTypeSlot])(light);
            ++s.light_counts[type & 7];
            NoteLight(light, type);
        }
    }
    if (kind != 1 && kind != 2) {
        return;
    }
    const long vertices = *reinterpret_cast<long*>(mesh + kCoords + 4);
    const DWORD* colors = *reinterpret_cast<DWORD**>(mesh + c.colors);
    const long color_count = *reinterpret_cast<long*>(mesh + c.colors + 4);
    s.vertices += vertices;
    for (long i = 0; colors && i < color_count && i < vertices; ++i) {
        const DWORD v = colors[i];
        const BYTE r = (v >> 16) & 255, g = (v >> 8) & 255, b = v & 255;
        if (v == 0xFFFFFFFF) {
            ++s.white;
        } else {
            if (r == g && g == b) {
                ++s.grey;
            } else {
                ++s.coloured;
            }
            bool known = false;
            for (int k = 0; k < s.samples; ++k) {
                known = known || s.sample_colors[k] == v;
            }
            if (!known && s.samples < 6) {
                s.sample_colors[s.samples++] = v;
            }
        }
    }
    const float* n = reinterpret_cast<const float*>(normals);
    for (long i = 0; n && i < normal_count && i < vertices; ++i, n += 3) {
        const double len = sqrt(static_cast<double>(n[0]) * n[0] + n[1] * n[1] + n[2] * n[2]);
        s.normal_len += len;
        ++s.normals;
        if (fabs(len - 1.0) > 0.05) {
            ++s.bad_normals;
        }
    }
}

// [debug] light_tint (with Ctrl+F10 on): the lit colours the game just
// computed are tinted by how they were lit: red = per vertex from the
// normals, blue = one colour per mesh. Only the shared lit-colour array the
// Lighting method fills is touched (never the mesh's own colours).
void Tint(BYTE* mesh, const LitClass& c) {
    const DWORD mode = *reinterpret_cast<DWORD*>(mesh + kState + 4);
    if (!(mode & 0x20)) {
        return;
    }
    BYTE* actual = *reinterpret_cast<BYTE**>(mesh + c.actual);
    if (!actual || actual == mesh + c.colors) {
        return;
    }
    DWORD* data = *reinterpret_cast<DWORD**>(actual);
    const long len = *reinterpret_cast<long*>(actual + 4);
    const long vertices = *reinterpret_cast<long*>(mesh + kCoords + 4);
    const bool per_vertex = (mode & kVertexLighting) != 0;
    for (long i = 0; data && i < len && i < vertices; ++i) {
        const DWORD v = data[i];
        DWORD m = (v >> 16) & 255;
        m = max(m, (v >> 8) & 255);
        m = max(m, v & 255);
        const DWORD low = m * 35 / 100;
        data[i] = (v & 0xFF000000) | (per_vertex ? (m << 16 | low << 8 | low) : (low << 16 | low << 8 | m));
    }
}

// --- Per-pixel lighting ([graphics] lighting) --------------------------------
//
// The game's vertex colours are kept; the normals travel beside them. Each
// vertex's specular colour (never shown: the game leaves SPECULARENABLE off
// and only its alpha carries the fog) gets the vertex's normal in view
// space, scaled to length 0.5 in the game's terrain shadow and 1 in the sun.
// The way there is the game's own transform: right after a mesh is lit, its
// transform (vtable slot 25 with clipping, 26 without) runs once with the
// colours drawn pointed at the encoded normals, the colours it writes (also
// those it interpolates for clipped edges) are kept, the mesh and the vertex
// pool are put back as they were, and the transform runs again as the game
// asked. Both runs write the same vertices; the kept values go into their
// specular RGB. At the end of the frame those are reset to white, so a later
// mesh reusing the pool cannot pick up a stale normal.
//
// Only classes writing plain 32-byte vertices are handled (PMesh, TMesh,
// DT_PMesh, DeT_PMesh); each is first watched (read only) until the vertex
// pool argument is seen to be the one its vertices go into.

constexpr int kClipSlot = 25;       // TransformAndClip(matrix, clipping, pool, ...): 6 arguments
constexpr int kNoClipSlot = 26;     // TransformNoClip(matrix, pool, ...): 5 arguments
constexpr int kVertexDataSlot = 4;  // MLRLight::LightVertex(const MLRVertexData&)
constexpr int kGosVertices = 0x44;  // GOSVertex* (32 bytes: xyzw, argb +0x10, frgb +0x14, uv)
constexpr int kGosCount = 0x0A;     // WORD
constexpr int kGosIndices = 0x50;   // WORD* into the pool's indices
constexpr int kGosIndexCount = 0x54;  // WORD
constexpr int kPoolBytes = 0x4C;    // GOSVertexPool fields the transforms use

struct Pending {
    bool shadows_only = false;
    BYTE* mesh = nullptr;
    float dir[3] = {};  // the sun's direction in the mesh's space
    float l2w[12] = {};  // the sun's light-to-world and light-to-mesh (3 rows of 4)
    float l2s[12] = {};
    float sun[3] = {};  // colour * intensity
    float shadow = 1;   // intensity in the terrain shadow / in the sun
    float ambient[3] = {};
    std::vector<float> vis;  // per vertex: 1 in the sun, 0 in the terrain shadow
    struct Point {
        const BYTE* light;
        float pos[3];  // in the world
        float color[3];
        float inner, outer, k;
        float axis[3], cutoff;
        bool projector;
        bool selected;
    };
    std::vector<Point> points;
    bool main_camera;
    bool projected_shadow;
    float view[3][4];
    bool other = false;  // lit by a light besides the sun and the ambient (its residual is kept)
};
Pending g_pending;

// The frame's point lights (view space), gathered as meshes are prepared.
PointLight g_points[kMaxLocalLights];
PointLight g_complete_points[kMaxLocalLights];
int g_complete_count = 0;
int g_point_count = 0;
int g_cone_count = 0;
unsigned g_points_frame = 0;
bool g_point_logged = false;

struct DwordArray {  // as the game's DynamicArray<DWORD>
    DWORD* data;
    long length;
};
DwordArray g_encoded_array;
std::vector<DWORD> g_encoded;
std::vector<DWORD> g_carried;
std::vector<DWORD> g_resid_carried;  // the other light's run (ResidKey below)
std::vector<std::pair<BYTE*, WORD>> g_written;  // vertices given a normal this frame


struct VertexData {  // MLRVertexData
    const float* point;
    float* color;
    const float* normal;
};

// The terrain shadow of each mesh placement, eased over time.
struct ShadowHistory {
    float pos[3];
    DWORD tick;
    unsigned frame;
    std::vector<float> vis;
};
unsigned g_frame_id = 0;  // presented frames (OnPresent)
unsigned g_lit_camera_frame = ~0u;
std::unordered_map<BYTE*, std::vector<ShadowHistory>> g_shadow_history;
DWORD g_history_swept = 0;

void Smooth(BYTE* mesh, float x, float y, float z, std::vector<float>* vis) {
    const DWORD now = GetTickCount();
    if (now - g_history_swept > 10000) {
        g_history_swept = now;
        for (auto it = g_shadow_history.begin(); it != g_shadow_history.end();) {
            auto& list = it->second;
            for (size_t i = 0; i < list.size();) {
                if (now - list[i].tick > 5000) {
                    list.erase(list.begin() + i);
                } else {
                    ++i;
                }
            }
            it = list.empty() ? g_shadow_history.erase(it) : std::next(it);
        }
    }
    auto& list = g_shadow_history[mesh];
    ShadowHistory* best = nullptr;
    float best_d = 64.0f;  // the same placement: moved less than 8 units since
    for (ShadowHistory& h : list) {
        const float dx = h.pos[0] - x, dy = h.pos[1] - y, dz = h.pos[2] - z;
        const float d = dx * dx + dy * dy + dz * dz;
        if (h.vis.size() == vis->size() && d < best_d && h.frame != g_frame_id) {
            best = &h;
            best_d = d;
        }
    }
    if (!best) {
        if (list.size() >= 16) {
            list.erase(list.begin());
        }
        list.push_back(ShadowHistory{{x, y, z}, now, g_frame_id, *vis});
        return;
    }
    const float dt = static_cast<float>(now - best->tick) / 1000.0f;
    const float a = 1.0f - expf(-dt / 0.25f);
    for (size_t i = 0; i < vis->size(); ++i) {
        best->vis[i] += ((*vis)[i] - best->vis[i]) * a;
        (*vis)[i] = best->vis[i];
    }
    best->pos[0] = x, best->pos[1] = y, best->pos[2] = z;
    best->tick = now;
    best->frame = g_frame_id;
}

// --- The terrain shadow map, per pixel (issue #173) ------------------------
//
// MLRLookUpLight (the sun) keeps a 1-bit shadow map: nx x nz tiles (+0x9C,
// +0xA0) of 256 x 256 cells, 32 bytes a row (+0xAC: the tiles' pointers,
// index nx * tile_z + tile_x), tile size +0x8C / +0x90, 1 / size +0x94 /
// +0x98, origin +0x80 / +0x88. LightVertex looks a world point up at vx =
// nx * size_x - x - origin_x (and z likewise): tile = floor(vx / size),
// cell = floor(the rest / size * 256), bit 0x80 >> (cell_x & 7); set = in
// the sun. The whole map goes to the GPU once (one byte a cell), so the
// shadow is looked up per pixel instead of per vertex.

struct ShadowMap {
    const BYTE* light = nullptr;
    const void* tiles = nullptr;
    int nx = 0, nz = 0;
    float size_x = 0, size_z = 0, scale_x = 0, scale_z = 0, org_x = 0, org_z = 0;
    UINT width = 0, height = 0;
    ID3D11ShaderResourceView* srv = nullptr;
    bool failed = false;
};
ShadowMap g_shm;

// Reads the tiles into |out| (width x height, one byte a cell); false if
// any memory was not readable.
bool CopyShadowTiles(BYTE* out, UINT width, const BYTE* const* tiles, int nx, int nz, long* lit) {
    __try {
        for (int tz = 0; tz < nz; ++tz) {
            for (int tx = 0; tx < nx; ++tx) {
                const BYTE* tile = tiles[nx * tz + tx];
                for (int bz = 0; bz < 256; ++bz) {
                    BYTE* row = out + static_cast<size_t>(tz * 256 + bz) * width + tx * 256;
                    for (int bx = 0; bx < 256; ++bx) {
                        const bool sun = !tile || (tile[bz * 32 + (bx >> 3)] & (0x80 >> (bx & 7)));
                        row[bx] = sun ? 255 : 0;
                        *lit += sun ? 1 : 0;
                    }
                }
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void NoteShadowMap(const BYTE* sun) {
    const void* tiles = *reinterpret_cast<void* const*>(sun + 0xAC);
    const int nx = *reinterpret_cast<const int*>(sun + 0x9C);
    const int nz = *reinterpret_cast<const int*>(sun + 0xA0);
    if (g_shm.light == sun && g_shm.tiles == tiles && g_shm.nx == nx && g_shm.nz == nz) {
        return;
    }
    if (g_shm.srv) {
        g_shm.srv->Release();  // a bound view keeps its own reference
    }
    g_shm = ShadowMap{};
    g_shm.light = sun;
    g_shm.tiles = tiles;
    g_shm.nx = nx;
    g_shm.nz = nz;
    g_shm.size_x = *reinterpret_cast<const float*>(sun + 0x8C);
    g_shm.size_z = *reinterpret_cast<const float*>(sun + 0x90);
    g_shm.scale_x = *reinterpret_cast<const float*>(sun + 0x94);
    g_shm.scale_z = *reinterpret_cast<const float*>(sun + 0x98);
    g_shm.org_x = *reinterpret_cast<const float*>(sun + 0x80);
    g_shm.org_z = *reinterpret_cast<const float*>(sun + 0x88);
    if (!tiles || nx <= 0 || nz <= 0 || nx * 256 > 16384 || nz * 256 > 16384 || !(g_shm.size_x > 0.0f) ||
        !(g_shm.size_z > 0.0f)) {
        g_shm.failed = true;
        Log("light: terrain shadow map %d x %d tiles not usable; the per-vertex shadow stays\n", nx, nz);
        return;
    }
    g_shm.width = static_cast<UINT>(nx) * 256;
    g_shm.height = static_cast<UINT>(nz) * 256;
    std::vector<BYTE> cells(static_cast<size_t>(g_shm.width) * g_shm.height);
    long lit = 0;
    if (!CopyShadowTiles(cells.data(), g_shm.width, static_cast<const BYTE* const*>(tiles), nx, nz, &lit)) {
        g_shm.failed = true;
        Log("light: terrain shadow map not readable; the per-vertex shadow stays\n");
        return;
    }
    ID3D11Device* device = mw4d3d11::RenderDevice();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = g_shm.width;
    desc.Height = g_shm.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{cells.data(), g_shm.width, 0};
    ID3D11Texture2D* tex = nullptr;
    if (!device || FAILED(device->CreateTexture2D(&desc, &init, &tex))) {
        g_shm.failed = true;
        return;
    }
    device->CreateShaderResourceView(tex, nullptr, &g_shm.srv);
    tex->Release();
    Log("light: terrain shadow map %d x %d tiles (%u x %u cells, %.2f a cell, origin %.1f %.1f), %.0f%% in "
        "the sun: drawn per pixel\n",
        nx, nz, g_shm.width, g_shm.height, g_shm.size_x / 256.0f, g_shm.org_x, g_shm.org_z,
        100.0 * lit / (static_cast<double>(g_shm.width) * g_shm.height));
}

// The retail spread setters (4816e0 / 42b750) cache radians, tangent
// and cosine together. Accept that layout only when all three agree.
// An unknown layout leaves the game's light in the vertex residual.
bool ReadCone(const BYTE* light, int type, Pending::Point* pt) {
    __try {
        const float* spread = reinterpret_cast<const float*>(light + (type == 4 ? 0x90 : 0xac));
        if (!(spread[0] > 0 && spread[0] < 1.571f && spread[2] >= 0 && spread[2] < 0.99999f &&
              fabsf(cosf(spread[0]) - spread[2]) < 0.002f &&
              fabsf(tanf(spread[0]) - spread[1]) < 0.002f * (1 + fabsf(spread[1])) &&
              pt->inner >= 0 && pt->outer > pt->inner && pt->outer < 100000 &&
              fabsf((pt->outer - pt->inner) * pt->k - 1) < 0.02f)) return false;
        const float* m = reinterpret_cast<const float*>(light + kLightToWorld);
        float len2 = 0;
        for (int j = 0; j < 3; ++j) {
            pt->axis[j] = m[4 * j + 2];
            len2 += pt->axis[j] * pt->axis[j];
        }
        if (!(fabsf(len2 - 1) < 0.01f)) return false;
        pt->cutoff = spread[2];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// After the game lit |mesh|: its sun, ambient and every vertex's terrain
// shadow, for the transform that follows.
void Capture(BYTE* mesh, BYTE** lights, int count, const LitClass& c) {
    g_pending.mesh = nullptr;
    const DWORD mode = *reinterpret_cast<DWORD*>(mesh + kState + 4);
    if (!c.plain || c.trust < 0 || !(mode & kAllLights) || count <= 0 || !lights) {
        return;
    }
    // Light amplification clears the mesh lighting bits but still supplies
    // the mission lights. Keep the game's amplified colours intact.
    g_pending.shadows_only = !(mode & kLightModes) && g_lit_camera_frame != g_frame_id && Comparison();
    if (!g_pending.shadows_only && (mode & (0x20 | kVertexLighting)) != (0x20 | kVertexLighting)) return;
    BYTE* sun = nullptr;
    int sun_type = 0;
    float ambient[3] = {};
    std::vector<Pending::Point>& points = g_pending.points;
    points.clear();
    g_pending.projected_shadow = false;
    int others = 0;  // lights besides the ambient and the sun
    for (int i = 0; i < count && i < 16; ++i) {
        BYTE* light = lights[i];
        if (!light) {
            continue;
        }
        const float intensity = *reinterpret_cast<float*>(light + kIntensity);
        // As the game's Lighting: a light counts for this mesh when it is on
        // and its mask shares the mesh's vertex lighting bit.
        const DWORD mask = *reinterpret_cast<DWORD*>(light + kLightMask);
        if (!(intensity > 0.0f) || !(mask & 0x20)) {
            continue;
        }
        void** vt = *reinterpret_cast<void***>(light);
        const int type = reinterpret_cast<int(__thiscall*)(void*)>(vt[kTypeSlot])(light);
        const float* color = reinterpret_cast<float*>(light + kColor);
        if (type == 7) g_pending.projected_shadow = true;
        if (type == 0) {
            for (int k = 0; k < 3; ++k) {
                ambient[k] += color[k] * intensity;
            }
        } else if ((type == 1 || type == 5) && !sun) {
            sun = light;
            sun_type = type;
        } else {
            ++others;
        }
        if (type == 3 || ((type == 4 || type == 6) && Comparison())) {
            // MLRPointLight: position = lightToShape's translation; falloff
            // 1 inside +0x80, (+0x84 - d) * +0x88 up to +0x84.
            Pending::Point pt{};
            pt.light = light;
            // Its position: lightToWorld's translation.
            pt.pos[0] = *reinterpret_cast<float*>(light + 0x24);
            pt.pos[1] = *reinterpret_cast<float*>(light + 0x34);
            pt.pos[2] = *reinterpret_cast<float*>(light + 0x44);
            // The projector's LightVertex (retail 42b7e0) takes RGB
            // directly. Its +08 varies with the camera (over 77 on
            // Eaton at night) and is not a brightness multiplier.
            pt.projector = type == 6;
            for (int k = 0; k < 3; ++k)
                pt.color[k] = pt.projector ? color[k] : color[k] * intensity;
            pt.inner = *reinterpret_cast<float*>(light + 0x80);
            pt.outer = *reinterpret_cast<float*>(light + 0x84);
            pt.k = *reinterpret_cast<float*>(light + 0x88);
            pt.cutoff = -1.0f;
            if (type != 3) {
                const bool valid = ReadCone(light, type, &pt);
                static bool logged[8][2] = {};
                if (!logged[type][valid]) {
                    logged[type][valid] = true;
                    Log("light: %s cone %s, cosine %.3f\n", kTypeNames[type],
                        valid ? "validated" : "unknown, keeping vertex light", pt.cutoff);
                }
                if (!valid) continue;
            }
            points.push_back(pt);
        }
    }
    const long vertices = *reinterpret_cast<long*>(mesh + kCoords + 4);
    const float* coords = *reinterpret_cast<float**>(mesh + kCoords);
    const float* normals = *reinterpret_cast<float**>(mesh + c.normals);
    const long normal_count = *reinterpret_cast<long*>(mesh + c.normals + 4);
    if (!sun || !coords || !normals || normal_count < vertices || vertices <= 0) {
        return;
    }
    Pending& p = g_pending;
    p.other = others > 0;
    const float intensity = *reinterpret_cast<float*>(sun + kIntensity);
    const float* color = reinterpret_cast<float*>(sun + kColor);
    for (int k = 0; k < 3; ++k) {
        p.sun[k] = color[k] * intensity;
        p.ambient[k] = ambient[k];
    }
    // The light's z axis in the mesh's space (lightToShape, as LightVertex reads it).
    p.dir[0] = *reinterpret_cast<float*>(sun + 0x50);
    p.dir[1] = *reinterpret_cast<float*>(sun + 0x60);
    p.dir[2] = *reinterpret_cast<float*>(sun + 0x70);
    memcpy(p.l2w, sun + kLightToWorld, sizeof(p.l2w));
    memcpy(p.l2s, sun + 0x48, sizeof(p.l2s));
    const float shadow_intensity = sun_type == 5 ? *reinterpret_cast<float*>(sun + 0xA8) : intensity;
    p.shadow = intensity > 1e-6f ? max(0.0f, min(1.0f, shadow_intensity / intensity)) : 1.0f;
    if (p.shadows_only) {
        p.mesh = mesh;
        return;
    }
    p.vis.assign(vertices, 1.0f);
    if (sun_type == 5) {
        __try {
            NoteShadowMap(sun);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_shm.failed = true;
        }
    }
    if (sun_type == 5 && fabsf(intensity - shadow_intensity) > 1e-6f) {
        // The game's own lookup: LightVertex with the normal facing the
        // light adds colour * (the intensity it picked for this point).
        const float facing[3] = {-p.dir[0], -p.dir[1], -p.dir[2]};
        const float sum = color[0] + color[1] + color[2];
        void** vt = *reinterpret_cast<void***>(sun);
        auto light_vertex = reinterpret_cast<void(__thiscall*)(void*, const VertexData*)>(vt[kVertexDataSlot]);
        // Soft edges: the map is one bit per cell (256 cells a terrain tile,
        // world x and z), so a single look-up switches a vertex between sun
        // and shadow as it moves. Four look-ups half a cell around the
        // point give 0, 1/4 .. 1. The world offsets in the mesh's space:
        // the light's mesh-to-world matrix (+0xB0, 3 rows of 4) transposed,
        // over its scale squared.
        const float* m = reinterpret_cast<const float*>(sun + 0xB0);
        const float cell_x = *reinterpret_cast<const float*>(sun + 0x8C) / 256.0f;
        const float cell_z = *reinterpret_cast<const float*>(sun + 0x90) / 256.0f;
        const float scale2 = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
        float offsets[4][3] = {};
        const int signs[4][2] = {{1, 1}, {1, -1}, {-1, 1}, {-1, -1}};
        const bool soft = scale2 > 1e-8f && cell_x > 0.0f && cell_z > 0.0f && cell_x < 1e4f && cell_z < 1e4f;
        for (int q = 0; q < 4 && soft; ++q) {
            const float dx = 0.5f * cell_x * signs[q][0], dz = 0.5f * cell_z * signs[q][1];
            for (int k = 0; k < 3; ++k) {
                offsets[q][k] = (dx * m[k] + dz * m[8 + k]) / scale2;
            }
        }
        for (long i = 0; i < vertices; ++i) {
            float lit = 0.0f;
            const int samples = soft ? 4 : 1;
            for (int q = 0; q < samples; ++q) {
                const float* c3 = coords + i * 3;
                const float point[3] = {c3[0] + offsets[q][0], c3[1] + offsets[q][1], c3[2] + offsets[q][2]};
                float rgba[4] = {0, 0, 0, 1};
                const VertexData vd = {point, rgba, facing};
                light_vertex(sun, &vd);
                const float picked = sum > 1e-6f ? (rgba[0] + rgba[1] + rgba[2]) / sum : intensity;
                lit += max(0.0f, min(1.0f, (picked - shadow_intensity) / (intensity - shadow_intensity)));
            }
            p.vis[i] = lit / samples;
        }
        // Over time: each vertex's shadow eases toward the new value (a
        // quarter second), so walking into shade darkens smoothly. Kept per
        // mesh and placement (a mesh can be drawn for several objects).
        Smooth(mesh, m[3], m[7], m[11], &p.vis);
    }
    p.mesh = mesh;
}

// The mesh-to-view rotation from the mesh-to-clip matrix (4 x 4, rows; clip
// w is the view depth): rows 0, 1 and 3 made orthonormal.
bool ViewRotation(const float* m, float r[3][3]) {
    float a[3] = {m[12], m[13], m[14]};
    float x[3] = {m[0], m[1], m[2]};
    float y[3] = {m[4], m[5], m[6]};
    auto dot = [](const float* u, const float* v) { return u[0] * v[0] + u[1] * v[1] + u[2] * v[2]; };
    auto norm = [&](float* u) {
        const float l = sqrtf(dot(u, u));
        if (!(l > 1e-12f)) {
            return false;
        }
        u[0] /= l, u[1] /= l, u[2] /= l;
        return true;
    };
    if (!norm(a)) {
        return false;
    }
    float d = dot(x, a);
    for (int k = 0; k < 3; ++k) x[k] -= d * a[k];
    if (!norm(x)) {
        return false;
    }
    d = dot(y, a);
    const float e = dot(y, x);
    for (int k = 0; k < 3; ++k) y[k] -= d * a[k] + e * x[k];
    if (!norm(y)) {
        return false;
    }
    memcpy(r[0], x, sizeof(x));
    memcpy(r[1], y, sizeof(y));
    memcpy(r[2], a, sizeof(a));
    return true;
}

BYTE ToByte(float v) {
    const float b = (v * 0.5f + 0.5f) * 255.0f + 0.5f;
    return static_cast<BYTE>(b < 0 ? 0 : b > 255 ? 255 : b);
}

void EncodeNormals(BYTE* mesh, const LitClass& c, const float* w2s, const float r[3][3]) {
    // mesh normal -> world (world-to-mesh transposed) -> view
    float nv[9];
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            // (view rotation x world-to-mesh transposed): world-to-mesh's
            // row k, column col is w2s[k * 4 + col], so its transpose takes
            // w2s[col * 4 + k] (2026-12-10: this read w2s[k * 4 + col], the
            // matrix itself, which turned a rotated mesh's normals the wrong
            // way: Styk's Biotech Research, the 'Mechs).
            nv[row * 3 + col] = r[row][0] * w2s[col * 4] + r[row][1] * w2s[col * 4 + 1] + r[row][2] * w2s[col * 4 + 2];
        }
    }
    const long vertices = static_cast<long>(g_pending.vis.size());
    const float* n = *reinterpret_cast<float**>(mesh + c.normals);
    g_encoded.resize(vertices);
    for (long i = 0; i < vertices; ++i, n += 3) {
        float v[3];
        for (int k = 0; k < 3; ++k) {
            v[k] = nv[k * 3] * n[0] + nv[k * 3 + 1] * n[1] + nv[k * 3 + 2] * n[2];
        }
        const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        const float s = l > 1e-6f ? 1.0f / l : 0.0f;
        const float vis = max(0.0f, min(1.0f, g_pending.vis[i]));
        g_encoded[i] = static_cast<DWORD>(vis * 255.0f + 0.5f) << 24 | static_cast<DWORD>(ToByte(v[0] * s)) << 16 |
                       static_cast<DWORD>(ToByte(v[1] * s)) << 8 | ToByte(v[2] * s);
    }
}

// 3 x 4 affine matrices (rows; column vectors).
bool InvertAffine(const float* m, float* out) {
    const float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
    const float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    const float det = a * A + b * B + c * C;
    if (!(fabsf(det) > 1e-20f)) {
        return false;
    }
    const float r = 1.0f / det;
    float inv[9] = {A * r, -(b * i - c * h) * r, (b * f - c * e) * r,
                    B * r, (a * i - c * g) * r,  -(a * f - c * d) * r,
                    C * r, -(a * h - b * g) * r, (a * e - b * d) * r};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            out[row * 4 + col] = inv[row * 3 + col];
        }
        out[row * 4 + 3] = -(inv[row * 3] * m[3] + inv[row * 3 + 1] * m[7] + inv[row * 3 + 2] * m[11]);
    }
    return true;
}

void MulAffine(const float* x, const float* y, float* out) {  // out = x * y
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) {
            float v = col == 3 ? x[row * 4 + 3] : 0.0f;
            for (int k = 0; k < 3; ++k) {
                v += x[row * 4 + k] * y[k * 4 + col];
            }
            out[row * 4 + col] = v;
        }
    }
}

bool g_scale_logged = false;

// The frame's camera is the main view's. Other cameras light meshes too
// (the HUD's target display draws its 'Mech through a small viewport of
// its own), and the game draws after it has lit the whole frame, so a
// camera kept from the last mesh lit made the main view's per-pixel
// position follow that other camera (owner's video 2026-12-10: the
// terrain shadow stayed put on screen while the view turned). A mesh
// sets the frame's camera only when its viewport is the frame's widest
// (the last frame's widest, as a mesh can come before the main view's).
unsigned g_cam_frame = ~0u;
float g_cam_cur = 0.0f, g_cam_prev = 0.0f;
FrameLight g_inset{};
unsigned g_inset_frame = ~0u;
float g_inset_width = 0;

bool MainCamera() {
    if (!g_vp[0]) {
        return true;
    }
    const float scale = fabsf(*g_vp[0]);
    if (g_cam_frame != g_frame_id) {
        if (g_cam_cur > 0.0f) {
            g_cam_prev = g_cam_cur;
        }
        g_cam_cur = 0.0f;
        g_cam_frame = g_frame_id;
    }
    g_cam_cur = max(g_cam_cur, scale);
    return scale >= 0.9f * max(g_cam_prev, g_cam_cur);
}

bool SetSunAxes(FrameLight& camera, const float r[3][3]) {
    // The light shines along its z axis (lightToWorld's column 2).
    const float dir[3] = {g_pending.l2w[2], g_pending.l2w[6], g_pending.l2w[10]};
    float to[3];
    for (int k = 0; k < 3; ++k)
        to[k] = -(r[k][0] * dir[0] + r[k][1] * dir[1] + r[k][2] * dir[2]);
    const float l = sqrtf(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
    if (!(l > 1e-6f)) return false;
    for (int k = 0; k < 3; ++k) {
        camera.to_sun[k] = to[k] / l;
        camera.up[k] = r[k][1];
        camera.east[k] = r[k][0];
    }
    return true;
}

// The pending mesh's normals in view space, encoded; and the frame's light.
// The camera is separated from the mesh: world-to-mesh is the sun's
// light-to-mesh times its world-to-light (as the game's
// SetLightToShapeMatrix builds it), so world-to-clip = mesh-to-clip *
// world-to-mesh has no mesh scale in it and its rows give the camera's
// axes exactly. Normals go mesh -> world by the world-to-mesh transpose
// (right for a stretched mesh too), then through the camera.
bool Prepare(BYTE* mesh, const LitClass& c, const float* matrix) {
    float w2l[12], w2s[12];
    if (!InvertAffine(g_pending.l2w, w2l)) {
        return false;
    }
    MulAffine(g_pending.l2s, w2l, w2s);
    float wc[16];  // world to clip = mesh to clip * world to mesh, 4 rows
    for (int row = 0; row < 4; ++row) {
        const float* m = matrix + row * 4;
        for (int col = 0; col < 4; ++col) {
            float v = col == 3 ? m[3] : 0.0f;
            for (int k = 0; k < 3; ++k) {
                v += m[k] * w2s[k * 4 + col];
            }
            wc[row * 4 + col] = v;
        }
    }
    float r[3][3];
    if (!ViewRotation(wc, r)) {
        return false;
    }
    if (!g_scale_logged) {
        float len[3];
        for (int k = 0; k < 3; ++k) {
            len[k] = sqrtf(w2s[k] * w2s[k] + w2s[4 + k] * w2s[4 + k] + w2s[8 + k] * w2s[8 + k]);
        }
        if (fabsf(len[0] - len[1]) > 0.05f * len[0] || fabsf(len[0] - len[2]) > 0.05f * len[0]) {
            g_scale_logged = true;
            Log("light: a stretched mesh (world-to-mesh scale %.3f %.3f %.3f): normals through the camera\n",
                len[0], len[1], len[2]);
        }
    }
    // The projection: row 0 of world-to-clip is P00 * r0 + P02 * r2 (r the
    // view axes, w = r2 . p), row 3 is r2; then the viewport's pixel mapping.
    const bool main_camera = MainCamera();
    g_pending.main_camera = false;
    // Keep the widest secondary projection (zoom, ahead of the small
    // target portrait). It must never publish lights or main-view casters.
    if (!main_camera && g_inset_frame == g_frame_id && fabsf(*g_vp[0]) <= g_inset_width)
        return false;
    if (main_camera && !g_pending.shadows_only) EncodeNormals(mesh, c, w2s, r);
    FrameLight& camera = main_camera ? g_frame : g_inset;
    const float l3 = sqrtf(wc[12] * wc[12] + wc[13] * wc[13] + wc[14] * wc[14]);
    if (!main_camera && !(l3 > 1e-12f)) return false;
    if (l3 > 1e-12f) {
        float px = 0, kx = 0, py = 0, ky = 0;
        for (int k = 0; k < 3; ++k) {
            px += wc[k] * r[0][k];
            kx += wc[k] * r[2][k];
            py += wc[4 + k] * r[1][k];
            ky += wc[4 + k] * r[2][k];
        }
        if (!main_camera && !(fabsf(px) > 1e-9f && fabsf(py) > 1e-9f)) return false;
        if (g_vp[0]) {
            camera.fx = px / l3 * *g_vp[0];
            camera.cx = kx / l3 * *g_vp[0] + *g_vp[1];
            camera.fy = py / l3 * *g_vp[2];
            camera.cy = ky / l3 * *g_vp[2] + *g_vp[3];
        }
        // View to world (for the terrain shadow per pixel): the world
        // origin's view position v0 (deprojected as the point lights are
        // below), world = r^T (view - v0).
        if (fabsf(px) > 1e-9f && fabsf(py) > 1e-9f) {
            const float p00 = px / l3, p02 = kx / l3, p11 = py / l3, p12 = ky / l3;
            const float w0 = wc[15];
            const float v0[3] = {(wc[3] - p02 * w0) / p00, (wc[7] - p12 * w0) / p11, w0};
            memcpy(camera.origin, v0, sizeof(v0));
            const int rows[2] = {0, 2};
            for (int q = 0; q < 2; ++q) {
                const int a = rows[q];
                for (int k = 0; k < 3; ++k) {
                    camera.v2w[q][k] = r[k][a];
                }
                camera.v2w[q][3] = -(r[0][a] * v0[0] + r[1][a] * v0[1] + r[2][a] * v0[2]);
            }
            if (!main_camera) {
                if (!SetSunAxes(camera, r)) {
                    g_inset_frame = ~0u;
                    return false;
                }
                g_inset_frame = g_frame_id;
                g_inset_width = fabsf(*g_vp[0]);
                return false; // keep the game's mesh colours in secondary views
            }
            g_pending.main_camera = true;
            for (int k = 0; k < 4; ++k) {
                g_pending.view[0][k] = (matrix[k] - p02 * matrix[12 + k]) / p00;
                g_pending.view[1][k] = (matrix[4 + k] - p12 * matrix[12 + k]) / p11;
                g_pending.view[2][k] = matrix[12 + k];
            }
            g_frame.shm_on = g_shm.srv != nullptr;
            if (g_frame.shm_on) {
                g_frame.shm[0] = g_shm.nx * g_shm.size_x - g_shm.org_x;
                g_frame.shm[1] = g_shm.nz * g_shm.size_z - g_shm.org_z;
                g_frame.shm[2] = g_shm.scale_x / g_shm.nx;
                g_frame.shm[3] = g_shm.scale_z / g_shm.nz;
                g_frame.cell = g_shm.size_x / 256.0f;
            }
        }
        // Point lights (world positions) into view space: w = row 3 . p +
        // m15 (the depth), x = (clip x - P02 w) / P00, y likewise (the space
        // of the shader's per-pixel position).
        if (g_points_frame != g_frame_id) {
            g_points_frame = g_frame_id;
            g_point_count = 0;
            g_cone_count = 0;
        }
        const float p00 = px / l3, p02 = kx / l3, p11 = py / l3, p12 = ky / l3;
        for (Pending::Point& pt : g_pending.points) {
            bool known = false;
            for (int i = 0; i < g_point_count; ++i) {
                known = known || g_points[i].id == pt.light;
            }
            pt.selected = known;
            const bool cone = pt.cutoff > -1;
            const bool full = cone ? g_cone_count >= kMaxLocalLights - kMaxPointLights
                                   : g_point_count - g_cone_count >= kMaxPointLights;
            if (known || full || fabsf(p00) < 1e-9f || fabsf(p11) < 1e-9f) {
                continue;
            }
            const float* p = pt.pos;
            const float w = wc[12] * p[0] + wc[13] * p[1] + wc[14] * p[2] + wc[15];
            const float cx = wc[0] * p[0] + wc[1] * p[1] + wc[2] * p[2] + wc[3];
            const float cy = wc[4] * p[0] + wc[5] * p[1] + wc[6] * p[2] + wc[7];
            PointLight& out = g_points[g_point_count++];
            pt.selected = true;
            if (cone) ++g_cone_count;
            for (int k = 0; k < 3; ++k)
                out.axis[k] = r[k][0] * pt.axis[0] + r[k][1] * pt.axis[1] + r[k][2] * pt.axis[2];
            out.cutoff = pt.cutoff;
            out.projector = pt.projector;
            out.pos[0] = (cx - p02 * w) / p00;
            out.pos[1] = (cy - p12 * w) / p11;
            out.pos[2] = w;
            memcpy(out.color, pt.color, sizeof(out.color));
            out.inner = pt.inner;
            out.outer = pt.outer;
            out.k = pt.k;
            out.id = pt.light;
            if (!cone && !g_point_logged) {
                g_point_logged = true;
                Log("light: point light: view %.1f %.1f %.1f, colour %.2f %.2f %.2f, inner %.2f outer %.2f "
                    "k %.4f (1 / (outer - inner) = %.4f)\n",
                    out.pos[0], out.pos[1], out.pos[2], out.color[0], out.color[1], out.color[2], out.inner,
                    out.outer, out.k, out.outer > out.inner ? 1.0f / (out.outer - out.inner) : 0.0f);
            }
        }
    }
    if (SetSunAxes(g_frame, r)) {
        for (int k = 0; k < 3; ++k) {
            g_frame.sun[k] = g_pending.sun[k];
            g_frame.ambient[k] = g_pending.ambient[k];
        }
        g_frame.shadow = g_pending.shadow;
        g_frame_valid = true;
        if (!g_pending.shadows_only) g_lit_camera_frame = g_frame_id;
    }
    return true;
}

// The game's per-vertex and per-polygon flag arrays that the transforms
// clear as they clip (found in their code: each "mov byte [r+r], 0/1" and
// the global DynamicArray<BYTE>* it was loaded from). Saved for the mesh
// being transformed (its vertex count, a bound for its polygons).
struct FlagArray {
    BYTE** global;  // -> DynamicArray<BYTE>* (data, length)
};
FlagArray g_flag_arrays[4];
int g_flag_count = 0;

struct FlagCopy {
    std::vector<BYTE> bytes[4];
    BYTE* data[4];
};
FlagCopy g_pre_flags, g_post_flags;
std::vector<BYTE> g_saved_vertices;
std::vector<WORD> g_saved_indices;

bool SaveFlags(FlagCopy* out, long vertices) {
    __try {
        for (int i = 0; i < g_flag_count; ++i) {
            BYTE* array = *g_flag_arrays[i].global;
            BYTE* data = array ? *reinterpret_cast<BYTE**>(array) : nullptr;
            const long length = array ? *reinterpret_cast<long*>(array + 4) : 0;
            const long n = min(length, 8 * vertices + 256);
            out->data[i] = data;
            out->bytes[i].assign(data, data + (data && n > 0 ? n : 0));
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void RestoreFlags(const FlagCopy& in) {
    for (int i = 0; i < g_flag_count; ++i) {
        if (in.data[i] && !in.bytes[i].empty()) {
            memcpy(in.data[i], in.bytes[i].data(), in.bytes[i].size());
        }
    }
}

// --- The "other light" at the mesh's own vertices (issue #173) -----------
//
// The light the per-pixel shading does not model (the 'Mechs' projected
// shadows, point lights the game lit per vertex, a second sun) is the
// game's colour minus what its sun and ambient alone give. Worked out at
// draw time it was exact only at a mesh's own vertices: where the game
// clipped a triangle (the screen edges, the near plane) the new vertices
// carry a colour blended between the corners, which the sun-and-ambient
// model cannot reproduce, and the difference showed as light and dark
// streaks that swung with the view (owner's video 2026-12-10, debug view
// 3 at the Theater). Now it is worked out at the mesh's vertices, before
// clipping, and a third transform run carries it through the game's own
// clipping, blended as the colours are. A mesh lit by the sun and the
// ambient alone has none. Drawn vertices find theirs by position and
// normal (GameOS copies them into its batches).

struct ResidKey {
    DWORD x, y, w, n;
    bool operator==(const ResidKey& o) const { return x == o.x && y == o.y && w == o.w && n == o.n; }
};
struct ResidHash {
    size_t operator()(const ResidKey& k) const {
        return (k.x * 73856093u) ^ (k.y * 19349663u) ^ (k.w * 83492791u) ^ (k.n * 2654435761u);
    }
};
std::unordered_map<ResidKey, DWORD, ResidHash> g_resid_map;   // this frame's
std::unordered_map<ResidKey, DWORD, ResidHash> g_resid_prev;  // the frame before (a late batch)
unsigned g_resid_frame = ~0u;
std::vector<DWORD> g_resid;
DwordArray g_resid_array;

ResidKey KeyOf(const BYTE* vertex, DWORD normal) {
    const DWORD* d = reinterpret_cast<const DWORD*>(vertex);
    return ResidKey{d[0], d[1], d[3], normal & 0xFFFFFFu};
}

// #177. Only the D3D draw knows the actual skin. Match one transformed
// vertex per transformed mesh to that draw, then recognise the same
// mesh + coordinate array on the next frame. Never retain game data
// pointers to dereference later. Copy the pose at transform time.
using MeshId = unsigned long long;
std::unordered_map<ResidKey, MeshId, ResidHash> g_mesh_keys;
// Keep a separate budget for structures so a large base cannot evict
// moving units or change which meshes cast into the sun map.
std::unordered_map<MeshId, bool> g_known_casters, g_seen_casters; // true for structures
struct CasterBatch {
    std::vector<CasterVertex> vertices;
    std::vector<UINT> indices;

    Casters View() const {
        return {vertices.data(), indices.data(), static_cast<UINT>(vertices.size()), static_cast<UINT>(indices.size())};
    }
};
struct SceneCasters { CasterBatch units, structures; };
// Terrain and the shadow mask are drawn before the first lit transform
// (Eaton). Freeze the last complete set, including its projection, for
// the whole next frame. Never build a depth pass from a partial set.
SceneCasters g_capturing, g_complete;
FrameLight g_complete_light{};

// Indexed TMesh stores byte indices, unlike the transformed WORD list.
// Only use the unclipped mesh when all counts and indices agree.
bool FullTriangles(const BYTE* mesh, int nv, const BYTE** indices, int* count) {
    __try {
        const int faces = *reinterpret_cast<const int*>(mesh + 0x58);
        const int n = *reinterpret_cast<const int*>(mesh + 0x4c);
        const BYTE* p = *reinterpret_cast<const BYTE* const*>(mesh + 0x48);
        if (!p || nv < 3 || nv > 256 || faces < 1 || faces > 4096 || n != faces * 3) return false;
        for (int i = 0; i < n; ++i) if (p[i] >= nv) return false;
        *indices = p;
        *count = n;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void CaptureCaster(const BYTE* mesh, const LitClass& c, const BYTE* vb, int nb, const WORD* ib, int ni) {
    if (!g_pending.main_camera || !Comparison() || ni < 3 || ni % 3 || !ib) return;
    const float* coords = *reinterpret_cast<const float* const*>(mesh + kCoords);
    const int nv = *reinterpret_cast<const int*>(mesh + kCoords + 4);
    const MeshId id = (static_cast<MeshId>(reinterpret_cast<uintptr_t>(mesh)) << 32) |
                      reinterpret_cast<uintptr_t>(coords);
    // CheckNormals normalises the specular RGB of unmarked vertices to white.
    const DWORD spec = g_pending.shadows_only ? 0xFFFFFFu : *reinterpret_cast<const DWORD*>(vb + 20);
    g_mesh_keys[KeyOf(vb, spec)] = id;
    const auto found = g_known_casters.find(id);
    if (found == g_known_casters.end()) return;
    auto& batch = found->second ? g_capturing.structures : g_capturing.units;
    const BYTE* raw = nullptr;
    int n = ni;
    const bool full = &c == &g_classes[1] && FullTriangles(mesh, nv, &raw, &n);
    const int size = full ? nv : nb;
    const UINT base = static_cast<UINT>(batch.vertices.size());
    if (base + size > 131072 || batch.indices.size() + n > 786432) return;
    if (!full) {
        for (int j = 0; j < ni; ++j) if (ib[j] >= nb) return;
    }
    static bool logged[2] = {};
    if (!logged[full]) {
        Log("light: first %s caster %s, %d vertices, %d triangles\n",
            full ? "unclipped" : "GameOS", c.name, size, n / 3);
        logged[full] = true;
    }
    for (int j = 0; j < size; ++j) {
        CasterVertex v{};
        if (full) {
            memcpy(v.pos, coords + 3 * j, 3 * sizeof(float));
            memcpy(v.view, g_pending.view, sizeof(v.view));
        } else {
            memcpy(v.pos, vb + 32 * j, sizeof(v.pos));
        }
        batch.vertices.push_back(v);
    }
    for (int j = 0; j < n; ++j) batch.indices.push_back(base + (full ? raw[j] : ib[j]));
}

// The residual of each of the mesh's vertices from the game's lit colours
// (|lit|, ARGB), encoded 0.5 + d / 2 a channel as CheckNormals did.
bool ComputeResiduals(BYTE* mesh, const LitClass& c, const DWORD* lit, long lit_count) {
    const Pending& p = g_pending;
    const long count = *reinterpret_cast<long*>(mesh + kCoords + 4);
    const float* coords = *reinterpret_cast<float**>(mesh + kCoords);
    const float* normals = *reinterpret_cast<float**>(mesh + c.normals);
    float w2l[12], w2s[12], s2l[12], s2w[12];
    if (!lit || lit_count < count || !coords || !normals || count <= 0 || !InvertAffine(p.l2w, w2l) ||
        !InvertAffine(p.l2s, s2l)) {
        return false;
    }
    MulAffine(p.l2s, w2l, w2s);
    MulAffine(p.l2w, s2l, s2w);
    const float to[3] = {-p.l2w[2], -p.l2w[6], -p.l2w[10]};
    const float tl = sqrtf(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
    auto lum = [](const float* v) { return 0.299f * v[0] + 0.587f * v[1] + 0.114f * v[2]; };
    g_resid.resize(count);
    for (long i = 0; i < count; ++i) {
        const float* n = normals + i * 3;
        const float* q = coords + i * 3;
        float nw[3], pw[3];
        for (int j = 0; j < 3; ++j) {
            nw[j] = w2s[j] * n[0] + w2s[4 + j] * n[1] + w2s[8 + j] * n[2];
            pw[j] = s2w[j * 4] * q[0] + s2w[j * 4 + 1] * q[1] + s2w[j * 4 + 2] * q[2] + s2w[j * 4 + 3];
        }
        const float len = sqrtf(nw[0] * nw[0] + nw[1] * nw[1] + nw[2] * nw[2]);
        const float raw =
            len > 1e-6f && tl > 1e-6f ? (nw[0] * to[0] + nw[1] * to[1] + nw[2] * to[2]) / (len * tl) : 0.0f;
        float point[3] = {};
        for (const Pending::Point& pt : p.points) {
            if (!pt.selected) continue;
            const float d[3] = {pt.pos[0] - pw[0], pt.pos[1] - pw[1], pt.pos[2] - pw[2]};
            const float dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (!(dist > 1e-6f) || dist >= pt.outer || !(len > 1e-6f)) {
                continue;
            }
            if (pt.cutoff > -1 && -(pt.axis[0]*d[0] + pt.axis[1]*d[1] + pt.axis[2]*d[2]) <= pt.cutoff * dist)
                continue;
            const float fall = dist <= pt.inner ? 1.0f : (pt.outer - dist) * pt.k;
            const float cl = (nw[0] * d[0] + nw[1] * d[1] + nw[2] * d[2]) / (len * dist);
            if (cl > 1e-4f) {
                for (int k = 0; k < 3; ++k) {
                    point[k] += pt.color[k] * fall * cl;
                }
            }
        }
        float game[3];
        for (int k = 0; k < 3; ++k) {
            game[k] = ((lit[i] >> (16 - 8 * k)) & 255) / 255.0f;
        }
        auto own_of = [&](int k, float share_k, float cc) {
            return min(1.0f, p.ambient[k] + p.sun[k] * share_k * max(0.0f, cc) + point[k]);
        };
        float best_share = 1.0f, best_c = raw, best_miss = 1e9f;
        for (int b = 0; b < 2; ++b) {
            const float share_b = b ? 1.0f : p.shadow;
            const float sl = lum(p.sun) * share_b;
            float cc = sl > 1e-6f ? (lum(game) - lum(p.ambient) - lum(point)) / sl : raw;
            cc = max(raw - kCosSlack, min(raw + kCosSlack, cc));
            float miss = 0.0f;
            for (int k = 0; k < 3; ++k) {
                miss += fabsf(game[k] - own_of(k, share_b, cc));
            }
            if (miss < best_miss) {
                best_miss = miss, best_share = share_b, best_c = cc;
            }
        }
        DWORD encoded = 0xFF000000u;
        for (int k = 0; k < 3; ++k) {
            const float raw_d = game[k] - own_of(k, best_share, best_c);
            const float d = raw_d > 0.0f ? max(0.0f, raw_d - kResidualFloor) : min(0.0f, raw_d + kResidualFloor);
            const float e = (d * 0.5f + 0.5f) * 255.0f + 0.5f;
            encoded |= static_cast<DWORD>(e < 0 ? 0 : e > 255 ? 255 : e) << (16 - 8 * k);
        }
        g_resid[i] = encoded;
    }
    return true;
}

bool ComputeResidualsSafe(BYTE* mesh, const LitClass& c, const BYTE* lit_array) {
    __try {
        if (!lit_array) {
            return false;
        }
        const DWORD* lit = *reinterpret_cast<const DWORD* const*>(lit_array);
        const long lit_count = *reinterpret_cast<const long*>(lit_array + 4);
        return ComputeResiduals(mesh, c, lit, lit_count);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Read-only watch: does |pool| hold the vertices the transform wrote?
bool PoolMatches(BYTE* mesh, const DWORD* before) {
    BYTE* written = *reinterpret_cast<BYTE**>(mesh + kGosVertices);
    return written == reinterpret_cast<BYTE*>(before[4]) + before[0] * 32 ||
           written == reinterpret_cast<BYTE*>(before[12]);
}

bool ReadPool(BYTE* pool, DWORD* out) {
    __try {
        memcpy(out, pool, kPoolBytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename Call>
int Twice(BYTE* mesh, LitClass& c, const float* matrix, BYTE* pool, Call call) {
    const bool mine = g_pending.mesh == mesh;
    g_pending.mesh = nullptr;
    if (!mine || !Lighting() || c.trust < 0) {
        return call();
    }
    DWORD pool_saved[kPoolBytes / 4];
    if (!ReadPool(pool, pool_saved)) {
        c.trust = -1;
        Log("light: %s: the transform's vertex pool is not readable; class left alone\n", c.name);
        return call();
    }
    if (c.trust < kTrialCalls) {
        const int result = call();
        if (*reinterpret_cast<WORD*>(mesh + kGosCount) == 0) {
            return result;
        }
        if (PoolMatches(mesh, pool_saved)) {
            if (++c.trust == kTrialCalls) {
                Log("light: %s: transforms checked, normals on\n", c.name);
            }
        } else {
            c.trust = -1;
            Log("light: %s: the transform's vertices are not in the expected pool; class left alone\n",
                c.name);
        }
        return result;
    }
    bool ok = false;
    __try {
        ok = Prepare(mesh, c, matrix);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (!ok) {
        return call();
    }
    if (g_pending.shadows_only) {
        const int result = call();
        const WORD nb = *reinterpret_cast<WORD*>(mesh + kGosCount);
        if (nb && g_pending.main_camera) {
            const BYTE* vb = *reinterpret_cast<BYTE**>(mesh + kGosVertices);
            const WORD* ib = *reinterpret_cast<WORD**>(mesh + kGosIndices);
            const WORD ni = *reinterpret_cast<WORD*>(mesh + kGosIndexCount);
            CaptureCaster(mesh, c, vb, nb, ib, ni);
        }
        return result;
    }
    // The game's own run first, from the state it was given: its vertices
    // are exactly what they would be without the patch. Then the normals'
    // run from that same state (put back: the mesh, the pool and the flag
    // arrays the transform clears as it clips), and afterwards everything
    // as the game's run left it, its vertices and indices included.
    BYTE** actual = reinterpret_cast<BYTE**>(mesh + c.actual);
    const int span = max(c.actual + 4, c.normals + 8) - 4;
    const long vertices = *reinterpret_cast<long*>(mesh + kCoords + 4);
    BYTE pre_mesh[0x100], post_mesh[0x100];
    memcpy(pre_mesh, mesh + 4, span);
    const BYTE* game_lit = *actual;  // the game's lit colours (DynamicArray<DWORD>)
    if (!SaveFlags(&g_pre_flags, vertices)) {
        return call();
    }
    const int result = call();
    const WORD nb = *reinterpret_cast<WORD*>(mesh + kGosCount);
    BYTE* vb = *reinterpret_cast<BYTE**>(mesh + kGosVertices);
    WORD* ib = *reinterpret_cast<WORD**>(mesh + kGosIndices);
    const WORD ni = *reinterpret_cast<WORD*>(mesh + kGosIndexCount);
    if (nb == 0) {
        return result;
    }
    DWORD post_pool[kPoolBytes / 4];
    memcpy(post_pool, pool, kPoolBytes);
    memcpy(post_mesh, mesh + 4, span);
    SaveFlags(&g_post_flags, vertices);
    g_saved_vertices.assign(vb, vb + nb * 32);
    g_saved_indices.assign(ib, ib + ni);

    memcpy(mesh + 4, pre_mesh, span);
    memcpy(pool, pool_saved, kPoolBytes);
    RestoreFlags(g_pre_flags);
    g_encoded_array.data = g_encoded.data();
    g_encoded_array.length = static_cast<long>(g_encoded.size());
    *actual = reinterpret_cast<BYTE*>(&g_encoded_array);
    call();
    const WORD na = *reinterpret_cast<WORD*>(mesh + kGosCount);
    BYTE* va = *reinterpret_cast<BYTE**>(mesh + kGosVertices);
    const bool same = na == nb && va == vb;
    if (same) {
        g_carried.resize(na);
        for (WORD k = 0; k < na; ++k) {
            g_carried[k] = *reinterpret_cast<DWORD*>(va + k * 32 + 0x10);
        }
    }
    // The other light's run (only a mesh lit by more than the sun and the
    // ambient): the residuals at its vertices, blended by the game's
    // clipping as its colours are.
    bool resid_ok = false;
    if (same && g_pending.other) {
        ++g_resid_meshes;
        if (ComputeResidualsSafe(mesh, c, game_lit)) {
            memcpy(mesh + 4, pre_mesh, span);
            memcpy(pool, pool_saved, kPoolBytes);
            RestoreFlags(g_pre_flags);
            g_resid_array.data = g_resid.data();
            g_resid_array.length = static_cast<long>(g_resid.size());
            *actual = reinterpret_cast<BYTE*>(&g_resid_array);
            call();
            const WORD nr = *reinterpret_cast<WORD*>(mesh + kGosCount);
            BYTE* vr = *reinterpret_cast<BYTE**>(mesh + kGosVertices);
            resid_ok = nr == nb && vr == vb;
            if (resid_ok) {
                g_resid_carried.resize(nr);
                for (WORD k = 0; k < nr; ++k) {
                    g_resid_carried[k] = *reinterpret_cast<DWORD*>(vr + k * 32 + 0x10);
                }
            }
        }
        if (!resid_ok) {
            ++g_resid_failed;
        }
    }

    memcpy(mesh + 4, post_mesh, span);
    memcpy(pool, post_pool, kPoolBytes);
    RestoreFlags(g_post_flags);
    memcpy(vb, g_saved_vertices.data(), g_saved_vertices.size());
    memcpy(ib, g_saved_indices.data(), g_saved_indices.size() * sizeof(WORD));
    if (same) {
        if (g_resid_frame != g_frame_id) {
            g_resid_frame = g_frame_id;
            g_resid_prev.swap(g_resid_map);
            g_resid_map.clear();
        }
        for (WORD k = 0; k < nb; ++k) {
            DWORD* frgb = reinterpret_cast<DWORD*>(vb + k * 32 + 0x14);
            *frgb = (*frgb & 0xFF000000u) | (g_carried[k] & 0xFFFFFFu);
            if (resid_ok && (g_resid_carried[k] & 0xFFFFFFu) != 0x808080u) {
                // The carried alpha is otherwise discarded. Tag residuals
                // from meshes actually lit by MLRShadowLight.
                g_resid_map[KeyOf(vb + k * 32, *frgb)] = (g_resid_carried[k] & 0xffffffu) |
                    (g_pending.projected_shadow ? 0x01000000u : 0u);
            }
            // The mark: these vertices are ours (CheckNormals). Only where
            // the game's alpha is 0xFF (an opaque colour).
            DWORD* argb = reinterpret_cast<DWORD*>(vb + k * 32 + 0x10);
            if ((*argb >> 24) == 0xFF) {
                const DWORD vis = (g_carried[k] >> 24) * (kMarkTop - kMarkBase) / 255;
                *argb = (*argb & 0x00FFFFFFu) | ((kMarkBase + vis) << 24);
            }
        }
        CaptureCaster(mesh, c, vb, nb, ib, ni);
        g_written.emplace_back(vb, nb);
        ++g_lit_meshes;
        g_lit_vertices += nb;
    } else {
        if (++g_lit_mismatch_total <= 12) {
            Log("light: %s: the normals' run differs: %u vertices at %p, the game's %u at %p\n", c.name,
                na, va, nb, vb);
        }
        ++g_lit_mismatch;
    }
    return result;
}

using NoClip_t = int(__thiscall*)(void*, DWORD, DWORD, DWORD, DWORD, DWORD);
using Clip_t = int(__thiscall*)(void*, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD);

template <int I>
int __fastcall Hook_NoClip(BYTE* mesh, void*, DWORD a1, DWORD a2, DWORD a3, DWORD a4, DWORD a5) {
    LitClass& c = g_classes[I];
    auto call = [&]() { return reinterpret_cast<NoClip_t>(c.noclip)(mesh, a1, a2, a3, a4, a5); };
    return Twice(mesh, c, reinterpret_cast<const float*>(a1), reinterpret_cast<BYTE*>(a2), call);
}

template <int I>
int __fastcall Hook_Clip(BYTE* mesh, void*, DWORD a1, DWORD a2, DWORD a3, DWORD a4, DWORD a5,
                         DWORD a6) {
    LitClass& c = g_classes[I];
    auto call = [&]() { return reinterpret_cast<Clip_t>(c.clip)(mesh, a1, a2, a3, a4, a5, a6); };
    return Twice(mesh, c, reinterpret_cast<const float*>(a1), reinterpret_cast<BYTE*>(a3), call);
}

// Frame end: the normals given out this frame are taken back.
void ResetRange(BYTE* vertices, WORD count) {
    __try {
        for (WORD k = 0; k < count; ++k) {
            DWORD* spec = reinterpret_cast<DWORD*>(vertices + k * 32 + 0x14);
            DWORD* argb = reinterpret_cast<DWORD*>(vertices + k * 32 + 0x10);
            if (Ours(*argb, *spec)) {
                *argb |= 0xFF000000u;
            }
            *spec |= 0xFFFFFFu;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void ResetWritten() {
    for (size_t i = 0; i < g_written.size(); ++i) {
        ResetRange(g_written[i].first, g_written[i].second);
    }
    g_written.clear();
}

// --- View distance ([graphics] view_distance, with Ctrl+F10) -----------------
//
// The game sets a mission camera's projection once, with far = the
// mission's FarClip (x 1.4 with Use Extended Visibility):
// SetPerspective(near, far, &fov, aspect, flag) (found by its code). It is
// detoured: each camera's arguments are kept and far is multiplied while the
// effects are on; a switch sets the kept cameras again. The per-vertex fog
// is filled per shape (models and terrain alike) by one renderer method
// (vtable slot 32, found by its code) from the game's fog table (start, end,
// 1 / (end - start) per fog mode); it is detoured and, while the effects are
// on, its start and end are pushed out by the same factor. Nothing global is
// written. Cameras are forgotten whenever the menus are up.

using FogSetup_t = bool(__thiscall*)(void*, const void*, const void*, float*);
FogSetup_t g_fog_setup = nullptr;  // the trampoline
bool g_fog_logged = false;

using SetPerspective_t = void(__thiscall*)(void*, float, float, const float*, float, DWORD);
SetPerspective_t g_set_perspective = nullptr;  // the trampoline

struct KeptCamera {
    BYTE* camera;
    float near_clip, far_clip, fov, aspect;
    DWORD flag;
    bool scaled;  // set with the factor
};
KeptCamera g_cameras[8];
int g_camera_count = 0;
bool g_view_logged = false;

float ViewFactor() { return g_shown && g_view > 1.0f ? g_view : 1.0f; }

void __fastcall Hook_SetPerspective(BYTE* camera, void*, float near_clip, float far_clip, const float* fov,
                                    float aspect, DWORD flag) {
    const float factor = ViewFactor();
    if (mw4ddraw::ShellMode() == 0 && fov) {
        int slot = -1;
        for (int i = 0; i < g_camera_count; ++i) {
            if (g_cameras[i].camera == camera) {
                slot = i;
            }
        }
        if (slot < 0 && g_camera_count < 8) {
            slot = g_camera_count++;
        }
        if (slot >= 0) {
            g_cameras[slot] = {camera, near_clip, far_clip, *fov, aspect, flag, factor > 1.0f};
        }
        if (!g_view_logged) {
            g_view_logged = true;
            Log("effects: mission camera near %.1f far %.1f (x %.1f with the effects on)\n", near_clip, far_clip,
                g_view);
        }
    }
    g_set_perspective(camera, near_clip, far_clip * factor, fov, aspect, flag);
}

// The fog set-up of a shape: out[0] start, [1] end, [2] 1 / (end - start).
bool __fastcall Hook_FogSetup(void* primitive, void*, const void* a1, const void* a2, float* out) {
    const bool fog = g_fog_setup(primitive, a1, a2, out);
    const float factor = ViewFactor();
    if (fog && out && factor > 1.0f && mw4ddraw::ShellMode() == 0) {
        if (!g_fog_logged) {
            g_fog_logged = true;
            Log("effects: the game's fog %.0f .. %.0f (drawn to %.0f .. %.0f with the effects on)\n", out[0],
                out[1], out[0] * factor, out[1] * factor);
        }
        out[0] *= factor;
        out[1] *= factor;
        out[2] /= factor;
    }
    return fog;
}

// Each frame: cameras to the switch's state.
void ApplyView() {
    if (mw4ddraw::ShellMode() != 0) {
        g_camera_count = 0;
        return;
    }
    const float factor = ViewFactor();
    for (int i = 0; i < g_camera_count && g_set_perspective; ++i) {
        KeptCamera& k = g_cameras[i];
        if (k.scaled == (factor > 1.0f)) {
            continue;
        }
        __try {
            // Still that camera: SetPerspective keeps the field of view at +0x224.
            if (*reinterpret_cast<float*>(k.camera + 0x224) != k.fov) {
                k.camera = nullptr;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            k.camera = nullptr;
        }
        if (!k.camera) {
            g_cameras[i--] = g_cameras[--g_camera_count];
            continue;
        }
        k.scaled = factor > 1.0f;
        g_set_perspective(k.camera, k.near_clip, k.far_clip * factor, &k.fov, k.aspect, k.flag);
    }
}

// The wrapper of slot 14, one instance per class.
using Lighting_t = void(__thiscall*)(void*, BYTE**, int, DWORD);

template <int I>
void __fastcall Hook_Lighting(BYTE* mesh, void*, BYTE** lights, int count, DWORD extra) {
    LitClass& c = g_classes[I];
    ++c.calls;
    if (g_light_log) {
        __try {
            Account(mesh, lights, count, c);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            static bool once = false;
            if (!once) {
                once = true;
                Log("light: reading a %s failed; logging stops\n", c.name);
            }
            g_light_log = false;
        }
    }
    reinterpret_cast<Lighting_t>(c.original)(mesh, lights, count, extra);
    if (Lighting()) {
        __try {
            Capture(mesh, lights, count, c);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_pending.mesh = nullptr;
            c.trust = -1;
            Log("light: %s: reading its lights failed; class left alone\n", c.name);
        }
    }
    if (g_light_tint && g_shown) {
        __try {
            Tint(mesh, c);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_light_tint = false;
        }
    }
}

void* const kNoClipHooks[kClassCount] = {
    reinterpret_cast<void*>(&Hook_NoClip<0>), reinterpret_cast<void*>(&Hook_NoClip<1>),
    reinterpret_cast<void*>(&Hook_NoClip<2>), reinterpret_cast<void*>(&Hook_NoClip<3>),
    reinterpret_cast<void*>(&Hook_NoClip<4>), reinterpret_cast<void*>(&Hook_NoClip<5>),
};
void* const kClipHooks[kClassCount] = {
    reinterpret_cast<void*>(&Hook_Clip<0>), reinterpret_cast<void*>(&Hook_Clip<1>),
    reinterpret_cast<void*>(&Hook_Clip<2>), reinterpret_cast<void*>(&Hook_Clip<3>),
    reinterpret_cast<void*>(&Hook_Clip<4>), reinterpret_cast<void*>(&Hook_Clip<5>),
};
void* const kHooks[kClassCount] = {
    reinterpret_cast<void*>(&Hook_Lighting<0>), reinterpret_cast<void*>(&Hook_Lighting<1>),
    reinterpret_cast<void*>(&Hook_Lighting<2>), reinterpret_cast<void*>(&Hook_Lighting<3>),
    reinterpret_cast<void*>(&Hook_Lighting<4>), reinterpret_cast<void*>(&Hook_Lighting<5>),
};

// --- Finding the classes -----------------------------------------------------

struct Range {
    BYTE* start;
    size_t size;
};

int ImageRanges(Range* out, int max) {
    auto* base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    BYTE* p = base;
    BYTE* end = base + nt->OptionalHeader.SizeOfImage;
    int count = 0;
    while (p < end && count < max) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(p, &info, sizeof(info)) != sizeof(info)) {
            break;
        }
        BYTE* next = static_cast<BYTE*>(info.BaseAddress) + info.RegionSize;
        const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (info.State == MEM_COMMIT && (info.Protect & readable) &&
            !(info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
            out[count++] = {p, static_cast<size_t>((next < end ? next : end) - p)};
        }
        p = next;
    }
    return count;
}

// RTTI: ".?AV<name>@MidLevelRenderer@@" (type descriptor + 8) -> the complete
// object locator naming it (signature 0, offset 0) -> the one vtable whose
// slot -1 points to that locator.
void FindVtables(const Range* ranges, int range_count) {
    DWORD descriptor[kClassCount] = {};
    int names[kClassCount] = {};
    char mangled[kClassCount][64];
    size_t len[kClassCount];
    for (int c = 0; c < kClassCount; ++c) {
        _snprintf_s(mangled[c], sizeof(mangled[c]), _TRUNCATE, ".?AV%s@MidLevelRenderer@@",
                    g_classes[c].name);
        len[c] = strlen(mangled[c]) + 1;
    }
    for (int r = 0; r < range_count; ++r) {
        __try {
            const BYTE* p = ranges[r].start;
            const size_t n = ranges[r].size;
            for (size_t i = 8; i + 64 <= n; ++i) {
                if (p[i] != '.' || p[i + 1] != '?' || p[i + 2] != 'A' || p[i + 3] != 'V' ||
                    p[i + 4] != 'M' || p[i + 5] != 'L' || p[i + 6] != 'R') {
                    continue;
                }
                for (int c = 0; c < kClassCount; ++c) {
                    if (memcmp(p + i, mangled[c], len[c]) == 0) {
                        descriptor[c] = reinterpret_cast<DWORD>(p + i - 8);
                        ++names[c];
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    DWORD col[kClassCount][4] = {};
    int cols[kClassCount] = {};
    for (int r = 0; r < range_count; ++r) {
        __try {
            auto* p = reinterpret_cast<const DWORD*>(ranges[r].start);
            const size_t n = ranges[r].size / 4;
            for (size_t i = 3; i < n; ++i) {
                if (p[i] < 0x400000 || p[i - 3] != 0 || p[i - 2] != 0) {
                    continue;
                }
                for (int c = 0; c < kClassCount; ++c) {
                    if (names[c] == 1 && p[i] == descriptor[c] && cols[c] < 4) {
                        col[c][cols[c]++] = reinterpret_cast<DWORD>(p + i - 3);
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    DWORD* ref[kClassCount] = {};
    int refs[kClassCount] = {};
    for (int r = 0; r < range_count; ++r) {
        __try {
            auto* p = reinterpret_cast<DWORD*>(ranges[r].start);
            const size_t n = ranges[r].size / 4;
            for (size_t i = 0; i < n; ++i) {
                const DWORD v = p[i];
                if (v < 0x400000) {
                    continue;
                }
                for (int c = 0; c < kClassCount; ++c) {
                    for (int k = 0; k < cols[c]; ++k) {
                        if (v == col[c][k]) {
                            ref[c] = p + i;
                            ++refs[c];
                        }
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    for (int c = 0; c < kClassCount; ++c) {
        g_classes[c].vtable = refs[c] == 1 ? reinterpret_cast<void**>(ref[c] + 1) : nullptr;
    }
}

bool InImage(const void* p, const Range* ranges, int range_count) {
    for (int r = 0; r < range_count; ++r) {
        if (p >= ranges[r].start && p < ranges[r].start + ranges[r].size) {
            return true;
        }
    }
    return false;
}

// Every "mov byte [r+r], 0" or "..., 1" in a transform and the global it
// was loaded from within the 28 bytes before ("mov eax, [g]" or
// "mov r32, [g]"), when g lies in the image and holds a pointer.
void FindFlagArrays(const BYTE* code, size_t size, const Range* ranges, int range_count) {
    for (size_t i = 28; i + 4 < size; ++i) {
        if (code[i] != 0xC6 || code[i + 1] != 0x04 || code[i + 3] > 1) {
            continue;
        }
        for (size_t j = i - 1; j + 28 > i; --j) {
            DWORD address = 0;
            if (code[j] == 0xA1) {
                address = *reinterpret_cast<const DWORD*>(code + j + 1);
            } else if (code[j] == 0x8B && (code[j + 1] & 0xC7) == 0x05) {
                address = *reinterpret_cast<const DWORD*>(code + j + 2);
            }
            if (!address) {
                continue;
            }
            if (InImage(reinterpret_cast<void*>(address), ranges, range_count)) {
                bool known = false;
                for (int k = 0; k < g_flag_count; ++k) {
                    known = known || g_flag_arrays[k].global == reinterpret_cast<BYTE**>(address);
                }
                if (!known && g_flag_count < 4) {
                    g_flag_arrays[g_flag_count++].global = reinterpret_cast<BYTE**>(address);
                }
            }
            break;
        }
    }
}

// The viewport mapping in a transform: "fmul [sx]; fadd [ox]; fstp [ecx]"
// (x) and "fmul [sy]; fadd [oy]; fstp [ecx+4]" (y).
void FindViewport(const BYTE* code, size_t size, const Range* ranges, int range_count) {
    if (g_vp[0]) {
        return;
    }
    const float* found[4] = {};
    for (size_t i = 0; i + 15 < size; ++i) {
        if (code[i] != 0xD8 || code[i + 1] != 0x0D || code[i + 6] != 0xD8 || code[i + 7] != 0x05) {
            continue;
        }
        const auto* scale = *reinterpret_cast<const float* const*>(code + i + 2);
        const auto* offset = *reinterpret_cast<const float* const*>(code + i + 8);
        if (!InImage(scale, ranges, range_count) || !InImage(offset, ranges, range_count)) {
            continue;
        }
        if (code[i + 12] == 0xD9 && code[i + 13] == 0x19 && !found[0]) {
            found[0] = scale, found[1] = offset;
        } else if (code[i + 12] == 0xD9 && code[i + 13] == 0x59 && code[i + 14] == 0x04 && !found[2]) {
            found[2] = scale, found[3] = offset;
        }
    }
    if (found[0] && found[2]) {
        memcpy(g_vp, found, sizeof(found));
        Log("light: viewport mapping at %p %p %p %p\n", found[0], found[1], found[2], found[3]);
    }
}

// The Lighting method of every lit class starts "push ebp; mov ebp, esp;
// sub esp, 64h" and reads the colours with "lea edi, [esi+colors]" in its
// first instructions; its per-vertex loop sets up the vertex data with
// "lea edx, [ebp-54h]; mov [ebp-60h], edx; mov edx, [esi+normals]".
bool ReadOffsets(LitClass* c, const BYTE* code) {
    static const BYTE prologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x64};
    if (memcmp(code, prologue, sizeof(prologue)) != 0) {
        return false;
    }
    for (int i = 6; i < 0x30 && !c->colors; ++i) {
        if (code[i] == 0x8D && code[i + 1] == 0x7E) {
            c->colors = code[i + 2];
        } else if (code[i] == 0x8D && code[i + 1] == 0xBE) {
            c->colors = *reinterpret_cast<const int*>(code + i + 2);
        }
    }
    // "mov [esi+actual], edi": the colours drawn start as the mesh's own.
    for (int i = 6; i < 0x30 && !c->actual; ++i) {
        if (code[i] == 0x89 && code[i + 1] == 0x7E) {
            c->actual = code[i + 2];
        } else if (code[i] == 0x89 && code[i + 1] == 0xBE) {
            c->actual = *reinterpret_cast<const int*>(code + i + 2);
        }
    }
    static const BYTE vertex_data[] = {0x8D, 0x55, 0xAC, 0x89, 0x55, 0xA0};
    int found = 0;
    for (int i = 0x100; i < 0x600; ++i) {
        if (memcmp(code + i, vertex_data, sizeof(vertex_data)) != 0) {
            continue;
        }
        const BYTE* m = code + i + sizeof(vertex_data);
        if (m[0] == 0x8B && m[1] == 0x56) {
            c->normals = m[2];
            ++found;
        } else if (m[0] == 0x8B && m[1] == 0x96) {
            c->normals = *reinterpret_cast<const int*>(m + 2);
            ++found;
        }
    }
    return found == 1 && c->actual >= 0x40 && c->actual < 0x100 && c->colors >= 0x40 && c->colors < 0x100 && c->normals > c->colors &&
           c->normals < 0x100;
}

bool PatchSlot(void** slot, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        return false;
    }
    *slot = value;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

// The fog set-up (MLRPrimitiveBase, vtable slot 32): "sub esp, 18h; push
// ebx; mov ebx, ecx; push edi; mov edi, [ebx+24h]; shr edi, 13h; and edi,
// 3". The first three instructions (6 bytes) move to a trampoline.
void InstallFogSetup(const Range* ranges, int range_count) {
    static const BYTE code[] = {0x83, 0xEC, 0x18, 0x53, 0x8B, 0xD9, 0x57, 0x8B,
                                0x7B, 0x24, 0xC1, 0xEF, 0x13, 0x83, 0xE7, 0x03};
    BYTE* found = nullptr;
    int count = 0;
    for (int r = 0; r < range_count; ++r) {
        __try {
            BYTE* p = ranges[r].start;
            const size_t n = ranges[r].size;
            for (size_t i = 0; i + sizeof(code) < n; ++i) {
                if (memcmp(p + i, code, sizeof(code)) == 0) {
                    found = p + i;
                    ++count;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (count != 1) {
        Log("effects: fog set-up %s; fog unchanged\n", count ? "not unique" : "not found");
        return;
    }
    BYTE* tramp = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) {
        return;
    }
    memcpy(tramp, found, 6);
    tramp[6] = 0xE9;
    *reinterpret_cast<LONG*>(tramp + 7) = static_cast<LONG>((found + 6) - (tramp + 11));
    g_fog_setup = reinterpret_cast<FogSetup_t>(tramp);
    DWORD old = 0;
    if (!VirtualProtect(found, 6, PAGE_EXECUTE_READWRITE, &old)) {
        g_fog_setup = nullptr;
        return;
    }
    BYTE patch[6] = {0xE9, 0, 0, 0, 0, 0x90};
    *reinterpret_cast<LONG*>(patch + 1) = static_cast<LONG>(reinterpret_cast<BYTE*>(&Hook_FogSetup) - (found + 5));
    memcpy(found, patch, 6);
    VirtualProtect(found, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), found, 6);
    Log("effects: fog set-up at %p detoured\n", found);
}

// SetPerspective: "mov eax, [esp+0Ch]; mov edx, [esp+14h]; push edx; push
// ecx; fld [eax]; fmul [half]; mov eax, [eax]; mov [ecx+224h], eax; fptan".
// The first two instructions (8 bytes, no relative addresses) move to a
// trampoline.
void InstallViewDistance(const Range* ranges, int range_count) {
    static const BYTE head[] = {0x8B, 0x44, 0x24, 0x0C, 0x8B, 0x54, 0x24, 0x14, 0x52, 0x51, 0xD9, 0x00, 0xD8, 0x0D};
    static const BYTE tail[] = {0x8B, 0x00, 0x89, 0x81, 0x24, 0x02, 0x00, 0x00, 0xD9, 0xF2};
    BYTE* found = nullptr;
    int count = 0;
    for (int r = 0; r < range_count; ++r) {
        __try {
            BYTE* p = ranges[r].start;
            const size_t n = ranges[r].size;
            for (size_t i = 0; i + 32 < n; ++i) {
                if (memcmp(p + i, head, sizeof(head)) == 0 && memcmp(p + i + 18, tail, sizeof(tail)) == 0) {
                    found = p + i;
                    ++count;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    if (count != 1) {
        Log("effects: camera SetPerspective %s; view distance unchanged\n", count ? "not unique" : "not found");
        return;
    }
    BYTE* tramp = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) {
        return;
    }
    memcpy(tramp, found, 8);
    tramp[8] = 0xE9;
    *reinterpret_cast<LONG*>(tramp + 9) = static_cast<LONG>((found + 8) - (tramp + 13));
    g_set_perspective = reinterpret_cast<SetPerspective_t>(tramp);
    DWORD old = 0;
    if (!VirtualProtect(found, 8, PAGE_EXECUTE_READWRITE, &old)) {
        g_set_perspective = nullptr;
        return;
    }
    BYTE patch[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    *reinterpret_cast<LONG*>(patch + 1) =
        static_cast<LONG>(reinterpret_cast<BYTE*>(&Hook_SetPerspective) - (found + 5));
    memcpy(found, patch, 8);
    VirtualProtect(found, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), found, 8);
    Log("effects: camera SetPerspective at %p detoured (view distance x %.1f with the effects on)\n", found, g_view);
    InstallFogSetup(ranges, range_count);
}

void InstallLighting() {
    const DWORD start = GetTickCount();
    static Range ranges[64];
    const int range_count = ImageRanges(ranges, 64);
    if (g_view > 1.0f) {
        InstallViewDistance(ranges, range_count);
    }
    FindVtables(ranges, range_count);
    int hooked = 0;
    for (int i = 0; i < kClassCount; ++i) {
        LitClass& c = g_classes[i];
        if (!c.vtable) {
            Log("light: %s not found\n", c.name);
            continue;
        }
        void* fn = c.vtable[kLightingSlot];
        bool ok = false;
        __try {
            ok = InImage(fn, ranges, range_count) && ReadOffsets(&c, static_cast<const BYTE*>(fn));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        if (!ok) {
            Log("light: %s: Lighting at %p is not the expected code; left alone\n", c.name, fn);
            continue;
        }
        c.original = fn;
        if (!PatchSlot(&c.vtable[kLightingSlot], kHooks[i])) {
            c.original = nullptr;
            continue;
        }
        ++hooked;
        Log("light: %s vtable %p, Lighting %p, colours +%02X, normals +%02X, drawn +%02X\n", c.name,
            c.vtable, fn, c.colors, c.normals, c.actual);
        void* clip = c.vtable[kClipSlot];
        void* noclip = c.vtable[kNoClipSlot];
        if (g_lighting && kPlain[i] && InImage(clip, ranges, range_count) &&
            InImage(noclip, ranges, range_count)) {
            c.clip = clip;
            c.noclip = noclip;
            __try {
                FindViewport(static_cast<const BYTE*>(noclip), 0x600, ranges, range_count);
                FindFlagArrays(static_cast<const BYTE*>(clip), 0x2400, ranges, range_count);
                FindFlagArrays(static_cast<const BYTE*>(noclip), 0x400, ranges, range_count);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
            if (PatchSlot(&c.vtable[kClipSlot], kClipHooks[i]) &&
                PatchSlot(&c.vtable[kNoClipSlot], kNoClipHooks[i])) {
                c.plain = true;
            }
        }
    }
    Log("light: %d of %d lit mesh classes hooked (%lu ms)\n", hooked, kClassCount,
        GetTickCount() - start);
    for (int i = 0; i < g_flag_count; ++i) {
        Log("light: flag array the transforms clear: global %p\n", g_flag_arrays[i].global);
    }
}

}  // namespace

void Start() { Init(); }

bool Shown() { return g_any && g_shown; }

bool LightLog() { return g_light_log; }

bool Lighting() { return g_lighting && g_shown; }

float Relief() { return g_relief; }
bool Comparison() { return Lighting() && g_comparison && !DebugView(); }
float Specular() { return Comparison() ? g_specular : 0.0f; }

bool IdentifyCasters(const BYTE* vertices, UINT stride, DWORD count, bool structure) {
    if (g_mesh_keys.empty()) return false;
    bool matched = false;
    for (DWORD i = 0; i < count; ++i, vertices += stride) {
        const auto it = g_mesh_keys.find(KeyOf(vertices, *reinterpret_cast<const DWORD*>(vertices + 20)));
        if (it != g_mesh_keys.end()) {
            // A skin or vehicle material takes priority on a mixed mesh.
            if (structure) g_seen_casters.emplace(it->second, true);
            else g_seen_casters[it->second] = false;
            matched = true;
        }
    }
    return matched;
}

Casters FrameCasters(FrameLight* camera) {
    *camera = g_complete_light;
    return g_complete.units.View();
}

Casters FrameStructures() { return g_complete.structures.View(); }

ID3D11ShaderResourceView* ShadowMapView() { return g_shm.srv; }

void ShadowMapSize(UINT* width, UINT* height) {
    *width = g_shm.width;
    *height = g_shm.height;
}

int DebugView() { return g_light_views && g_shown ? g_debug_view : 0; }


int ShadowLights(const PointLight** out) {
    *out = g_complete_points;
    return g_complete_count;
}

int GetPointLights(PointLight* out, bool ground) {
    const bool previous = ground && g_points_frame != g_frame_id;
    const PointLight* points = previous ? g_complete_points : g_points;
    const int n = previous ? g_complete_count : g_points_frame == g_frame_id ? g_point_count : 0;
    // The projected terrain image already includes its light and
    // falloff. Adding the cone over it fills in the whole beam.
    int used = 0;
    for (int i = 0; i < n; ++i)
        if (!ground || !points[i].projector) out[used++] = points[i];
    return used;
}

// Draw time. GameOS copies the vertices into its own batches and reuses
// them, so a specular colour can hold a normal it was never given (a
// sprite, the letterbox bars): only vertices carrying the mark (diffuse
// alpha 0xFE, set by the transform hook where the game had 0xFF) are ours,
// and their alpha goes back to 0xFF. For those, the light the per-pixel
// shading does not model (the 'Mech's projected light and shadow, other
// local lights), worked out at the mesh's own vertices when it was
// transformed (ComputeResiduals), replaces the vertex colour, encoded
// 0.5 + d / 2, and the shader adds it to the per-pixel sun and ambient.
// Everything else gets a white specular colour (no normal) and keeps the
// game's colour.
DWORD CheckNormals(BYTE* vertices, UINT stride, UINT diffuse_at, UINT spec_at, DWORD count, bool* projected) {
    *projected = false;
    if (!g_frame_valid) {
        return 0;
    }
    DWORD kept = 0;
    BYTE* v = vertices;
    for (DWORD i = 0; i < count; ++i, v += stride) {
        DWORD& spec = *reinterpret_cast<DWORD*>(v + spec_at);
        DWORD& diffuse = *reinterpret_cast<DWORD*>(v + diffuse_at);
        if (!Ours(diffuse, spec)) {
            spec |= 0xFFFFFFu;
            continue;
        }
        const float vis = static_cast<float>((diffuse >> 24) - kMarkBase) / (kMarkTop - kMarkBase);
        diffuse |= 0xFF000000u;
        float x = ((spec >> 16) & 255) / 127.5f - 1.0f;
        float y = ((spec >> 8) & 255) / 127.5f - 1.0f;
        float z = (spec & 255) / 127.5f - 1.0f;
        float len = sqrtf(x * x + y * y + z * z);
        ++g_checked;
        if (!(len > 0.05f)) {
            // A normal blended away (a clipped vertex between opposite
            // normals): no sun at this vertex, still ours.
            ++g_rejected;
            x = y = 0.0f;
            z = -1.0f;
            len = 1.0f;
            spec = (spec & 0xFF000000u) | 0x808000u;
        }
        // The other light, worked out at the mesh's own vertices and
        // carried through the game's clipping (ComputeResiduals); none for
        // a mesh lit by the sun and the ambient alone.
        DWORD encoded = 0xFF808080u;
        if (!g_resid_map.empty() || !g_resid_prev.empty()) {
            const ResidKey key = KeyOf(v, spec);
            auto it = g_resid_map.find(key);
            if (it == g_resid_map.end()) {
                it = g_resid_prev.find(key);
                if (it == g_resid_prev.end()) {
                    it = g_resid_map.end();
                }
            }
            if (it != g_resid_map.end()) {
                encoded = it->second;
                if (encoded & 0x01000000u) *projected = true;
                ++g_other_light;
            }
        }
        (void)vis;
        diffuse = (encoded & 0x00FFFFFFu) | (static_cast<DWORD>(vis * 255.0f + 0.5f) << 24);
        ++kept;
    }
    return kept;
}

// A draw that keeps the game's light (blended, alpha-tested): marked
// vertices get the game's alpha back (0xFF). True if any did.
bool UnmarkVertices(BYTE* vertices, UINT stride, UINT diffuse_at, UINT spec_at, DWORD count) {
    bool any = false;
    BYTE* v = vertices;
    for (DWORD i = 0; i < count; ++i, v += stride) {
        DWORD& diffuse = *reinterpret_cast<DWORD*>(v + diffuse_at);
        if (Ours(diffuse, *reinterpret_cast<const DWORD*>(v + spec_at))) {
            diffuse |= 0xFF000000u;
            any = true;
        }
    }
    return any;
}

bool AnyMarked(const BYTE* vertices, UINT stride, UINT diffuse_at, UINT spec_at, DWORD count) {
    const BYTE* v = vertices;
    for (DWORD i = 0; i < count; ++i, v += stride) {
        if (Ours(*reinterpret_cast<const DWORD*>(v + diffuse_at), *reinterpret_cast<const DWORD*>(v + spec_at))) {
            return true;
        }
    }
    return false;
}

// The game's light re-balanced ("Shaded", owner's choice 2026-12-10): less
// of it from the ambient, more from the sun's angle. lighting_strength 0
// keeps the game's own values (by day its sun saturates: lit faces white,
// the rest the ambient); 1 takes 55 % off the ambient and gives the sun what
// makes a face turned to it about as bright as the game's.
bool GetFrameLight(FrameLight* out) {
    if (!g_frame_valid) {
        return false;
    }
    *out = g_frame;
    auto lum = [](const float* c) { return 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2]; };
    const float s = g_strength;
    for (int k = 0; k < 3; ++k) {
        out->ambient[k] = g_frame.ambient[k] * (1.0f - 0.55f * s);
    }
    const float sun = lum(g_frame.sun);
    if (sun > 1e-6f) {
        const float room = max(0.0f, 1.0f + 0.1f * s - lum(out->ambient));
        const float k = s > 0.0f ? min(1.0f, room / sun) : 1.0f;
        for (int i = 0; i < 3; ++i) {
            out->sun[i] = g_frame.sun[i] * k;
        }
    }
    return true;
}

bool GetInsetCamera(const RECT& bounds, FrameLight* out) {
    if (g_inset_frame != g_frame_id || !g_inset.fx || !g_inset.fy ||
        fabsf(g_inset.cx - .5f*(bounds.left + bounds.right)) > 3 ||
        fabsf(g_inset.cy - .5f*(bounds.top + bounds.bottom)) > 3) return false;
    *out = g_inset;
    return true;
}

void NoteVertices(const DWORD* specular, UINT stride, DWORD count) {
    if (!g_light_log || mw4ddraw::ShellMode() != 0) {
        return;
    }
    Stats& s = g_stats;
    const BYTE* p = reinterpret_cast<const BYTE*>(specular);
    for (DWORD i = 0; i < count; ++i, p += stride) {
        const DWORD rgb = *reinterpret_cast<const DWORD*>(p) & 0xFFFFFF;
        ++s.spec_vertices;
        if (rgb == 0xFFFFFF) {
            ++s.spec_white;
        } else if (rgb == 0) {
            ++s.spec_black;
        } else {
            ++s.spec_other;
            bool known = false;
            for (int k = 0; k < s.spec_samples; ++k) {
                known = known || s.spec_sample[k] == rgb;
            }
            if (!known && s.spec_samples < 4) {
                s.spec_sample[s.spec_samples++] = rgb;
            }
        }
    }
}

// Two batched draws using the same solid rectangles as the look badge.
// Spell out the state so it is readable without distinguishing colours.
static void ComparisonBadge(mw4d3d11::GpuTexture* frame, const RECT& area, const RECT& badge, bool on) {
    static const char enabled[][23] = {
        "#### ####   ###  #   #",
        "#    #  #  #   # ##  #",
        "###  ####  #   # # # #",
        "#       #  #   # #  ##",
        "#    ####   ###  #   #",
    };
    static const char disabled[][27] = {
        "#### ####   ###  #### ####",
        "#    #  #  #   # #    #",
        "###  ####  #   # ###  ###",
        "#       #  #   # #    #",
        "#    ####   ###  #    #",
    };
    const int scale = max(2L, (badge.bottom - badge.top) / 9);
    const int x = badge.right + 3 * scale;
    const int y = (badge.top + badge.bottom - 5 * scale) / 2;
    RECT bg = {x, y, x + (on ? 22 : 26) * scale, y + 5 * scale};
    mw4d3d11::FillRects(frame, area, &bg, 1, 2 * scale, 0x101010);
    RECT ink[5 * 26];
    int count = 0;
    for (int row = 0; row < 5; ++row) {
        const char* line = on ? enabled[row] : disabled[row];
        for (int col = 0; line[col]; ++col) {
            if (line[col] == '#') {
                const int left = x + col * scale;
                ink[count++] = {left, y + row * scale, left + scale, y + (row + 1) * scale};
            }
        }
    }
    mw4d3d11::FillRects(frame, area, ink, count, 0, on ? 0x70FF90 : 0xDDDDDD);
}

void OnPresent(mw4d3d11::GpuTexture* frame, const RECT& area) {
    Init();
    ResetWritten();
    g_mesh_keys.clear();
    g_known_casters.swap(g_seen_casters);
    g_seen_casters.clear();
    std::swap(g_complete, g_capturing);
    g_complete_light = g_frame;
    g_complete_count = Comparison() ? GetPointLights(g_complete_points, false) : 0;
    for (auto* batch : {&g_capturing.units, &g_capturing.structures}) {
        batch->vertices.clear();
        batch->indices.clear();
    }
    ++g_frame_id;
    ApplyView();
    // The upscaled textures on the same switch (no hd_textures_key).
    const bool textures = mw4hdtex::Linked() && mw4hdtex::PackLoaded();
    if (!g_any && !textures) {
        return;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    const bool down = pid == GetCurrentProcessId() && (GetAsyncKeyState(g_vk) & 0x8000) &&
                      (!g_need_ctrl || (GetAsyncKeyState(VK_CONTROL) & 0x8000));
    bool requested = false;
    bool compare_requested = false;
    if (g_automation) {
        const std::wstring comparison = GameDir() + L"mw4hook-comparison.req";
        compare_requested = GetFileAttributesW(comparison.c_str()) != INVALID_FILE_ATTRIBUTES &&
                            DeleteFileW(comparison.c_str());
        // With the textures linked, their request file switches the look too.
        for (const wchar_t* name : {L"mw4hook-effects.req", L"mw4hook-hdtex.req"}) {
            if (!textures && wcscmp(name, L"mw4hook-hdtex.req") == 0) {
                continue;  // the textures' own switch: hdtex_pack.cpp
            }
            const std::wstring req = GameDir() + name;
            if (GetFileAttributesW(req.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileW(req.c_str());
                requested = true;
            }
        }
    }
    const bool f9 = pid == GetCurrentProcessId() && (GetAsyncKeyState(VK_F9) & 0x8000) &&
                    (GetAsyncKeyState(VK_CONTROL) & 0x8000);
    if ((f9 && !g_f9_down && g_vk != VK_F9) || compare_requested) {
        if (!compare_requested && g_light_views && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
            static const char* const kNames[] = {"lighting", "normals", "sun term", "other light",
                                                 "terrain shadow"};
            g_debug_view = (g_debug_view + 1) % 5;
            g_badge_until = GetTickCount() + 2500;
            Log("effects: debug view %d (%s)\n", g_debug_view, kNames[g_debug_view]);
        } else {
            if (Lighting() && !DebugView()) g_comparison = !g_comparison;
            g_badge_until = GetTickCount() + 2500;
            Log("effects: F9 lighting and shadows %s\n", Comparison() ? "on" : "off");
        }
    }
    g_f9_down = f9;
    if ((down && !g_key_down) || requested) {
        g_shown = !g_shown;
        g_badge_until = GetTickCount() + 2500;
        Log("effects: %s\n", g_shown ? "on" : "off (the original look)");
    }
    g_key_down = down;
    if (textures) {
        mw4hdtex::FollowLook(g_shown);
    }
    // A small square for a moment after a switch. One switch for the whole
    // look: top-left, green = on, grey = off. Effects alone: right of the
    // textures' square, amber = on.
    if (static_cast<LONG>(g_badge_until - GetTickCount()) > 0) {
        const int s = (area.bottom - area.top) / 30 + 8;
        const int x = textures ? area.left + s / 2 : area.left + s / 2 + s + s / 2;
        RECT r = {x, area.top + s / 2, x + s, area.top + s / 2 + s};
        mw4d3d11::FillRects(frame, area, &r, 1, 2, 0x101010);
        mw4d3d11::FillRects(frame, area, &r, 1, 0,
                            !g_shown ? 0x909090 : textures ? 0x40FF40 : 0xFFB030);
        ComparisonBadge(frame, area, r, Comparison());
        // The debug view's number: that many small squares under the badge.
        for (int k = 0; k < DebugView(); ++k) {
            RECT d = {x + k * (s / 4 + 2), r.bottom + 4, x + k * (s / 4 + 2) + s / 4, r.bottom + 4 + s / 4};
            mw4d3d11::FillRects(frame, area, &d, 1, 0, 0x30B0FF);
        }
    }
}

}  // namespace mw4fx
