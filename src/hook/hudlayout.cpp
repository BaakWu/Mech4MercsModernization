// HUD panels keep their 4:3 shape on wide screens (issue #43).
//
// The mission HUD is laid out in an 800x600 space. Every HUD helper turns
// those coordinates into pixels with two factors the HUD sets each frame
// (3.1c 0x00561CCB): width / 800 and height / 600. On a 4:3 screen they are
// equal; on a wider one the panels are pulled sideways (at 2560x1080 by
// 3.2 / 1.8 = 1.78).
//
// Each HUD component draws itself through vtable slot 0 (the HUD's loop,
// 0x00636C63). This module wraps that slot. While a fixed panel draws, the
// width factor is set to the height factor, so everything the game computes
// for it (positions, sizes, its font scale, the target camera's viewport)
// comes out in 4:3 proportions, as if the screen were 800 * sy wide. Its
// vertices are then moved sideways by a whole number of pixels to keep the
// panel against its side of the screen:
//
//   d = a * (W - 800 * sy)     a = 0 (left), 1/2 (centre), 1 (right)
//
// A pure translation keeps text and images pixel for pixel as drawn. The
// HUD's vertices reach Direct3D through four GameOS functions (lines,
// triangles, quads, fans) and the text glyph quad, which are detoured. Its
// textured images (panel art, paper doll, radar) are queued (0x00562260) and
// drawn after the component loop (0x00561E00); each queued image remembers
// the panel that queued it and is drawn with that panel's settings.
//
// Components that mark things in the world (reticle, target brackets, nav and
// target arrows) are left alone. 4:3 and narrower screens are unchanged.
//
// [hud] aspect=0 turns it off. [debug] hud_trace=1 logs one frame of the
// HUD's draws per mw4hook-hudtrace.req file; [debug] hud_anchor_<Class>=
// left|center|right|none overrides a component's anchor (test aid).
#include "hook.h"

#include <cmath>
#include <cstring>
#include <intrin.h>

namespace mw4hook {
namespace {

// gos_VERTEX (FVF 0x1C4: XYZRHW | DIFFUSE | SPECULAR | TEX1).
struct GosVertex {
    float x, y, z, rhw;
    DWORD argb, frgb;
    float u, v;
};
static_assert(sizeof(GosVertex) == 0x20, "gos_VERTEX");

enum Anchor { kNone, kLeft, kCenter, kRight };

struct HudClass {
    const char* name;  // RTTI name, e.g. "HUDDamage"
    Anchor anchor;
    void** vtable = nullptr;
    void* original = nullptr;  // vtable[0], __thiscall void Draw()
};

HudClass g_classes[] = {
    {"HUDChat", kNone},
    {"HUDScore", kNone},
    {"HUDCamera", kLeft},
    {"HUDWeapon", kRight},
    {"HUDDamage", kRight},
    {"HUDTargetDamage", kLeft},
    {"HUDNav", kCenter},
    {"HUDTargetArrow", kNone},
    {"HUDClock", kNone},
    {"HUDInfo", kNone},
    {"HUDTorsoBar", kCenter},
    {"HUDZoom", kNone},
    {"HUDHeat", kCenter},
    {"HUDJump", kCenter},
    {"HUDCoolant", kCenter},
    {"HUDSpeed", kCenter},
    {"HUDMP", kNone},
    {"HUDHelpArrow", kNone},
    {"HUDReticle", kNone},
    {"HUDMap", kCenter},
    {"HUDHelp", kNone},
    {"HUDComm", kLeft},
    {"HUDTimer", kNone},
    {"HUDObjective", kNone},
    {"GUIRadarManager", kNone},  // the radar: sizes itself for the screen shape already
};
constexpr int kClassCount = sizeof(g_classes) / sizeof(g_classes[0]);

volatile DWORD* g_screen_w = nullptr;  // GameOS Environment.screenWidth
volatile DWORD* g_screen_h = nullptr;
float* g_scale_x = nullptr;  // width / 800
float* g_scale_y = nullptr;  // height / 600

bool g_aspect = false;  // [hud] aspect
int g_current = -1;     // component being drawn (index into g_classes), or -1
bool g_in_glyph = false;  // inside the text glyph quad (it may call DrawQuads)

// ---------------------------------------------------------------------------
// Trace ([debug] hud_trace): one frame's bounding boxes per component, and
// per call chain for draws outside the components.

bool g_trace_enabled = false;
bool g_tracing = false;
int g_trace_first = -1;
DWORD g_trace_check = 0;
wchar_t g_trace_req[MAX_PATH];
struct Box {
    float x0, y0, x1, y1;
    int verts, calls;
};
Box g_boxes[kClassCount];
struct Site {
    DWORD chain[4];
    Box box;
};
Site g_sites[128];
int g_site_count = 0;
DWORD g_stack_hint = 0;  // stack pointer at the draw hook

const Box kEmptyBox = {1e9f, 1e9f, -1e9f, -1e9f, 0, 0};

bool LooksLikeReturn(DWORD a) {
    if (a < 0x401000 || a >= 0x76B000) {
        return false;
    }
    const auto* p = reinterpret_cast<const unsigned char*>(a);
    __try {
        return p[-5] == 0xE8 || (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) ||
               (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) ||
               (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void TraceVertices(const GosVertex* v, int n) {
    Box* target = g_current >= 0 ? &g_boxes[g_current] : nullptr;
    if (!target && g_stack_hint) {
        const DWORD* sp = reinterpret_cast<const DWORD*>(g_stack_hint);
        DWORD chain[4] = {};
        int found = 0;
        for (int i = 0; i < 200 && found < 4; ++i) {
            if (LooksLikeReturn(sp[i])) {
                chain[found++] = sp[i];
            }
        }
        for (int i = 0; i < g_site_count && !target; ++i) {
            if (memcmp(g_sites[i].chain, chain, sizeof(chain)) == 0) {
                target = &g_sites[i].box;
            }
        }
        if (!target && g_site_count < 128) {
            Site& site = g_sites[g_site_count++];
            memcpy(site.chain, chain, sizeof(chain));
            site.box = kEmptyBox;
            target = &site.box;
        }
    }
    if (!target) {
        return;
    }
    ++target->calls;
    target->verts += n;
    for (int i = 0; i < n; ++i) {
        target->x0 = v[i].x < target->x0 ? v[i].x : target->x0;
        target->y0 = v[i].y < target->y0 ? v[i].y : target->y0;
        target->x1 = v[i].x > target->x1 ? v[i].x : target->x1;
        target->y1 = v[i].y > target->y1 ? v[i].y : target->y1;
    }
}

void LogBox(const char* label, const Box& b) {
    Log("hudtrace: %-40s calls %3d verts %5d px %7.1f,%7.1f - %7.1f,%7.1f (%6.1f x %6.1f)\n",
        label, b.calls, b.verts, b.x0, b.y0, b.x1, b.y1, b.x1 - b.x0, b.y1 - b.y0);
}

void FlushTrace() {
    Log("hudtrace: frame %lux%lu sx %.4f sy %.4f aspect %s\n", g_screen_w ? *g_screen_w : 0,
        g_screen_h ? *g_screen_h : 0, g_scale_x ? *g_scale_x : 0.0f,
        g_scale_y ? *g_scale_y : 0.0f, g_aspect ? "on" : "off");
    for (int i = 0; i < kClassCount; ++i) {
        if (g_boxes[i].calls) {
            LogBox(g_classes[i].name, g_boxes[i]);
        }
    }
    for (int i = 0; i < g_site_count; ++i) {
        char label[64];
        wsprintfA(label, "%08lX<%08lX<%08lX<%08lX", g_sites[i].chain[0], g_sites[i].chain[1],
                  g_sites[i].chain[2], g_sites[i].chain[3]);
        LogBox(label, g_sites[i].box);
    }
}

void StartOrFinishTrace(int index) {
    if (g_tracing && index == g_trace_first) {
        FlushTrace();
        g_tracing = false;
    }
    const DWORD now = GetTickCount();
    if (!g_tracing && now - g_trace_check > 500) {
        g_trace_check = now;
        if (GetFileAttributesW(g_trace_req) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(g_trace_req);
            for (Box& b : g_boxes) {
                b = kEmptyBox;
            }
            g_site_count = 0;
            g_tracing = true;
            g_trace_first = index;
        }
    }
}

// ---------------------------------------------------------------------------
// The remap.

// The sideways move, in whole pixels, of the panel being drawn (0 when
// nothing applies: no panel, a world marker, or a 4:3/narrower screen).
float g_shift = 0.0f;
bool g_squeezed = false;  // the width factor is currently the height factor
float g_saved_scale_x = 0.0f;

// Enters panel |index| (-1: none): the width factor becomes the height factor
// and the panel's shift is set. Returns the state to restore.
struct PanelState {
    int current;
    float shift;
    bool squeezed;
};
PanelState EnterPanel(int index) {
    const PanelState saved = {g_current, g_shift, g_squeezed};
    g_current = index;
    const Anchor a = index >= 0 ? g_classes[index].anchor : kNone;
    const float sy = *g_scale_y;
    const float sx = g_squeezed ? g_saved_scale_x : *g_scale_x;
    if (!g_aspect || a == kNone || sy <= 0.0f || !(sx > sy * 1.001f)) {
        if (g_squeezed) {
            *g_scale_x = g_saved_scale_x;
            g_squeezed = false;
        }
        g_shift = 0.0f;
        return saved;
    }
    const float w = static_cast<float>(*g_screen_w);
    const float f = a == kLeft ? 0.0f : (a == kCenter ? 0.5f : 1.0f);
    const float d = f * (w - 800.0f * sy);
    g_shift = static_cast<float>(static_cast<int>(d + 0.5f));
    if (!g_squeezed) {
        g_saved_scale_x = sx;
        g_squeezed = true;
    }
    *g_scale_x = sy;
    return saved;
}
void LeavePanel(const PanelState& saved) {
    if (saved.squeezed) {
        *g_scale_x = *g_scale_y;
        g_squeezed = true;
    } else if (g_squeezed) {
        *g_scale_x = g_saved_scale_x;
        g_squeezed = false;
    }
    g_current = saved.current;
    g_shift = saved.shift;
}

GosVertex g_buffer[4096];

// The vertices to draw: a moved copy, or |v| itself when nothing applies.
const GosVertex* Remap(const GosVertex* v, int n) {
    if (g_tracing) {
        TraceVertices(v, n);
    }
    if (g_shift == 0.0f || n <= 0 || n > 4096) {
        return v;
    }
    for (int i = 0; i < n; ++i) {
        g_buffer[i] = v[i];
        g_buffer[i].x = v[i].x + g_shift;
    }
    return g_buffer;
}

// ---------------------------------------------------------------------------
// GameOS draw and text functions (stdcall).

using DrawList_t = void(__stdcall*)(const GosVertex*, int);
using DrawGlyph_t = void(__stdcall*)(const GosVertex*);
DrawList_t g_draw_lines = nullptr;
DrawList_t g_draw_triangles = nullptr;
DrawList_t g_draw_quads = nullptr;
DrawList_t g_draw_fans = nullptr;
DrawGlyph_t g_draw_glyph = nullptr;

inline bool Active() { return g_shift != 0.0f || g_tracing; }

// Smooth HUD lines ([hud] smooth): Direct3D 7 draws a line as a hard
// 1-pixel staircase, which is what made the radar's twist lines, the reticle
// and the panel diagonals jagged. In the HUD each line is drawn instead as a
// thin quad with a solid core and soft edges whose alpha falls to 0, with
// GameOS' alpha blending on for the draw (state 0xD: 3 = blend), so it keeps
// the weight of a 1-pixel line without the steps.
bool g_smooth = false;
using SetRenderState_t = void(__stdcall*)(int, DWORD);
SetRenderState_t g_set_render_state = nullptr;
DWORD* g_render_states = nullptr;  // GameOS' current values, by state
constexpr int kStateAlphaMode = 0xD;
constexpr DWORD kAlphaBlend = 3;
constexpr float kCore = 0.1f;     // solid half-width, pixels
constexpr float kFringe = 0.9f;   // where the soft edge reaches alpha 0
constexpr float kEndExtend = 0.5f;  // a line covers its end pixels

GosVertex g_line_quads[12 * 256];

inline GosVertex Offset(const GosVertex& p, float dx, float dy, float alpha) {
    GosVertex q = p;
    q.x += dx;
    q.y += dy;
    const DWORD a = static_cast<DWORD>((p.argb >> 24) * alpha + 0.5f);
    q.argb = (p.argb & 0x00FFFFFF) | (a << 24);
    return q;
}

void DrawSmoothLines(const GosVertex* v, int n) {
    const DWORD saved_alpha = g_render_states[kStateAlphaMode];
    g_set_render_state(kStateAlphaMode, kAlphaBlend);
    int count = 0;
    for (int i = 0; i + 1 < n; i += 2) {
        GosVertex a = v[i];
        GosVertex b = v[i + 1];
        float dx = b.x - a.x, dy = b.y - a.y;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len < 0.01f) {
            dx = 1.0f;
            dy = 0.0f;
        } else {
            dx /= len;
            dy /= len;
        }
        a.x -= dx * kEndExtend;
        a.y -= dy * kEndExtend;
        b.x += dx * kEndExtend;
        b.y += dy * kEndExtend;
        const float nx = -dy, ny = dx;  // unit normal
        // A horizontal or vertical segment stays a plain 1-pixel line.
        const bool straight = std::fabs(dx) < 0.01f || std::fabs(dy) < 0.01f;
        const float core = straight ? 0.5f : kCore;
        const float fringe = straight ? 0.5f : kFringe;
        GosVertex* q = &g_line_quads[count * 12];
        // Core.
        q[0] = Offset(a, nx * core, ny * core, 1.0f);
        q[1] = Offset(b, nx * core, ny * core, 1.0f);
        q[2] = Offset(b, -nx * core, -ny * core, 1.0f);
        q[3] = Offset(a, -nx * core, -ny * core, 1.0f);
        // Soft edges.
        q[4] = Offset(a, nx * fringe, ny * fringe, 0.0f);
        q[5] = Offset(b, nx * fringe, ny * fringe, 0.0f);
        q[6] = Offset(b, nx * core, ny * core, 1.0f);
        q[7] = Offset(a, nx * core, ny * core, 1.0f);
        q[8] = Offset(a, -nx * core, -ny * core, 1.0f);
        q[9] = Offset(b, -nx * core, -ny * core, 1.0f);
        q[10] = Offset(b, -nx * fringe, -ny * fringe, 0.0f);
        q[11] = Offset(a, -nx * fringe, -ny * fringe, 0.0f);
        if (++count == 256) {
            g_draw_quads(g_line_quads, count * 12);
            count = 0;
        }
    }
    if (count) {
        g_draw_quads(g_line_quads, count * 12);
    }
    g_set_render_state(kStateAlphaMode, saved_alpha);
}

void __stdcall Hook_DrawLines(const GosVertex* v, int n) {
    g_stack_hint = reinterpret_cast<DWORD>(_AddressOfReturnAddress());
    const GosVertex* use = Active() ? Remap(v, n) : v;
    // Horizontal and vertical lines have no steps: drawn as they are.
    bool slanted = false;
    for (int i = 0; i + 1 < n && !slanted; i += 2) {
        slanted = std::fabs(use[i].x - use[i + 1].x) > 0.5f && std::fabs(use[i].y - use[i + 1].y) > 0.5f;
    }
    if (g_smooth && g_current >= 0 && slanted) {
        DrawSmoothLines(use, n);
        return;
    }
    g_draw_lines(use, n);
}
const DWORD* States() { return g_render_states; }

void __stdcall Hook_DrawTriangles(const GosVertex* v, int n) {
    g_stack_hint = reinterpret_cast<DWORD>(_AddressOfReturnAddress());
    const GosVertex* use = Active() ? Remap(v, n) : v;
    g_draw_triangles(use, n);
    MovieDraw(use, n, States());  // after the draw: the proxy snapshots it
}
void __stdcall Hook_DrawQuads(const GosVertex* v, int n) {
    g_stack_hint = reinterpret_cast<DWORD>(_AddressOfReturnAddress());
    const GosVertex* use = !g_in_glyph && Active() ? Remap(v, n) : v;
    g_draw_quads(use, n);
    if (!g_in_glyph) {
        MovieDraw(use, n, States());
    }
}
void __stdcall Hook_DrawFans(const GosVertex* v, int n) {
    g_stack_hint = reinterpret_cast<DWORD>(_AddressOfReturnAddress());
    const GosVertex* use = Active() ? Remap(v, n) : v;
    g_draw_fans(use, n);
    MovieDraw(use, n, States());
}
// 3D viewports (0x488DA0, cdecl): every camera sets its viewport as
// fractions of the screen; the horizontal edges are the second and fourth
// arguments. The HUD's small 3D views (the target camera in the target
// panel, the zoom window) get the same treatment as the panels: a view that
// does not span the screen keeps its 4:3 width against its side, decided by
// where it sits (left half, right half, or across the centre).
using SetViewport_t = void(__cdecl*)(float, float, float, float);
SetViewport_t g_set_viewport = nullptr;

float ViewportEdge(float x, float anchor, float k, float w) {
    const float px = (anchor + (x - anchor) * k) * w;
    return static_cast<float>(static_cast<int>(px + 0.5f)) / w;
}

void __cdecl Hook_SetViewport(float a1, float a2, float a3, float a4) {
    if (g_tracing && (a2 != 1.0f || a4 != 0.0f)) {
        const DWORD* sp = reinterpret_cast<const DWORD*>(_AddressOfReturnAddress());
        DWORD chain[4] = {};
        int found = 0;
        for (int i = 0; i < 200 && found < 4; ++i) {
            if (LooksLikeReturn(sp[i])) {
                chain[found++] = sp[i];
            }
        }
        Log("hudtrace: viewport %.4f %.4f %.4f %.4f from %08lX<%08lX<%08lX<%08lX\n", a1, a2, a3,
            a4, chain[0], chain[1], chain[2], chain[3]);
    }
    const float w = g_screen_w ? static_cast<float>(*g_screen_w) : 0.0f;
    const float h = g_screen_h ? static_cast<float>(*g_screen_h) : 0.0f;
    const float lo = a2 < a4 ? a2 : a4;
    const float hi = a2 < a4 ? a4 : a2;
    if (g_aspect && w > 0.0f && h * 4.0f < w * 2.997f && hi - lo < 0.999f && hi > lo) {
        const float k = (h * 4.0f) / (w * 3.0f);
        const float anchor = hi <= 0.5f ? 0.0f : (lo >= 0.5f ? 1.0f : 0.5f);
        a2 = ViewportEdge(a2, anchor, k, w);
        a4 = ViewportEdge(a4, anchor, k, w);
    }
    g_set_viewport(a1, a2, a3, a4);
}

// A text glyph. The function adjusts its four vertices in place before it
// draws them (or passes them to DrawQuads), so a moved glyph gets a copy.
void __stdcall Hook_DrawGlyph(const GosVertex* v) {
    g_stack_hint = reinterpret_cast<DWORD>(_AddressOfReturnAddress());
    GosVertex copy[4];
    const GosVertex* use = v;
    if (Active()) {
        const GosVertex* r = Remap(v, 4);
        if (r != v) {
            memcpy(copy, r, sizeof(copy));
            use = copy;
        }
    }
    GosVertex drawn[4];  // the glyph function adjusts its vertices in place
    memcpy(drawn, use, sizeof(drawn));
    g_in_glyph = true;
    g_draw_glyph(use);
    g_in_glyph = false;
    MovieDraw(drawn, 4, States());
}

// ---------------------------------------------------------------------------
// Queued HUD images: each queued item remembers the panel that queued it.

struct QueueVector {
    void** begin;
    void** end;
    void** capacity;
};
QueueVector** g_queue = nullptr;
struct QueuedItem {
    void* item;
    int panel;
};
QueuedItem g_queued[1024];
int g_queued_count = 0;

using Image_t = void(__thiscall*)(void*, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD);
Image_t g_queue_image = nullptr;  // 0x562260
Image_t g_draw_image = nullptr;   // 0x5624D0, the flush's per-item draw

void __fastcall Hook_QueueImage(void* self, void*, DWORD a1, DWORD a2, DWORD a3, DWORD a4,
                                DWORD a5, DWORD a6) {
    QueueVector* q = *g_queue;
    void** before = q ? q->end : nullptr;
    g_queue_image(self, a1, a2, a3, a4, a5, a6);
    q = *g_queue;
    if (g_current >= 0 && q && q->end != before && q->end > q->begin) {
        if (g_queued_count == 1024) {
            g_queued_count = 0;  // stale records (never flushed); start over
        }
        g_queued[g_queued_count++] = {q->end[-1], g_current};
    }
}

// Replaces the flush loop's call of the per-item draw; |a2| is the item.
void __fastcall Hook_DrawQueuedImage(void* self, void*, DWORD a1, DWORD a2, DWORD a3, DWORD a4,
                                     DWORD a5, DWORD a6) {
    int panel = -1;
    for (int i = 0; i < g_queued_count; ++i) {
        if (g_queued[i].item == reinterpret_cast<void*>(a2)) {
            panel = g_queued[i].panel;
            g_queued[i] = g_queued[--g_queued_count];
            break;
        }
    }
    const PanelState saved = EnterPanel(panel);
    g_draw_image(self, a1, a2, a3, a4, a5, a6);
    LeavePanel(saved);
}

// ---------------------------------------------------------------------------
// Component draw (vtable slot 0).

using Draw_t = void(__thiscall*)(void*);

void __fastcall Hook_ComponentDraw(void* self, void*) {
    void** vtable = *static_cast<void***>(self);
    int index = -1;
    for (int i = 0; i < kClassCount; ++i) {
        if (g_classes[i].vtable == vtable) {
            index = i;
            break;
        }
    }
    if (index < 0) {
        return;  // not reached: only the wrapped vtables point here
    }
    if (g_trace_enabled) {
        StartOrFinishTrace(index);
    }
    const PanelState saved = EnterPanel(index);
    reinterpret_cast<Draw_t>(g_classes[index].original)(self);
    LeavePanel(saved);
}

// ---------------------------------------------------------------------------
// Finding the component vtables through the game's RTTI.

// The image's committed, readable ranges. The packed executable has a single
// section holding code, RTTI data and vtables alike.
struct Range {
    unsigned char* start;
    size_t size;
};
Range g_data[64];
int g_data_count = 0;

void FindImageRanges() {
    auto* base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    unsigned char* p = base;
    unsigned char* end = base + nt->OptionalHeader.SizeOfImage;
    g_data_count = 0;
    while (p < end && g_data_count < 64) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(p, &info, sizeof(info)) != sizeof(info)) {
            break;
        }
        unsigned char* next = static_cast<unsigned char*>(info.BaseAddress) + info.RegionSize;
        const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY;
        if (info.State == MEM_COMMIT && (info.Protect & readable) &&
            !(info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
            unsigned char* stop = next < end ? next : end;
            g_data[g_data_count++] = {p, static_cast<size_t>(stop - p)};
        }
        p = next;
    }
}

// ".?AV<name>@MechWarrior4@@" (type descriptor + 8) -> the complete object
// locator that names it (signature 0, offset 0) -> the one vtable whose slot
// -1 points to that locator. Three passes over the image for all classes
// together.
void FindVtables() {
    DWORD descriptor[kClassCount] = {};
    int names[kClassCount] = {};
    char mangled[kClassCount][64];
    size_t len[kClassCount];
    for (int c = 0; c < kClassCount; ++c) {
        wsprintfA(mangled[c], ".?AV%s@MechWarrior4@@", g_classes[c].name);
        len[c] = strlen(mangled[c]) + 1;
    }
    for (int s = 0; s < g_data_count; ++s) {
        __try {
            unsigned char* p = g_data[s].start;
            const size_t n = g_data[s].size;
            for (size_t i = 8; i + 64 <= n; ++i) {
                if (p[i] != '.' || p[i + 1] != '?' || p[i + 2] != 'A' || p[i + 3] != 'V' ||
                    (p[i + 4] != 'H' && p[i + 4] != 'G')) {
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
    for (int s = 0; s < g_data_count; ++s) {
        __try {
            auto* p = reinterpret_cast<DWORD*>(g_data[s].start);
            const size_t n = g_data[s].size / 4;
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
    for (int s = 0; s < g_data_count; ++s) {
        __try {
            auto* p = reinterpret_cast<DWORD*>(g_data[s].start);
            const size_t n = g_data[s].size / 4;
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

bool PatchSlot(void** slot, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        return false;
    }
    *slot = value;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

// [debug] hud_anchor_<Class>=left|center|right|none.
void ReadAnchorOverrides() {
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
    wchar_t* slash = len ? wcsrchr(path, L'\\') : nullptr;
    if (!slash) {
        return;
    }
    wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"mw4hook.ini");
    for (HudClass& c : g_classes) {
        wchar_t key[64];
        wsprintfW(key, L"hud_anchor_%S", c.name);
        wchar_t value[16];
        GetPrivateProfileStringW(L"debug", key, L"", value, 16, path);
        if (!value[0]) {
            continue;
        }
        c.anchor = _wcsicmp(value, L"left") == 0     ? kLeft
                   : _wcsicmp(value, L"center") == 0 ? kCenter
                   : _wcsicmp(value, L"right") == 0  ? kRight
                                                     : kNone;
        Log("hudlayout: %s anchor %S (test override)\n", c.name, value);
    }
}

}  // namespace

// Installs the HUD layout hooks once the unpacked code is present. Returns
// true when done (installed, or permanently unavailable).
bool InstallHudLayoutHooks() {
    const Config& config = GetConfig();
    g_trace_enabled = config.debug_hud_trace;
    g_aspect = config.hud_aspect;
    // With the HUD features off the draw detours still report the movies'
    // boxes (movies.cpp, issue #52).
    const bool hud = g_aspect || config.hud_smooth || g_trace_enabled;
    // HUD frame setup: fild [screenWidth]; ...; fmul [1/800]; ...; fstp [sx];
    // fild [screenHeight]; fmul [1/600]; fstp [sy].
    unsigned char* setup = FindUnique(
        "HUD scale", "DB 05 ?? ?? ?? ?? 8B 54 24 14 8B 44 24 18 6A 0C 89 15 ?? ?? ?? ?? D8 0D "
                     "?? ?? ?? ?? A3 ?? ?? ?? ?? D9 1D ?? ?? ?? ?? DB 05 ?? ?? ?? ?? D8 0D ?? ?? "
                     "?? ?? D9 1D");
    if (!setup) {
        return false;  // not unpacked yet (or not this build); retry
    }
    auto addr = [](unsigned char* p) { return *reinterpret_cast<DWORD*>(p); };
    g_screen_w = reinterpret_cast<volatile DWORD*>(addr(setup + 2));
    g_scale_x = reinterpret_cast<float*>(addr(setup + 35));
    g_screen_h = reinterpret_cast<volatile DWORD*>(addr(setup + 41));
    g_scale_y = reinterpret_cast<float*>(addr(setup + 53));

    // GameOS draw functions: each starts with "mov al, [render-states-dirty];
    // test al, al; jz +5; call flush".
    unsigned char* lines = FindUnique(
        "gos_DrawLines", "A0 ?? ?? ?? ?? 84 C0 74 05 E8 ?? ?? ?? ?? 8B 54 24 08 A1 ?? ?? ?? ?? 6A "
                         "00 52 8B 54 24 0C 8B 08 52 68 C4 01 00 00 6A 02 50 FF 51 64");
    unsigned char* triangles = FindUnique(
        "gos_DrawTriangles", "A1 ?? ?? ?? ?? 85 C0 75 13 A0 ?? ?? ?? ?? 84 C0 74 05 E8 ?? ?? ?? "
                             "?? A1 ?? ?? ?? ?? 8B 54 24 08 8B 08 6A 00 52 8B 54 24 0C 52 68 C4 "
                             "01 00 00 6A 04");
    unsigned char* quads = FindUnique(
        "gos_DrawQuads", "A0 ?? ?? ?? ?? 84 C0 74 05 E8 ?? ?? ?? ?? 56 8B 74 24 0C 81 FE 80 00 00 "
                         "00 57 7D");
    unsigned char* fans = FindUnique(
        "gos_DrawFans", "A0 ?? ?? ?? ?? 84 C0 74 05 E8 ?? ?? ?? ?? 8B 54 24 08 A1 ?? ?? ?? ?? 6A "
                        "00 52 8B 54 24 0C 8B 08 52 68 C4 01 00 00 6A 06 50 FF 51 64");
    unsigned char* glyph =
        FindUnique("text glyph quad", "51 A0 ?? ?? ?? ?? 56 8B 74 24 0C A8 40 0F 84");
    // HUD image queue (thiscall, 6 arguments) and its vector; the flush
    // loop's call of the per-item draw.
    unsigned char* queue =
        FindUnique("HUD image queue", "53 55 56 8B 74 24 18 57 8B E9 D9 06 D9 E1 D9 05");
    unsigned char* queue_vector = FindUnique("HUD image queue vector",
                                             "8B 35 ?? ?? ?? ?? 89 44 24 1C 8B 7E 04 8B 4E 08");
    unsigned char* flush_call =
        FindUnique("HUD image flush call", "8B 48 20 50 52 E8 ?? ?? ?? ?? 8B 06 50 E8");
    unsigned char* render_state = FindUnique(
        "gos_SetRenderState", "8B 4C 24 04 8B 44 24 08 83 F9 12 75 1B 85 C0 74 17 8B D0 81 E2 00 "
                              "00 00 FF");
    unsigned char* viewport = FindUnique(
        "3D viewport", "DB 05 ?? ?? ?? ?? D9 44 24 10 D8 64 24 08 D8 C9 D9 1D ?? ?? ?? ?? DB 05");
    if (!lines || !triangles || !quads || !fans || !glyph || !queue || !queue_vector ||
        !flush_call || !viewport || !render_state) {
        Log("hudlayout: draw functions not found; HUD aspect off\n");
        return true;
    }

    if (!hud) {
        if (!triangles || !quads || !fans || !render_state) {
            return true;
        }
        g_render_states = reinterpret_cast<DWORD*>(addr(render_state + 0x2B));
        const bool ok = InstallDetour(triangles, 5, reinterpret_cast<void*>(&Hook_DrawTriangles),
                                      reinterpret_cast<void**>(&g_draw_triangles)) &&
                        InstallDetour(quads, 5, reinterpret_cast<void*>(&Hook_DrawQuads),
                                      reinterpret_cast<void**>(&g_draw_quads)) &&
                        InstallDetour(fans, 5, reinterpret_cast<void*>(&Hook_DrawFans),
                                      reinterpret_cast<void**>(&g_draw_fans));
        Log("hudlayout: HUD features off; draw reports %s\n", ok ? "installed" : "failed");
        return true;
    }
    FindImageRanges();
    const DWORD search_start = GetTickCount();
    FindVtables();
    int found = 0;
    for (HudClass& c : g_classes) {
        if (c.vtable) {
            ++found;
        } else {
            Log("hudlayout: %s vtable not found\n", c.name);
        }
    }
    Log("hudlayout: RTTI search %lu ms\n", GetTickCount() - search_start);
    if (found != kClassCount) {
        Log("hudlayout: %d of %d HUD classes found; HUD aspect off\n", found, kClassCount);
        return true;
    }
    ReadAnchorOverrides();

    g_set_render_state = reinterpret_cast<SetRenderState_t>(render_state);
    g_render_states = reinterpret_cast<DWORD*>(addr(render_state + 0x2B));
    g_smooth = config.hud_smooth;
    unsigned char* call = flush_call + 5;
    g_draw_image = reinterpret_cast<Image_t>(call + 5 + *reinterpret_cast<LONG*>(call + 1));
    g_queue = reinterpret_cast<QueueVector**>(addr(queue_vector + 2));
    if (!InstallDetour(lines, 5, reinterpret_cast<void*>(&Hook_DrawLines),
                       reinterpret_cast<void**>(&g_draw_lines)) ||
        !InstallDetour(triangles, 5, reinterpret_cast<void*>(&Hook_DrawTriangles),
                       reinterpret_cast<void**>(&g_draw_triangles)) ||
        !InstallDetour(quads, 5, reinterpret_cast<void*>(&Hook_DrawQuads),
                       reinterpret_cast<void**>(&g_draw_quads)) ||
        !InstallDetour(fans, 5, reinterpret_cast<void*>(&Hook_DrawFans),
                       reinterpret_cast<void**>(&g_draw_fans)) ||
        !InstallDetour(glyph, 6, reinterpret_cast<void*>(&Hook_DrawGlyph),
                       reinterpret_cast<void**>(&g_draw_glyph)) ||
        !InstallDetour(queue, 7, reinterpret_cast<void*>(&Hook_QueueImage),
                       reinterpret_cast<void**>(&g_queue_image)) ||
        !InstallDetour(viewport, 6, reinterpret_cast<void*>(&Hook_SetViewport),
                       reinterpret_cast<void**>(&g_set_viewport))) {
        Log("hudlayout: detours failed\n");
        return true;
    }
    unsigned char rel[5] = {0xE8};
    *reinterpret_cast<LONG*>(rel + 1) =
        static_cast<LONG>(reinterpret_cast<unsigned char*>(&Hook_DrawQueuedImage) - (call + 5));
    if (!WriteCode(call, rel, 5)) {
        Log("hudlayout: image flush call not patched\n");
    }
    for (HudClass& c : g_classes) {
        c.original = c.vtable[0];
        if (!PatchSlot(&c.vtable[0], reinterpret_cast<void*>(&Hook_ComponentDraw))) {
            Log("hudlayout: %s draw slot not patched\n", c.name);
        }
    }
    DWORD len = GetModuleFileNameW(nullptr, g_trace_req, MAX_PATH);
    wchar_t* slash = len ? wcsrchr(g_trace_req, L'\\') : nullptr;
    if (slash) {
        wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - g_trace_req), L"mw4hook-hudtrace.req");
    }
    Log("hudlayout: installed (%d HUD components; aspect %s; smooth lines %s; trace %s)\n",
        found, g_aspect ? "on" : "off", g_smooth ? "on" : "off", g_trace_enabled ? "on" : "off");
    return true;
}

}  // namespace mw4hook
