// Direct3D 11 renderer for the backend (issue #70, docs/D3D11.md).
//
// Draws what the game sends through Direct3D 7 with Direct3D 11:
//
// - pre-transformed vertices (XYZRHW | DIFFUSE | SPECULAR | TEX1, the only
//   format the game uses) go to a vertex shader that only turns screen
//   coordinates into clip space. Direct3D 7 puts pixel centres at integer
//   coordinates and Direct3D 10+ at half-integers, so every position moves
//   by half a pixel; 1/RHW is the w for perspective-correct interpolation.
// - one pixel shader evaluates Direct3D 7's texture stage cascade (colour /
//   alpha op and arguments of stages 0 and 1, the texture factor), adds the
//   specular colour when enabled, applies the alpha test and blends vertex
//   fog (the specular alpha) toward FOGCOLOR. Flat shading is a second
//   variant with the colours not interpolated (both APIs take the first
//   vertex).
// - blend, depth, rasterizer and sampler states are built from the D3D7
//   render and texture stage states and cached.
//
// Render targets are B8G8R8A8; the game's are X8R8G8B8, so only RGB is ever
// written and the alpha stays 1 (destination alpha reads as 1, as on an X8
// target). Textures are expanded to B8G8R8A8 when they are uploaded.
#include "d3d11_backend.h"

#include <d3dcompiler.h>
#include <dxgi1_2.h>

#include <cmath>
#include <cstring>
#include <vector>

namespace mw4d3d11 {
namespace {

using mw4ddraw::Log;

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
IDXGIFactory2* g_factory = nullptr;
bool g_init_tried = false;
bool g_ready = false;

ID3D11VertexShader* g_vs_main = nullptr;
ID3D11VertexShader* g_vs_quad = nullptr;
ID3D11PixelShader* g_ps_gouraud = nullptr;
ID3D11PixelShader* g_ps_flat = nullptr;
ID3D11PixelShader* g_ps_blt = nullptr;
ID3D11PixelShader* g_ps_fill = nullptr;
ID3D11PixelShader* g_ps_camo = nullptr;
ID3D11PixelShader* g_ps_shadow = nullptr;  // 'Mech shadows at 4x (issue #69)
unsigned g_frame = 0;                      // presented frames
ID3D11ShaderResourceView* g_shadow_srv = nullptr;  // this draw's stage-0 view
// This draw is a small picture flat on the screen (a cursor or HUD icon):
// drawn from the game's own texture, never an upscaled copy (owner,
// 2026-12-09: the mission menu's cursor came up in a black box).
bool g_flat_icon = false;
// The last present: where the frame was shown in the window (the in-mission
// cursor's size, below).
HWND g_present_hwnd = nullptr;
RECT g_present_view{};
int g_present_w = 0, g_present_h = 0;
// The menus' cursor, taken out of the 800x600 frame and drawn after the
// frame is scaled, at its own size (owner, 2026-12-09: the menus' cursor was
// twice the size of the mission menu's; keep the mission menu's).
struct MenuCursor {
    bool valid;
    ID3D11ShaderResourceView* srv;
    float x, y, w, h;  // render pixels of the 800x600 frame
    float uv[4];
} g_menu_cursor{};
ID3D11InputLayout* g_layout = nullptr;

ID3D11Buffer* g_cb_frame = nullptr;   // VS b0: render target size
ID3D11Buffer* g_cb_stages = nullptr;  // PS b0: texture stages, fog, alpha test
ID3D11Buffer* g_cb_quad = nullptr;    // VS/PS b1: quad position, uv, colour

ID3D11Buffer* g_vb = nullptr;
UINT g_vb_size = 0;
UINT g_vb_pos = 0;
ID3D11Buffer* g_ib = nullptr;
UINT g_ib_size = 0;
UINT g_ib_pos = 0;

GpuTexture g_white;
ID3D11SamplerState* g_smp_point = nullptr;
ID3D11SamplerState* g_smp_linear = nullptr;
ID3D11BlendState* g_blend_copy_rgb = nullptr;   // no blending, RGB only
ID3D11BlendState* g_blend_copy_all = nullptr;   // no blending, RGBA
ID3D11BlendState* g_blend_over_rgb = nullptr;   // src.a over, RGB only (terrain layers, #69)
ID3D11BlendState* g_blend_mul_rgb = nullptr;    // dest * src, RGB only (terrain light, #69)
ID3D11BlendState* g_blend_add_rgb = nullptr;    // dest + src, RGB only (terrain ambient offset, #69)
ID3D11SamplerState* g_smp_wrap = nullptr;       // linear, repeating (terrain colour layers)
ID3D11PixelShader* g_ps_compost = nullptr;      // terrain compositing (#69)
ID3D11PixelShader* g_ps_tmatch = nullptr;       // terrain tile on the game's colours (#69)
ID3D11SamplerState* g_smp_clamp_mip = nullptr;  // linear, clamped, every mip level
ID3D11BlendState* g_blend_none = nullptr;       // writes nothing
ID3D11BlendState* g_blend_a2c = nullptr;        // no blending, RGB, alpha to coverage (issue #71)
ID3D11DepthStencilState* g_depth_off = nullptr;
ID3D11DepthStencilState* g_depth_always = nullptr;
ID3D11RasterizerState* g_raster_quad = nullptr;

// What is bound on the context, so draws only change what differs. Reset
// (Invalidate) after the quad paths, which bind their own pipeline.
struct Bound {
    ID3D11RenderTargetView* rtv;
    ID3D11DepthStencilView* dsv;
    UINT vp_w, vp_h;
    ID3D11BlendState* blend;
    ID3D11DepthStencilState* depth;
    ID3D11RasterizerState* raster;
    ID3D11SamplerState* smp[2];
    ID3D11ShaderResourceView* srv[2];
    ID3D11PixelShader* ps;
    D3D11_RECT scissor;
    D3D11_PRIMITIVE_TOPOLOGY topology;
    bool main_pipeline;
    float frame[8];
    ID3D11ShaderResourceView* normal;  // t2 (per-pixel lighting relief)
    ID3D11ShaderResourceView* shadow_map;  // t3 (the terrain shadow map)
    unsigned char stages[528];  // the Stages constants last sent (size checked where they are built)
} g_bound;

void Invalidate() {
    memset(&g_bound, 0, sizeof(g_bound));
}

// ---------------------------------------------------------------------------
// Shaders
// ---------------------------------------------------------------------------

const char kShaders[] = R"HLSL(
cbuffer Frame : register(b0) { float4 rt_size; float4 focal; };
cbuffer Quad : register(b1) { float4 quad_pos; float4 quad_uv; float4 quad_color; float4 quad_depth;
                              float4 quad_extra; };

Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);
SamplerState smp0 : register(s0);
SamplerState smp1 : register(s1);
Texture2D tex3 : register(t3);      // the game's terrain shadow map (issue #173)
SamplerState smp2 : register(s2);   // linear, clamped

struct VSIn {
    float4 pos : POSITION;
    float4 diff : COLOR0;
    float4 spec : COLOR1;
    float2 uv : TEXCOORD0;
};

struct VSOut {
    float4 pos : SV_Position;
    INTERP float4 diff : COLOR0;
    INTERP float4 spec : COLOR1;
    float2 uv : TEXCOORD0;
    float fog : TEXCOORD1;
    float3 vpos : TEXCOORD2;  // view-space position (per-pixel lighting relief)
    float4 rest : TEXCOORD3;  // the vertex colour, always blended over the triangle (the light the
                              // per-pixel lighting does not model, also on flat-shaded draws; alpha:
                              // the terrain shadow)
    float ours : TEXCOORD4;   // 1: the vertex carries a normal (decided per vertex)
};

VSOut vs_main(VSIn i) {
    VSOut o;
    float rhw = i.pos.w;
    float w = (rhw > 0.0 && rhw < 3.0e38) ? 1.0 / rhw : 1.0;
    float x = (i.pos.x + 0.5) * 2.0 / rt_size.x - 1.0;
    float y = 1.0 - (i.pos.y + 0.5) * 2.0 / rt_size.y;
    o.pos = float4(x * w, y * w, i.pos.z * w, w);
    o.diff = i.diff.bgra;  // D3DCOLOR bytes are B, G, R, A
    o.rest = o.diff;
    {
        float3 en = i.spec.bgr * 2.0 - 1.0;  // the specular colour as o.spec.rgb
        float el = length(en);
        o.ours = el > 0.02 && el < 1.3 ? 1.0 : 0.0;  // white (no normal) is 1.73 long
    }
    o.spec = i.spec.bgra;
    o.uv = i.uv;
    o.fog = o.spec.a;
    o.vpos = focal.x != 0.0 ? float3((i.pos.x - focal.z) * w / focal.x, (i.pos.y - focal.w) * w / focal.y, w)
                            : float3(0.0, 0.0, w);
    return o;
}

cbuffer Stages : register(b0) {
    int4 s0c;   // colour op, colour arg 1, colour arg 2, alpha op
    int4 s0a;   // alpha arg 1, alpha arg 2
    int4 s1c;
    int4 s1a;
    float4 tfactor;
    float4 fog_color;
    int4 misc;  // alpha test func (0 = off), alpha ref, fog on, specular on
    float4 tone;  // upscaled copies (issue #69): stage 0 gain, gamma; stage 1 gain, gamma
    int4 misc2;   // x: alpha to coverage (anti-aliasing, issue #71)
    // Per-pixel lighting (issue #71, effects.cpp): view-space direction to
    // the sun (w = on for this draw), sun colour (w = its strength in the
    // game's terrain shadow), ambient colour.
    float4 lsun;
    float4 lcol;
    float4 lamb;
    float4 lrelief;  // x: normal-map strength, y: a map is bound (t2), z: point lights
    float4 lpt[16];  // point lights: [2i] view position, outer; [2i+1] colour, inner
    float4 lsm0;     // terrain shadow map: u = (x0 - world x) * kx, v = (z0 - world z) * kz
    float4 lsm1;     // view to world x
    float4 lsm2;     // view to world z
    float4 lsm3;     // x on, y one cell (world units), z / w one texel in u / v
};

float4 Arg(int a, float4 diff, float4 cur, float4 tex, float4 spec) {
    int s = a & 15;
    float4 v = spec;
    if (s == 0) v = diff;
    else if (s == 1) v = cur;
    else if (s == 2) v = tex;
    else if (s == 3) v = tfactor;
    if (a & 16) v = 1.0 - v;
    if (a & 32) v = v.aaaa;
    return v;
}

float4 Op(int op, float4 a1, float4 a2, float4 diff, float4 cur, float4 tex) {
    float4 r = a1;
    if (op == 3) r = a2;
    else if (op == 4) r = a1 * a2;
    else if (op == 5) r = a1 * a2 * 2.0;
    else if (op == 6) r = a1 * a2 * 4.0;
    else if (op == 7) r = a1 + a2;
    else if (op == 8) r = a1 + a2 - 0.5;
    else if (op == 9) r = (a1 + a2 - 0.5) * 2.0;
    else if (op == 10) r = a1 - a2;
    else if (op == 11) r = a1 + a2 - a1 * a2;
    else if (op == 12) r = lerp(a2, a1, diff.a);
    else if (op == 13) r = lerp(a2, a1, tex.a);
    else if (op == 14) r = lerp(a2, a1, tfactor.a);
    else if (op == 15) r = a1 + a2 * (1.0 - tex.a);
    else if (op == 16) r = lerp(a2, a1, cur.a);
    else if (op == 18) r = float4(a1.rgb + a1.a * a2.rgb, a1.a);
    else if (op == 19) r = float4(a1.rgb * a2.rgb + a1.a, a1.a * a2.a);
    else if (op == 20) r = float4((1.0 - a1.a) * a2.rgb + a1.rgb, a1.a);
    else if (op == 21) r = float4((1.0 - a1.rgb) * a2.rgb + a1.a, a1.a * a2.a);
    else if (op == 24) r = saturate(dot((a1.rgb - 0.5) * 2.0, (a2.rgb - 0.5) * 2.0)).xxxx;
    return saturate(r);
}

float4 Stage(int4 c, int4 a, float4 diff, float4 cur, float4 tex, float4 spec) {
    float3 rgb = Op(c.x, Arg(c.y, diff, cur, tex, spec), Arg(c.z, diff, cur, tex, spec),
                    diff, cur, tex).rgb;
    float alpha = cur.a;
    if (c.w != 1) {
        alpha = Op(c.w, Arg(a.x, diff, cur, tex, spec), Arg(a.y, diff, cur, tex, spec),
                   diff, cur, tex).a;
    }
    return float4(rgb, alpha);
}

float4 ps_main(VSOut i) : SV_Target {
    float4 t0 = tex0.Sample(smp0, i.uv);
    float4 t1 = tex1.Sample(smp1, i.uv);
    // The game's tone of the texture, when it changed it (issue #69)
    if (tone.x != 1.0 || tone.y != 1.0) t0.rgb = saturate(tone.x * pow(t0.rgb, tone.y));
    if (tone.z != 1.0 || tone.w != 1.0) t1.rgb = saturate(tone.z * pow(t1.rgb, tone.w));
    float4 diff = i.diff;
    // Per-pixel lighting (issue #71): the vertex's normal (view space) rides
    // in the specular colour, the game's terrain shadow in the vertex
    // colour's alpha (0 shadow .. 1 sun), and its colour is the light the
    // shading does not model. Whether a vertex carries one is decided per
    // vertex (ours), never from an interpolated length.
    if (lsun.w > 0.5 && i.ours > 0.5) {
        float3 e = i.spec.rgb * 2.0 - 1.0;
        float len = length(e);
        {
            float3 n = len > 1e-4 ? e / len : float3(0.0, 0.0, -1.0);
#if FLAT
            // Flat shading means faceted: the triangle's own normal (from
            // the view position's derivatives, towards the camera), not one
            // corner's, which on a box-shaped building leans with its
            // averaged neighbours (owner, 2026-12-10: a sharp diagonal shade
            // across a wall).
            float3 fnrm = cross(ddx(i.vpos), ddy(i.vpos));
            if (dot(fnrm, fnrm) > 1e-20) {
                fnrm = normalize(fnrm);
                n = dot(fnrm, i.vpos) > 0.0 ? -fnrm : fnrm;
            }
#endif
            if (lrelief.y > 0.5) {
                // The skin's normal map (x along +u, y along +v) in a tangent
                // frame from the screen-space derivatives of the view
                // position and the texture coordinates (cotangent frame).
                float2 m = (tex2.Sample(smp0, i.uv).rg * 2.0 - 1.0) * lrelief.x;
                float mz = sqrt(saturate(1.0 - dot(m, m)));
                float3 dp1 = ddx(i.vpos), dp2 = ddy(i.vpos);
                float2 du1 = ddx(i.uv), du2 = ddy(i.uv);
                float3 dp2p = cross(dp2, n), dp1p = cross(n, dp1);
                float3 tt = dp2p * du1.x + dp1p * du2.x;
                float3 bb = dp2p * du1.y + dp1p * du2.y;
                float im = rsqrt(max(max(dot(tt, tt), dot(bb, bb)), 1e-30));
                float3 r = tt * (im * m.x) + bb * (im * m.y) + n * mz;
                n = dot(r, r) > 1e-12 ? normalize(r) : n;
            }
            float vis = saturate(i.rest.a);
            if (lsm3.x > 0.5) {
                // The game's terrain shadow at this pixel: its world point,
                // pushed 1.5 cells out along the surface (a wall samples
                // the ground just outside it, not its own footprint's edge),
                // looked up in the map with four soft taps.
                float3 np = n * (1.5 * lsm3.y);
                float3 vp = i.vpos;
                float wx = dot(lsm1.xyz, vp) + lsm1.w + dot(lsm1.xyz, np);
                float wz = dot(lsm2.xyz, vp) + lsm2.w + dot(lsm2.xyz, np);
                float2 uv = float2((lsm0.x - wx) * lsm0.z, (lsm0.y - wz) * lsm0.w);
                float2 o = lsm3.zw * 0.75;
                vis = 0.25 * (tex3.Sample(smp2, uv + float2(o.x, o.y)).r + tex3.Sample(smp2, uv + float2(-o.x, o.y)).r +
                              tex3.Sample(smp2, uv + float2(o.x, -o.y)).r + tex3.Sample(smp2, uv - o).r);
            }
            diff.a = 1.0;
            float d = saturate(dot(n, lsun.xyz));
            // The frame's point lights at this pixel (the game's falloff).
            float3 pointl = 0.0;
            int np = (int)lrelief.z;
            for (int q = 0; q < 8; ++q) {
                if (q >= np) break;
                float3 dl = lpt[2 * q].xyz - i.vpos;
                float dist = length(dl);
                float outer = lpt[2 * q].w, inner = lpt[2 * q + 1].w;
                if (dist < outer && dist > 1e-6) {
                    float fall = dist <= inner ? 1.0 : saturate((outer - dist) / max(outer - inner, 1e-6));
                    pointl += lpt[2 * q + 1].rgb * (fall * saturate(dot(n, dl / dist)));
                }
            }
            // The vertex colour holds the light the shading does not model
            // (the game's colour minus its sun and ambient), 0.5 + d / 2.
            diff.rgb = saturate(lamb.rgb + lcol.rgb * (d * lerp(lcol.w, 1.0, vis)) + pointl +
                                (i.rest.rgb * 2.0 - 1.0));
            // [debug] light_views (Ctrl+F9): 1 the normal, 2 the sun term,
            // 3 the other light (grey = none), 4 the terrain shadow.
            if (lrelief.w > 0.5) {
                int view = (int)lrelief.w;
                float3 dbg = view == 1 ? n * 0.5 + 0.5
                           : view == 2 ? d.xxx
                           : view == 3 ? i.rest.rgb
                                       : vis.xxx;
                return float4(dbg, 1.0);
            }
        }
    } else if (lsun.w > 0.5 && lrelief.w > 0.5) {
        return float4(0.6, 0.0, 0.6, 1.0);  // a lit draw's vertex without a normal: magenta
    }
    float4 cur = diff;
    if (s0c.x != 1) {
        cur = Stage(s0c, s0a, diff, cur, t0, i.spec);
        if (s1c.x != 1) {
            cur = Stage(s1c, s1a, diff, cur, t1, i.spec);
        }
    }
    if (misc.w != 0) {
        cur.rgb = saturate(cur.rgb + i.spec.rgb);
    }
    if (misc.x != 0 && misc2.x != 0) {
        // Anti-aliasing (issue #71): the alpha test as coverage. The cut lies
        // where the test would put it (half covered at the reference), spread
        // over one pixel, so a cut-out's outline is smooth instead of stepped.
        float ref = max(misc.y, 0.5) / 255.0;
        float w = max(fwidth(cur.a), 1.0 / 255.0);
        float cov = saturate((cur.a - ref) / w + 0.5);
        if (cov <= 0.0) discard;
        cur.a = cov;
    } else if (misc.x != 0) {
        int a = (int)round(cur.a * 255.0);
        int r = misc.y;
        bool ok = true;
        if (misc.x == 1) ok = false;
        else if (misc.x == 2) ok = a < r;
        else if (misc.x == 3) ok = a == r;
        else if (misc.x == 4) ok = a <= r;
        else if (misc.x == 5) ok = a > r;
        else if (misc.x == 6) ok = a != r;
        else if (misc.x == 7) ok = a >= r;
        if (!ok) discard;
    }
    if (misc.z != 0) {
        cur.rgb = lerp(fog_color.rgb, cur.rgb, saturate(i.fog));
    }
    return cur;
}

)HLSL" R"HLSL(
struct QuadOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

QuadOut vs_quad(uint id : SV_VertexID) {
    float2 t = float2(id & 1, id >> 1);
    QuadOut o;
    o.pos = float4(lerp(quad_pos.x, quad_pos.z, t.x), lerp(quad_pos.y, quad_pos.w, t.y),
                   quad_depth.x, 1.0);
    o.uv = lerp(quad_uv.xy, quad_uv.zw, t);
    return o;
}

float4 ps_blt(QuadOut i) : SV_Target { return tex0.Sample(smp0, i.uv); }
float4 ps_fill(QuadOut i) : SV_Target { return quad_color; }
// A painted 'Mech skin again from upscaled parts (issue #69): the game's own
// mix, camouflage (tex0) where the base (tex1) is transparent.
// quad_color: x the mip level of the upscaled pictures at the game's skin
// size, y/z the difference band (0..1) where the game's skin (tex2) takes
// over, w 1 when tex2 is bound: the pilot's insignia and other decals the
// game paints into the skin stay.
float4 ps_camo(QuadOut i) : SV_Target {
    float4 c = tex0.Sample(smp0, i.uv);
    float4 b = tex1.Sample(smp1, i.uv);
    float3 hd = saturate(lerp(c.rgb, b.rgb, b.a) + quad_depth.yzw);
    if (quad_color.w > 0.5) {
        float4 cl = tex0.SampleLevel(smp0, i.uv, quad_color.x);
        float4 bl = tex1.SampleLevel(smp1, i.uv, quad_color.x);
        float3 lo = saturate(lerp(cl.rgb, bl.rgb, bl.a) + quad_depth.yzw);
        float3 g = tex2.Sample(smp1, i.uv).rgb;
        float3 d = abs(g - lo);
        float m = smoothstep(quad_color.y, quad_color.z, max(d.r, max(d.g, d.b)));
        hd = lerp(hd, g, m);
    }
    return float4(hd, 1.0);
}
// A composited terrain tile on the game's own colours (issue #69, owner
// 2026-12-09: Jungle Recon's gravel bank grey-green against Classic's beige):
// the 4x tile (tex0, every mip level, smp0 clamped) keeps its fine detail,
// its broad colour comes from the game's tile reduced to quad_color.y px
// (tex1, smp1). quad_color.x: tex0's mip level at that size.
float4 ps_tmatch(QuadOut i) : SV_Target {
    float3 hd = tex0.SampleLevel(smp0, i.uv, 0).rgb;
    float3 lo = tex0.SampleLevel(smp0, i.uv, quad_color.x).rgb;
    float3 g = tex1.SampleLevel(smp1, i.uv, 0).rgb;
    return float4(saturate(hd + g - lo), 1.0);
}
// A 'Mech shadow again at 4x (issue #69): the game draws the silhouette into
// a 64x64 texture with on/off alpha; stretched over the ground its pixel
// steps showed. Cubic B-spline (four bilinear taps, smp0 linear clamp) turns
// the steps into curves, the smoothstep gives the edge back its shape.
// quad_color.xy: the source size.
float4 ps_shadow(QuadOut i) : SV_Target {
    float2 size = quad_color.xy;
    float2 st = i.uv * size - 0.5;
    float2 b = floor(st);
    float2 f = st - b;
    float2 f2 = f * f, f3 = f2 * f;
    float2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0;
    float2 w1 = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;
    float2 w2 = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) / 6.0;
    float2 w3 = f3 / 6.0;
    float2 g0 = w0 + w1, g1 = w2 + w3;
    float2 p0 = (b - 0.5 + w1 / g0) / size;
    float2 p1 = (b + 1.5 + w3 / g1) / size;
    float4 c = g0.y * (g0.x * tex0.Sample(smp0, p0) + g1.x * tex0.Sample(smp0, float2(p1.x, p0.y))) +
               g1.y * (g0.x * tex0.Sample(smp0, float2(p0.x, p1.y)) + g1.x * tex0.Sample(smp0, p1));
    return float4(c.rgb, smoothstep(0.2, 0.8, c.a));
}
// The game's terrain compositing (issue #69, tools/hdtextures/compost.py)
// again at 4x. i.uv: map units (256 a tile; the map is 2048..8192 across,
// issue #81). smp0 repeats, smp1 clamps. quad_depth: x 1 / map units (the
// light's uv), y the mask's half-texel offset in uv, z the step's kind (0
// background, 1 layer, 2 light, 3 piece, 4 picture, 5 piece multiplied in,
// 6 the bake's ambient offset added, 7 piece added: runway light strips,
// a & 0x1C0 == 0x80, 8 picture multiplied in: base roads), w its flags (1 / 2
// colour mirrored x / y, 4 / 8 mask mirrored x / y, 16 cut by the picture's
// alpha). quad_color: the mask's (picture's) rect (x0, y0, 1 / width,
// 1 / height); the light's: rgb the map's tint. quad_extra: the colour's
// origin (xy) and 1 / its repeat (zw), in map units (one texel a unit).
float4 ps_compost(QuadOut i) : SV_Target {
    float kind = quad_depth.z;
    int flags = (int)(quad_depth.w + 0.5);
    if (kind > 1.5 && kind < 2.5) {
        float3 l = tex0.Sample(smp1, i.uv * quad_depth.x + quad_depth.y).rgb;
        return float4(l * quad_color.rgb, 1.0);
    }
    if (kind > 5.5 && kind < 6.5) {
        return float4(quad_color.rgb, 1.0);
    }
    float2 muv = (i.uv - quad_color.xy) * quad_color.zw;
    if ((kind > 3.5 && kind < 4.5) || kind > 7.5) {
        float2 puv = float2((flags & 1) ? 1.0 - muv.x : muv.x, (flags & 2) ? 1.0 - muv.y : muv.y);
        float4 pc = tex0.Sample(smp1, puv + quad_depth.y);
        return float4(pc.rgb, (flags & 16) ? smoothstep(0.4, 0.6, pc.a) : 1.0);
    }
    float2 cuv = (i.uv - quad_extra.xy) * quad_extra.zw;
    cuv = float2((flags & 1) ? -cuv.x : cuv.x, (flags & 2) ? -cuv.y : cuv.y);
    float4 ca = tex0.Sample(smp0, cuv);
    float3 c = ca.rgb;
    if (kind < 0.5 || kind > 2.5) {
        return float4(c, (flags & 16) ? ca.a : 1.0);  // a piece cut by its alpha (type-2 pictures)
    }
    muv = float2((flags & 4) ? 1.0 - muv.x : muv.x, (flags & 8) ? 1.0 - muv.y : muv.y);
    float inside = (muv.x >= 0.0 && muv.x < 1.0 && muv.y >= 0.0 && muv.y < 1.0) ? 1.0 : 0.0;
    float m = tex1.Sample(smp1, muv + quad_depth.y).r * inside;
    return float4(c, m);
}
)HLSL";

ID3DBlob* Compile(pD3DCompile compile, const char* entry, const char* target, bool flat) {
    D3D_SHADER_MACRO macros[] = {{"INTERP", flat ? "nointerpolation" : ""}, {"FLAT", flat ? "1" : "0"},
                                 {nullptr, nullptr}};
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = compile(kShaders, sizeof(kShaders) - 1, "mw4d3d11", macros, nullptr, entry,
                         target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (errors) {
        Log("d3d11: shader %s: %s\n", entry,
            static_cast<const char*>(errors->GetBufferPointer()));
        errors->Release();
    }
    if (FAILED(hr)) {
        Log("d3d11: shader %s failed (%08lX)\n", entry, hr);
        if (code) {
            code->Release();
        }
        return nullptr;
    }
    return code;
}

bool CreateShaders() {
    HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dll ? reinterpret_cast<pD3DCompile>(GetProcAddress(dll, "D3DCompile")) : nullptr;
    if (!compile) {
        Log("d3d11: d3dcompiler_47.dll not available\n");
        return false;
    }
    ID3DBlob* vs = Compile(compile, "vs_main", "vs_4_0", false);
    ID3DBlob* vsq = Compile(compile, "vs_quad", "vs_4_0", false);
    ID3DBlob* psg = Compile(compile, "ps_main", "ps_4_0", false);
    ID3DBlob* psf = Compile(compile, "ps_main", "ps_4_0", true);
    ID3DBlob* psb = Compile(compile, "ps_blt", "ps_4_0", false);
    ID3DBlob* psl = Compile(compile, "ps_fill", "ps_4_0", false);
    ID3DBlob* psc = Compile(compile, "ps_camo", "ps_4_0", false);
    if (ID3DBlob* psk = Compile(compile, "ps_compost", "ps_4_0", false)) {
        if (FAILED(g_device->CreatePixelShader(psk->GetBufferPointer(), psk->GetBufferSize(), nullptr,
                                               &g_ps_compost))) {
            g_ps_compost = nullptr;  // only the composited terrain needs it
        }
        psk->Release();
    }
    if (ID3DBlob* pst = Compile(compile, "ps_tmatch", "ps_4_0", false)) {
        if (FAILED(g_device->CreatePixelShader(pst->GetBufferPointer(), pst->GetBufferSize(), nullptr,
                                               &g_ps_tmatch))) {
            g_ps_tmatch = nullptr;  // terrain tiles then keep the recipe's colours
        }
        pst->Release();
    }
    if (ID3DBlob* pss = Compile(compile, "ps_shadow", "ps_4_0", false)) {
        if (FAILED(g_device->CreatePixelShader(pss->GetBufferPointer(), pss->GetBufferSize(), nullptr,
                                               &g_ps_shadow))) {
            g_ps_shadow = nullptr;  // only the smoothed shadows need it
        }
        pss->Release();
    }
    if (psc) {
        if (FAILED(g_device->CreatePixelShader(psc->GetBufferPointer(), psc->GetBufferSize(),
                                               nullptr, &g_ps_camo))) {
            g_ps_camo = nullptr;  // only the painted skins need it
        }
        psc->Release();
    }
    bool ok = vs && vsq && psg && psf && psb && psl;
    if (ok) {
        ok = SUCCEEDED(g_device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(),
                                                    nullptr, &g_vs_main)) &&
             SUCCEEDED(g_device->CreateVertexShader(vsq->GetBufferPointer(),
                                                    vsq->GetBufferSize(), nullptr, &g_vs_quad)) &&
             SUCCEEDED(g_device->CreatePixelShader(psg->GetBufferPointer(), psg->GetBufferSize(),
                                                   nullptr, &g_ps_gouraud)) &&
             SUCCEEDED(g_device->CreatePixelShader(psf->GetBufferPointer(), psf->GetBufferSize(),
                                                   nullptr, &g_ps_flat)) &&
             SUCCEEDED(g_device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(),
                                                   nullptr, &g_ps_blt)) &&
             SUCCEEDED(g_device->CreatePixelShader(psl->GetBufferPointer(), psl->GetBufferSize(),
                                                   nullptr, &g_ps_fill));
    }
    if (ok) {
        const D3D11_INPUT_ELEMENT_DESC layout[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        ok = SUCCEEDED(g_device->CreateInputLayout(layout, 4, vs->GetBufferPointer(),
                                                   vs->GetBufferSize(), &g_layout));
    }
    for (ID3DBlob* blob : {vs, vsq, psg, psf, psb, psl}) {
        if (blob) {
            blob->Release();
        }
    }
    return ok;
}

ID3D11Buffer* MakeConstantBuffer(UINT size) {
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = size;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer* buffer = nullptr;
    g_device->CreateBuffer(&desc, nullptr, &buffer);
    return buffer;
}

bool MakeRing(UINT bind, UINT size, ID3D11Buffer** buffer, UINT* buffer_size) {
    if (*buffer) {
        (*buffer)->Release();
        *buffer = nullptr;
    }
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = size;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = bind;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(g_device->CreateBuffer(&desc, nullptr, buffer))) {
        *buffer_size = 0;
        return false;
    }
    *buffer_size = size;
    return true;
}

// Writes |size| bytes into a ring buffer; returns the byte offset or ~0u.
UINT RingWrite(UINT bind, ID3D11Buffer** buffer, UINT* buffer_size, UINT* pos, const void* data,
               UINT size) {
    if (size > *buffer_size) {
        UINT grow = *buffer_size;
        while (grow < size) {
            grow *= 2;
        }
        if (!MakeRing(bind, grow, buffer, buffer_size)) {
            return ~0u;
        }
        *pos = *buffer_size;  // forces a discard below
    }
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (*pos + size > *buffer_size) {
        mode = D3D11_MAP_WRITE_DISCARD;
        *pos = 0;
    }
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(g_ctx->Map(*buffer, 0, mode, 0, &mapped))) {
        return ~0u;
    }
    memcpy(static_cast<BYTE*>(mapped.pData) + *pos, data, size);
    g_ctx->Unmap(*buffer, 0);
    const UINT offset = *pos;
    *pos += (size + 15) & ~15u;
    return offset;
}

// ---------------------------------------------------------------------------
// State objects, cached by their Direct3D 7 key.
// ---------------------------------------------------------------------------

template <typename T>
struct Cache {
    struct Entry {
        unsigned long long key;
        T* object;
    };
    std::vector<Entry> entries;
    T* Find(unsigned long long key) {
        for (const Entry& e : entries) {
            if (e.key == key) {
                return e.object;
            }
        }
        return nullptr;
    }
};
Cache<ID3D11BlendState> g_blends;
Cache<ID3D11DepthStencilState> g_depths;
Cache<ID3D11RasterizerState> g_rasters;
Cache<ID3D11SamplerState> g_samplers;
Cache<ID3D11SamplerState> g_samplers_aniso;  // the upscaled mode's (issue #69)

D3D11_BLEND MapBlend(DWORD b) {
    // D3DBLEND_ZERO..SRCALPHASAT (1..11) have the same values in Direct3D 11.
    if (b >= 1 && b <= 11) {
        return static_cast<D3D11_BLEND>(b);
    }
    return D3D11_BLEND_ONE;
}

D3D11_BLEND AlphaFactor(D3D11_BLEND b) {
    switch (b) {
        case D3D11_BLEND_SRC_COLOR: return D3D11_BLEND_SRC_ALPHA;
        case D3D11_BLEND_INV_SRC_COLOR: return D3D11_BLEND_INV_SRC_ALPHA;
        case D3D11_BLEND_DEST_COLOR: return D3D11_BLEND_DEST_ALPHA;
        case D3D11_BLEND_INV_DEST_COLOR: return D3D11_BLEND_INV_DEST_ALPHA;
        default: return b;
    }
}

ID3D11BlendState* BlendFor(const DrawState& s) {
    const bool enable = s.rs[D3DRENDERSTATE_ALPHABLENDENABLE] != 0;
    DWORD src = s.rs[D3DRENDERSTATE_SRCBLEND];
    DWORD dst = s.rs[D3DRENDERSTATE_DESTBLEND];
    if (src == D3DBLEND_BOTHSRCALPHA) {
        src = D3DBLEND_SRCALPHA;
        dst = D3DBLEND_INVSRCALPHA;
    } else if (src == D3DBLEND_BOTHINVSRCALPHA) {
        src = D3DBLEND_INVSRCALPHA;
        dst = D3DBLEND_SRCALPHA;
    }
    if (!enable) {
        return g_blend_copy_rgb;
    }
    const unsigned long long key = (static_cast<unsigned long long>(src) << 8) | dst;
    if (ID3D11BlendState* found = g_blends.Find(key)) {
        return found;
    }
    D3D11_BLEND_DESC desc{};
    D3D11_RENDER_TARGET_BLEND_DESC& rt = desc.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = MapBlend(src);
    rt.DestBlend = MapBlend(dst);
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = AlphaFactor(rt.SrcBlend);
    rt.DestBlendAlpha = AlphaFactor(rt.DestBlend);
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
                               D3D11_COLOR_WRITE_ENABLE_BLUE;
    ID3D11BlendState* state = nullptr;
    if (FAILED(g_device->CreateBlendState(&desc, &state))) {
        return g_blend_copy_rgb;
    }
    g_blends.entries.push_back({key, state});
    return state;
}

ID3D11DepthStencilState* DepthFor(const DrawState& s) {
    const bool enable = s.rs[D3DRENDERSTATE_ZENABLE] != 0 && s.depth;
    if (!enable) {
        return g_depth_off;
    }
    const DWORD write = s.rs[D3DRENDERSTATE_ZWRITEENABLE] ? 1 : 0;
    DWORD func = s.rs[D3DRENDERSTATE_ZFUNC];
    if (func < 1 || func > 8) {
        func = D3DCMP_LESSEQUAL;
    }
    const unsigned long long key = (write << 8) | func;
    if (ID3D11DepthStencilState* found = g_depths.Find(key)) {
        return found;
    }
    D3D11_DEPTH_STENCIL_DESC desc{};
    desc.DepthEnable = TRUE;
    desc.DepthWriteMask = write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    desc.DepthFunc = static_cast<D3D11_COMPARISON_FUNC>(func);  // same values
    ID3D11DepthStencilState* state = nullptr;
    if (FAILED(g_device->CreateDepthStencilState(&desc, &state))) {
        return g_depth_off;
    }
    g_depths.entries.push_back({key, state});
    return state;
}

ID3D11RasterizerState* RasterFor(const DrawState& s) {
    const DWORD cull = s.rs[D3DRENDERSTATE_CULLMODE];
    const DWORD fill = s.rs[D3DRENDERSTATE_FILLMODE];
    const unsigned long long key = (static_cast<unsigned long long>(cull) << 8) | fill;
    if (ID3D11RasterizerState* found = g_rasters.Find(key)) {
        return found;
    }
    D3D11_RASTERIZER_DESC desc{};
    desc.FillMode = fill == D3DFILL_WIREFRAME ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
    // Screen space keeps D3D7's orientation; D3D7 CW culls clockwise faces.
    desc.CullMode = cull == D3DCULL_CW    ? D3D11_CULL_FRONT
                    : cull == D3DCULL_CCW ? D3D11_CULL_BACK
                                          : D3D11_CULL_NONE;
    desc.FrontCounterClockwise = FALSE;
    // Pre-transformed vertices are not clipped in depth by Direct3D 7
    // hardware; clamp instead of clip.
    desc.DepthClipEnable = FALSE;
    desc.ScissorEnable = TRUE;
    ID3D11RasterizerState* state = nullptr;
    if (FAILED(g_device->CreateRasterizerState(&desc, &state))) {
        return nullptr;
    }
    g_rasters.entries.push_back({key, state});
    return state;
}

float AsFloat(DWORD v) {
    float f;
    memcpy(&f, &v, sizeof(f));
    return f;
}

void ColorToFloat4(DWORD argb, float* out) {
    out[0] = ((argb >> 16) & 0xFF) / 255.0f;
    out[1] = ((argb >> 8) & 0xFF) / 255.0f;
    out[2] = (argb & 0xFF) / 255.0f;
    out[3] = ((argb >> 24) & 0xFF) / 255.0f;
}

// |aniso|: 16x anisotropic filtering in place of the game's linear filter
// (the upscaled mode, issue #69: ground seen at a low angle smeared along the
// view; the switch shows the game's own filtering again).
ID3D11SamplerState* SamplerFor(const DWORD* t, bool aniso = false) {
    DWORD mag = t[D3DTSS_MAGFILTER];
    DWORD min = t[D3DTSS_MINFILTER];
    DWORD mip = t[D3DTSS_MIPFILTER];
    DWORD u = t[D3DTSS_ADDRESSU];
    DWORD v = t[D3DTSS_ADDRESSV];
    const DWORD max_level = t[D3DTSS_MAXMIPLEVEL] & 0xFF;
    // Border colour in the high half; filters, address modes, max level and
    // the LOD bias (the top 14 bits of its float) in the low half.
    const DWORD packed = (mag & 7) | ((min & 7) << 3) | ((mip & 3) << 6) | ((u & 7) << 8) |
                        ((v & 7) << 11) | ((max_level & 0xF) << 14) |
                        ((t[D3DTSS_MIPMAPLODBIAS] >> 18) << 18);
    const unsigned long long key =
        (static_cast<unsigned long long>(t[D3DTSS_BORDERCOLOR]) << 32) | packed;
    Cache<ID3D11SamplerState>& cache = aniso ? g_samplers_aniso : g_samplers;
    if (ID3D11SamplerState* found = cache.Find(key)) {
        return found;
    }
    D3D11_SAMPLER_DESC desc{};
    const bool mag_linear = mag != D3DTFG_POINT;
    const bool min_linear = min != D3DTFN_POINT;
    const bool mip_linear = mip == D3DTFP_LINEAR;
    desc.Filter = static_cast<D3D11_FILTER>((min_linear ? 0x10 : 0) | (mag_linear ? 0x4 : 0) |
                                            (mip_linear ? 0x1 : 0));
    auto address = [](DWORD a) {
        return (a >= 1 && a <= 4) ? static_cast<D3D11_TEXTURE_ADDRESS_MODE>(a)
                                  : D3D11_TEXTURE_ADDRESS_WRAP;
    };
    desc.AddressU = address(u);
    desc.AddressV = address(v);
    desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    desc.MipLODBias = AsFloat(t[D3DTSS_MIPMAPLODBIAS]);
    desc.MaxAnisotropy = 1;
    if (aniso && min_linear && mag_linear) {
        desc.Filter = D3D11_FILTER_ANISOTROPIC;
        desc.MaxAnisotropy = 16;
    }
    desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    ColorToFloat4(t[D3DTSS_BORDERCOLOR], desc.BorderColor);
    desc.MinLOD = static_cast<float>(max_level);
    desc.MaxLOD = (mip == D3DTFP_NONE || mip == 0) ? desc.MinLOD : D3D11_FLOAT32_MAX;
    ID3D11SamplerState* state = nullptr;
    if (FAILED(g_device->CreateSamplerState(&desc, &state))) {
        return g_smp_point;
    }
    cache.entries.push_back({key, state});
    return state;
}

bool CreateFixedStates() {
    D3D11_BLEND_DESC blend{};
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED |
                                                  D3D11_COLOR_WRITE_ENABLE_GREEN |
                                                  D3D11_COLOR_WRITE_ENABLE_BLUE;
    if (FAILED(g_device->CreateBlendState(&blend, &g_blend_copy_rgb))) {
        return false;
    }
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(g_device->CreateBlendState(&blend, &g_blend_copy_all))) {
        return false;
    }
    blend.RenderTarget[0].RenderTargetWriteMask = 0;
    if (FAILED(g_device->CreateBlendState(&blend, &g_blend_none))) {
        return false;
    }
    {
        D3D11_BLEND_DESC b{};
        b.AlphaToCoverageEnable = TRUE;
        b.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED |
                                                  D3D11_COLOR_WRITE_ENABLE_GREEN |
                                                  D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (FAILED(g_device->CreateBlendState(&b, &g_blend_a2c))) {
            g_blend_a2c = nullptr;
        }
    }
    {
        D3D11_BLEND_DESC b{};
        D3D11_RENDER_TARGET_BLEND_DESC& t = b.RenderTarget[0];
        t.BlendEnable = TRUE;
        t.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        t.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        t.BlendOp = D3D11_BLEND_OP_ADD;
        t.SrcBlendAlpha = D3D11_BLEND_ZERO;
        t.DestBlendAlpha = D3D11_BLEND_ONE;
        t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
                                  D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (FAILED(g_device->CreateBlendState(&b, &g_blend_over_rgb))) {
            g_blend_over_rgb = nullptr;
        }
        t.SrcBlend = D3D11_BLEND_ZERO;
        t.DestBlend = D3D11_BLEND_SRC_COLOR;
        if (FAILED(g_device->CreateBlendState(&b, &g_blend_mul_rgb))) {
            g_blend_mul_rgb = nullptr;
        }
        t.SrcBlend = D3D11_BLEND_ONE;
        t.DestBlend = D3D11_BLEND_ONE;
        if (FAILED(g_device->CreateBlendState(&b, &g_blend_add_rgb))) {
            g_blend_add_rgb = nullptr;
        }
    }
    D3D11_DEPTH_STENCIL_DESC depth{};
    if (FAILED(g_device->CreateDepthStencilState(&depth, &g_depth_off))) {
        return false;
    }
    depth.DepthEnable = TRUE;
    depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
    if (FAILED(g_device->CreateDepthStencilState(&depth, &g_depth_always))) {
        return false;
    }
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = FALSE;
    raster.ScissorEnable = FALSE;
    if (FAILED(g_device->CreateRasterizerState(&raster, &g_raster_quad))) {
        return false;
    }
    D3D11_SAMPLER_DESC smp{};
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = 0;
    smp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    if (FAILED(g_device->CreateSamplerState(&smp, &g_smp_point))) {
        return false;
    }
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    if (FAILED(g_device->CreateSamplerState(&smp, &g_smp_linear))) {
        return false;
    }
    {
        D3D11_SAMPLER_DESC w = smp;
        w.AddressU = w.AddressV = w.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        w.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(g_device->CreateSamplerState(&w, &g_smp_wrap))) {
            g_smp_wrap = nullptr;
        }
        D3D11_SAMPLER_DESC c = smp;
        c.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(g_device->CreateSamplerState(&c, &g_smp_clamp_mip))) {
            g_smp_clamp_mip = nullptr;
        }
    }
    if (!CreateGpuTexture(GpuKind::Texture, 1, 1, 1, &g_white)) {
        return false;
    }
    const DWORD white = 0xFFFFFFFF;
    UploadBgra(&g_white, 0, nullptr, &white, 4);
    return true;
}

// ---------------------------------------------------------------------------
// Swap chain (the primary surface's window)
// ---------------------------------------------------------------------------

struct Swap {
    HWND hwnd = nullptr;
    IDXGISwapChain1* chain = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    UINT width = 0;
    UINT height = 0;
} g_swap;

void ReleaseSwap() {
    if (g_swap.rtv) {
        g_swap.rtv->Release();
    }
    if (g_swap.chain) {
        g_swap.chain->Release();
    }
    g_swap = Swap{};
}

bool EnsureSwap(HWND hwnd, UINT width, UINT height) {
    if (g_swap.chain && g_swap.hwnd == hwnd && g_swap.width == width && g_swap.height == height) {
        return true;
    }
    g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    Invalidate();
    if (g_swap.chain && g_swap.hwnd == hwnd) {
        if (g_swap.rtv) {
            g_swap.rtv->Release();
            g_swap.rtv = nullptr;
        }
        HRESULT hr = g_swap.chain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED(hr)) {
            Log("d3d11: ResizeBuffers %ux%u failed (%08lX)\n", width, height, hr);
            ReleaseSwap();
        }
    } else {
        ReleaseSwap();
    }
    if (!g_swap.chain) {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = width;
        desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        HRESULT hr = g_factory->CreateSwapChainForHwnd(g_device, hwnd, &desc, nullptr, nullptr,
                                                       &g_swap.chain);
        if (FAILED(hr)) {
            Log("d3d11: CreateSwapChainForHwnd failed (%08lX)\n", hr);
            g_swap.chain = nullptr;
            return false;
        }
        // The game and the hook handle Alt+Enter and window changes.
        g_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
        Log("d3d11: swap chain %ux%u on window %p\n", width, height, hwnd);
    }
    g_swap.hwnd = hwnd;
    g_swap.width = width;
    g_swap.height = height;
    ID3D11Texture2D* back = nullptr;
    if (FAILED(g_swap.chain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                       reinterpret_cast<void**>(&back)))) {
        return false;
    }
    HRESULT hr = g_device->CreateRenderTargetView(back, nullptr, &g_swap.rtv);
    back->Release();
    return SUCCEEDED(hr);
}

// ---------------------------------------------------------------------------
// Quads (Blt onto a render target, colour fill, depth clear, present)
// ---------------------------------------------------------------------------

struct QuadConstants {
    float pos[4];
    float uv[4];
    float color[4];
    float depth[4];
    float extra[4];  // terrain compositing: the colour's origin and 1 / repeat (issue #69)
};

void SetViewport(UINT width, UINT height) {
    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f,
                      1.0f};
    g_ctx->RSSetViewports(1, &vp);
}

// Draws a quad covering |rect| (pixels of a width x height target).
void DrawQuad(const RECT& rect, UINT width, UINT height, const float* uv, const float* color,
              float depth, const float* depth_yzw = nullptr) {
    QuadConstants q{};
    q.pos[0] = rect.left * 2.0f / width - 1.0f;
    q.pos[1] = 1.0f - rect.top * 2.0f / height;
    q.pos[2] = rect.right * 2.0f / width - 1.0f;
    q.pos[3] = 1.0f - rect.bottom * 2.0f / height;
    if (uv) {
        memcpy(q.uv, uv, sizeof(q.uv));
    }
    if (color) {
        memcpy(q.color, color, sizeof(q.color));
    }
    q.depth[0] = depth;
    if (depth_yzw) {
        memcpy(&q.depth[1], depth_yzw, 3 * sizeof(float));
    }
    g_ctx->UpdateSubresource(g_cb_quad, 0, nullptr, &q, 0, 0);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_ctx->VSSetShader(g_vs_quad, nullptr, 0);
    g_ctx->VSSetConstantBuffers(1, 1, &g_cb_quad);
    g_ctx->PSSetConstantBuffers(1, 1, &g_cb_quad);
    g_ctx->RSSetState(g_raster_quad);
    g_ctx->Draw(4, 0);
}

void UnbindTextures() {
    ID3D11ShaderResourceView* none[2] = {};
    g_ctx->PSSetShaderResources(0, 2, none);
}

bool ClipRect(RECT* r, UINT width, UINT height) {
    RECT all = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    return IntersectRect(r, r, &all) != FALSE;
}

// ---------------------------------------------------------------------------
// Anti-aliasing ([graphics] antialias, issue #71): multisampled twins of the
// mission's render target and depth buffer (GpuTexture::ms_*).
// ---------------------------------------------------------------------------

void ReleaseTwin(GpuTexture* t) {
    if (t->ms_rtv && g_bound.rtv == t->ms_rtv) {
        g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
        g_bound.rtv = nullptr;
        g_bound.dsv = nullptr;
    }
    if (t->ms_dsv && g_bound.dsv == t->ms_dsv) {
        g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
        g_bound.rtv = nullptr;
        g_bound.dsv = nullptr;
    }
    if (t->ms_rtv) t->ms_rtv->Release();
    if (t->ms_dsv) t->ms_dsv->Release();
    if (t->ms_tex) t->ms_tex->Release();
    t->ms_rtv = nullptr;
    t->ms_dsv = nullptr;
    t->ms_tex = nullptr;
    t->ms_samples = 0;
    t->ms_newer = false;
    t->single_newer = false;
}

// The largest count up to |want| both formats support (0: none).
UINT SupportedSamples(UINT want) {
    static UINT cached_want = 0, cached = 0;
    if (want == cached_want) {
        return cached;
    }
    cached_want = want;
    cached = 0;
    for (UINT n = want; n >= 2; n /= 2) {
        UINT q1 = 0, q2 = 0;
        if (SUCCEEDED(g_device->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, n, &q1)) &&
            SUCCEEDED(g_device->CheckMultisampleQualityLevels(DXGI_FORMAT_D24_UNORM_S8_UINT, n, &q2)) &&
            q1 > 0 && q2 > 0) {
            cached = n;
            break;
        }
    }
    Log("d3d11: anti-aliasing %ux requested, %ux used\n", want, cached);
    return cached;
}

bool EnsureTwin(GpuTexture* t, UINT samples) {
    if (t->ms_tex && t->ms_samples == samples) {
        return true;
    }
    ReleaseTwin(t);
    const bool depth = t->kind == GpuKind::Depth;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = t->width;
    desc.Height = t->height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = depth ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = samples;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET;
    HRESULT hr = g_device->CreateTexture2D(&desc, nullptr, &t->ms_tex);
    if (SUCCEEDED(hr)) {
        hr = depth ? g_device->CreateDepthStencilView(t->ms_tex, nullptr, &t->ms_dsv)
                   : g_device->CreateRenderTargetView(t->ms_tex, nullptr, &t->ms_rtv);
    }
    if (FAILED(hr)) {
        Log("d3d11: %ux anti-aliasing twin %ux%u failed (%08lX)\n", samples, t->width, t->height, hr);
        ReleaseTwin(t);
        return false;
    }
    t->ms_samples = samples;
    if (depth) {
        g_ctx->ClearDepthStencilView(t->ms_dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    } else {
        t->single_newer = true;  // the twin starts from the target's picture
    }
    return true;
}

// The twin's drawing into the target itself (before anything else reads or
// writes the target).
void Resolve(GpuTexture* t) {
    if (t && t->ms_tex && t->ms_newer && t->kind == GpuKind::RenderTarget) {
        g_ctx->ResolveSubresource(t->tex, 0, t->ms_tex, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
        t->ms_newer = false;
    }
}

// The target itself was written (after Resolve): the twin is out of date.
void Touched(GpuTexture* t) {
    if (t && t->ms_tex) {
        t->single_newer = true;
    }
}

// The target's picture into the twin, before drawing into the twin.
void BringTwinUp(GpuTexture* t) {
    if (!t->ms_rtv || !t->single_newer || !t->srv) {
        return;
    }
    const RECT all = {0, 0, static_cast<LONG>(t->width), static_cast<LONG>(t->height)};
    const float uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    g_ctx->OMSetRenderTargets(1, &t->ms_rtv, nullptr);
    SetViewport(t->width, t->height);
    g_ctx->OMSetBlendState(g_blend_copy_all, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_depth_off, 0);
    g_ctx->PSSetShader(g_ps_blt, nullptr, 0);
    g_ctx->PSSetShaderResources(0, 1, &t->srv);
    g_ctx->PSSetSamplers(0, 1, &g_smp_point);
    DrawQuad(all, t->width, t->height, uv, nullptr, 0.0f);
    UnbindTextures();
    Invalidate();
    t->single_newer = false;
}

// Samples for a draw into s->target (0: draw into the target itself):
// missions only, with the enhanced look, into a render target that has a
// depth buffer of its size (the 3D picture) or already has a twin.
UINT DrawSamples(const DrawState* s) {
    const UINT want = mw4hdtex::Antialias();
    GpuTexture* rt = s->target;
    if (want < 2 || !rt || rt->kind != GpuKind::RenderTarget || mw4ddraw::ShellMode() != 0) {
        return 0;
    }
    if (s->depth && (s->depth->width != rt->width || s->depth->height != rt->height)) {
        return 0;
    }
    if (!s->depth && !rt->ms_tex) {
        return 0;
    }
    return SupportedSamples(want);
}

// ---------------------------------------------------------------------------
// Frame capture (development, [debug] automation=1): the client area as
// shown, like the Direct3D 7 path's capture.
// ---------------------------------------------------------------------------

// Writes |rect| of |texture| (nullptr = the swap chain's back buffer) as a
// 24-bit BMP.
void WriteShot(const wchar_t* path, ID3D11Texture2D* texture, RECT rect) {
    ID3D11Texture2D* back = texture;
    if (back) {
        back->AddRef();
    } else if (FAILED(g_swap.chain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                              reinterpret_cast<void**>(&back)))) {
        return;
    }
    D3D11_TEXTURE2D_DESC desc;
    back->GetDesc(&desc);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    if (IsRectEmpty(&rect)) {
        rect = {0, 0, static_cast<LONG>(desc.Width), static_cast<LONG>(desc.Height)};
    }
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_device->CreateTexture2D(&desc, nullptr, &staging))) {
        back->Release();
        return;
    }
    g_ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, back, 0, nullptr);
    back->Release();
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(g_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
        const int width = rect.right - rect.left;
        const int height = rect.bottom - rect.top;
        const DWORD stride = (width * 3 + 3) & ~3u;
        std::vector<BYTE> image(static_cast<size_t>(stride) * height);
        for (int y = 0; y < height; ++y) {
            const BYTE* src = static_cast<const BYTE*>(mapped.pData) +
                              mapped.RowPitch * (rect.top + y) + rect.left * 4;
            BYTE* dst = image.data() + static_cast<size_t>(stride) * (height - 1 - y);
            for (int x = 0; x < width; ++x) {
                dst[x * 3 + 0] = src[x * 4 + 0];
                dst[x * 3 + 1] = src[x * 4 + 1];
                dst[x * 3 + 2] = src[x * 4 + 2];
            }
        }
        g_ctx->Unmap(staging, 0);
        BITMAPINFOHEADER info{};
        info.biSize = sizeof(info);
        info.biWidth = width;
        info.biHeight = height;
        info.biPlanes = 1;
        info.biBitCount = 24;
        info.biCompression = BI_RGB;
        BITMAPFILEHEADER header{};
        header.bfType = 0x4D42;
        header.bfOffBits = sizeof(header) + sizeof(info);
        header.bfSize = header.bfOffBits + static_cast<DWORD>(image.size());
        HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(file, &header, sizeof(header), &written, nullptr);
            WriteFile(file, &info, sizeof(info), &written, nullptr);
            WriteFile(file, image.data(), static_cast<DWORD>(image.size()), &written, nullptr);
            CloseHandle(file);
            Log("shot: %ls (%dx%d, d3d11)\n", path, width, height);
        }
    }
    staging->Release();
}

// ---------------------------------------------------------------------------
// Vertices
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
struct Vertex {  // FVF 0x1C4
    float x, y, z, rhw;
    DWORD diffuse;
    DWORD specular;
    float u, v;
};
#pragma pack(pop)
static_assert(sizeof(Vertex) == 32, "vertex layout");

// ---------------------------------------------------------------------------
// [debug] light_fit (issue #71 experiment, normal mapping): the game lights
// its vertices itself (brightness = ambient + sun . normal, Blade's lit
// formats) and hands over screen positions. Each mission frame the sun is
// fitted back: view-space triangle normals from screen x, y and 1 / rhw (the
// game's fixed 90-degree horizontal field of view, 4:3 vertical), least
// squares over the vertex-lit triangles; "up" from the unlit ground. Logged
// every 60 frames; the picture is not changed. The sun's height above the
// ground (asin of sun . up) must hold still while the camera turns.
// ---------------------------------------------------------------------------

struct LightFitSums {
    double ata[4][4];
    double aty[4];
    double yy;
    long tris;
    long draws;
    double up[3];      // area-weighted normals of the composited ground tiles
    double up_all[3];  // of every unlit triangle (when no ground tile is drawn)
};
LightFitSums g_lf{};
double g_lf_prev[4] = {};
bool g_lf_have_prev = false;
unsigned g_lf_frames = 0;
// The sun smoothed over frames whose fit explains enough (r2 >= 0.4).
double g_lf_smooth[3] = {};
bool g_lf_have_smooth = false;

bool ViewPos(const Vertex& v, double w, double h, double out[3]) {
    if (!(v.rhw > 1e-8f)) {
        return false;
    }
    const double z = 1.0 / v.rhw;
    out[0] = (v.x - w * 0.5) * z / (w * 0.5);
    out[1] = -(v.y - h * 0.5) * z / (h / 1.5);
    out[2] = z;
    return true;
}

double Brightness(DWORD c) {
    return (((c >> 16) & 255) + ((c >> 8) & 255) + (c & 255)) / (3.0 * 255.0);
}

void LightFitDraw(const DrawState* s, const Vertex* v, DWORD count, const WORD* idx, DWORD icount) {
    const DWORD n = idx ? icount : count;
    if (n < 3 || !s->target) {
        return;
    }
    const DWORD first = v[idx ? idx[0] : 0].diffuse & 0xFFFFFF;
    bool lit = false;
    for (DWORD i = 0; i < n && !lit; ++i) {
        const DWORD k = idx ? idx[i] : i;
        lit = k < count && (v[k].diffuse & 0xFFFFFF) != first;
    }
    const double w = s->target->width, h = s->target->height;
    long used = 0;
    for (DWORD t = 0; t + 2 < n; t += 3) {
        double p[3][3];
        double y = 0;
        bool ok = true;
        for (int k = 0; k < 3 && ok; ++k) {
            const DWORD i = idx ? idx[t + k] : t + k;
            ok = i < count && ViewPos(v[i], w, h, p[k]);
            if (ok) {
                y += Brightness(v[i].diffuse) / 3.0;
            }
        }
        if (!ok) {
            continue;
        }
        const double e1[3] = {p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2]};
        const double e2[3] = {p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2]};
        double nrm[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
                         e1[0] * e2[1] - e1[1] * e2[0]};
        const double len = std::sqrt(nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2]);
        if (len < 1e-9) {
            continue;
        }
        const double c[3] = {p[0][0] + p[1][0] + p[2][0], p[0][1] + p[1][1] + p[2][1],
                             p[0][2] + p[1][2] + p[2][2]};
        const double sign = (nrm[0] * c[0] + nrm[1] * c[1] + nrm[2] * c[2]) > 0 ? -1.0 : 1.0;
        for (double& x : nrm) {
            x *= sign / len;
        }
        if (!lit) {
            const bool ground = s->texture[0] && s->texture[0]->hd_terrain;
            for (int k = 0; k < 3; ++k) {
                g_lf.up_all[k] += nrm[k] * len;
                if (ground) {
                    g_lf.up[k] += nrm[k] * len;
                }
            }
            continue;
        }
        // Faces the last fit puts in the shade carry no sun term (the clamp).
        if (g_lf_have_prev &&
            nrm[0] * g_lf_prev[1] + nrm[1] * g_lf_prev[2] + nrm[2] * g_lf_prev[3] <= 0) {
            continue;
        }
        const double x[4] = {1.0, nrm[0], nrm[1], nrm[2]};
        for (int r = 0; r < 4; ++r) {
            for (int q = 0; q < 4; ++q) {
                g_lf.ata[r][q] += x[r] * x[q];
            }
            g_lf.aty[r] += x[r] * y;
        }
        g_lf.yy += y * y;
        ++used;
    }
    if (used) {
        ++g_lf.draws;
        g_lf.tris += used;
    }
}

void LightFitFrame() {
    ++g_lf_frames;
    if (g_lf.tris >= 50) {
        double a[4][5];
        for (int r = 0; r < 4; ++r) {
            for (int q = 0; q < 4; ++q) {
                a[r][q] = g_lf.ata[r][q];
            }
            a[r][4] = g_lf.aty[r];
        }
        bool ok = true;
        for (int col = 0; col < 4 && ok; ++col) {
            int piv = col;
            for (int r = col + 1; r < 4; ++r) {
                if (std::fabs(a[r][col]) > std::fabs(a[piv][col])) {
                    piv = r;
                }
            }
            if (std::fabs(a[piv][col]) < 1e-9) {
                ok = false;
                break;
            }
            for (int q = 0; q < 5; ++q) {
                std::swap(a[col][q], a[piv][q]);
            }
            for (int r = 0; r < 4; ++r) {
                if (r != col) {
                    const double f = a[r][col] / a[col][col];
                    for (int q = col; q < 5; ++q) {
                        a[r][q] -= f * a[col][q];
                    }
                }
            }
        }
        if (ok) {
            double sol[4];
            for (int r = 0; r < 4; ++r) {
                sol[r] = a[r][4] / a[r][r];
            }
            double fit = 0;  // sol' A'A sol - 2 sol' A'y + y'y
            for (int r = 0; r < 4; ++r) {
                for (int q = 0; q < 4; ++q) {
                    fit += sol[r] * g_lf.ata[r][q] * sol[q];
                }
                fit -= 2 * sol[r] * g_lf.aty[r];
            }
            const double sse = fit + g_lf.yy;
            const double nn = static_cast<double>(g_lf.tris);
            const double mean = g_lf.aty[0] / nn;
            const double sst = g_lf.yy - nn * mean * mean;
            const double r2 = sst > 1e-12 ? 1.0 - sse / sst : 0.0;
            memcpy(g_lf_prev, sol, sizeof(sol));
            g_lf_have_prev = true;
            const double k = std::sqrt(sol[1] * sol[1] + sol[2] * sol[2] + sol[3] * sol[3]);
            if (r2 >= 0.4 && k > 1e-6) {
                for (int q = 0; q < 3; ++q) {
                    const double d = sol[q + 1] / k;
                    g_lf_smooth[q] = g_lf_have_smooth ? g_lf_smooth[q] * 0.9 + d * 0.1 : d;
                }
                g_lf_have_smooth = true;
            }
            const double gl = std::sqrt(g_lf.up[0] * g_lf.up[0] + g_lf.up[1] * g_lf.up[1] +
                                        g_lf.up[2] * g_lf.up[2]);
            const bool from_ground = gl > 1e-9;
            if (!from_ground) {
                memcpy(g_lf.up, g_lf.up_all, sizeof(g_lf.up));
            }
            if (g_lf_frames % 60 == 0) {
                const double ul = std::sqrt(g_lf.up[0] * g_lf.up[0] + g_lf.up[1] * g_lf.up[1] +
                                            g_lf.up[2] * g_lf.up[2]);
                double sm_elev = -99;
                const double sl = std::sqrt(g_lf_smooth[0] * g_lf_smooth[0] + g_lf_smooth[1] * g_lf_smooth[1] +
                                            g_lf_smooth[2] * g_lf_smooth[2]);
                if (g_lf_have_smooth && sl > 1e-9 && ul > 1e-9) {
                    const double d = (g_lf_smooth[0] * g_lf.up[0] + g_lf_smooth[1] * g_lf.up[1] +
                                      g_lf_smooth[2] * g_lf.up[2]) / (sl * ul);
                    sm_elev = std::asin(d < -1 ? -1 : d > 1 ? 1 : d) * 57.29578;
                }
                Log("light: smoothed sun height %.1f deg (up from %s)\n", sm_elev,
                    from_ground ? "ground tiles" : "all unlit");
                double elev = -99;
                if (k > 1e-6 && ul > 1e-9) {
                    const double d = (sol[1] * g_lf.up[0] + sol[2] * g_lf.up[1] + sol[3] * g_lf.up[2]) / (k * ul);
                    elev = std::asin(d < -1 ? -1 : d > 1 ? 1 : d) * 57.29578;
                }
                Log("light: ambient %.3f sun %.3f dir (%.3f %.3f %.3f), up (%.2f %.2f %.2f), sun height %.1f deg, "
                    "r2 %.3f, rms %.3f, %ld triangles in %ld draws\n",
                    sol[0], k, k > 1e-6 ? sol[1] / k : 0, k > 1e-6 ? sol[2] / k : 0, k > 1e-6 ? sol[3] / k : 0,
                    ul > 1e-9 ? g_lf.up[0] / ul : 0, ul > 1e-9 ? g_lf.up[1] / ul : 0, ul > 1e-9 ? g_lf.up[2] / ul : 0,
                    elev, r2, std::sqrt(sse > 0 ? sse / nn : 0), g_lf.tris, g_lf.draws);
            }
        }
    }
    g_lf = LightFitSums{};
}

constexpr DWORD kGameFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_SPECULAR | D3DFVF_TEX1;

// Stride of a flexible vertex format, or 0 when it is not pre-transformed.
UINT FvfLayout(DWORD fvf, UINT* diffuse, UINT* specular, UINT* tex) {
    if ((fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW) {
        return 0;
    }
    UINT offset = 16;
    if (fvf & D3DFVF_RESERVED1) {
        offset += 4;
    }
    *diffuse = *specular = *tex = ~0u;
    if (fvf & D3DFVF_DIFFUSE) {
        *diffuse = offset;
        offset += 4;
    }
    if (fvf & D3DFVF_SPECULAR) {
        *specular = offset;
        offset += 4;
    }
    const UINT count = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    for (UINT i = 0; i < count; ++i) {
        const UINT format = (fvf >> (16 + i * 2)) & 3;  // 0 = 2 floats, 1 = 3, 2 = 4, 3 = 1
        const UINT floats = format == 0 ? 2 : format == 1 ? 3 : format == 2 ? 4 : 1;
        if (i == 0) {
            *tex = offset;
        }
        offset += floats * 4;
    }
    return offset;
}

std::vector<Vertex> g_convert;
std::vector<WORD> g_fan;
bool g_draw_lit = false;  // this draw is lit per pixel (issue #71)

const void* GameVertices(DWORD fvf, const void* vertices, DWORD count) {
    if (fvf == kGameFvf) {
        return vertices;
    }
    UINT diffuse, specular, tex;
    const UINT stride = FvfLayout(fvf, &diffuse, &specular, &tex);
    if (!stride) {
        return nullptr;
    }
    g_convert.resize(count);
    const BYTE* src = static_cast<const BYTE*>(vertices);
    for (DWORD i = 0; i < count; ++i, src += stride) {
        Vertex& v = g_convert[i];
        memcpy(&v.x, src, 16);
        v.diffuse = diffuse != ~0u ? *reinterpret_cast<const DWORD*>(src + diffuse) : 0xFFFFFFFF;
        v.specular = specular != ~0u ? *reinterpret_cast<const DWORD*>(src + specular) : 0;
        if (tex != ~0u) {
            memcpy(&v.u, src + tex, 8);
        } else {
            v.u = v.v = 0.0f;
        }
    }
    return g_convert.data();
}

void LogOnce(const char* what, DWORD value) {
    static unsigned long long seen[64];
    static int count = 0;
    const unsigned long long key =
        (static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(what)) << 32) | value;
    for (int i = 0; i < count; ++i) {
        if (seen[i] == key) {
            return;
        }
    }
    if (count < 64) {
        seen[count++] = key;
    }
    Log("d3d11: %s %lu (0x%lX)\n", what, value, value);
}

// Binds the device's pipeline for a draw. Returns false when it cannot draw.
bool ApplyState(DrawState* s, bool* into_twin) {
    GpuTexture* rt = s->target;
    *into_twin = false;
    if (!rt || !rt->rtv) {
        return false;
    }
    // A render target sampled as a texture: its twin's drawing first.
    for (int stage = 0; stage < 2; ++stage) {
        if (s->texture[stage] && s->texture[stage] != rt) {
            Resolve(s->texture[stage]);
        }
    }
    ID3D11RenderTargetView* rtv = rt->rtv;
    ID3D11DepthStencilView* dsv = s->depth ? s->depth->dsv : nullptr;
    const UINT samples = DrawSamples(s);
    if (samples && EnsureTwin(rt, samples) && (!s->depth || EnsureTwin(s->depth, samples))) {
        BringTwinUp(rt);
        rtv = rt->ms_rtv;
        dsv = s->depth ? s->depth->ms_dsv : nullptr;
        *into_twin = true;
    } else {
        Resolve(rt);
    }
    if (g_bound.rtv != rtv || g_bound.dsv != dsv) {
        g_ctx->OMSetRenderTargets(1, &rtv, dsv);
        g_bound.rtv = rtv;
        g_bound.dsv = dsv;
    }
    if (g_bound.vp_w != rt->width || g_bound.vp_h != rt->height) {
        SetViewport(rt->width, rt->height);
        g_bound.vp_w = rt->width;
        g_bound.vp_h = rt->height;
    }
    if (!g_bound.main_pipeline) {
        g_ctx->IASetInputLayout(g_layout);
        g_ctx->VSSetShader(g_vs_main, nullptr, 0);
        g_ctx->VSSetConstantBuffers(0, 1, &g_cb_frame);
        g_ctx->PSSetConstantBuffers(0, 1, &g_cb_stages);
        UINT stride = sizeof(Vertex);
        UINT offset = 0;
        g_ctx->IASetVertexBuffers(0, 1, &g_vb, &stride, &offset);
        g_ctx->IASetIndexBuffer(g_ib, DXGI_FORMAT_R16_UINT, 0);
        g_bound.main_pipeline = true;
        g_bound.ps = nullptr;
        g_bound.topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        g_bound.blend = nullptr;
        g_bound.depth = nullptr;
        g_bound.raster = nullptr;
    }
    float frame[8] = {static_cast<float>(rt->width), static_cast<float>(rt->height), 0, 0, 0, 0, 0, 0};
    {
        mw4fx::FrameLight fl;
        if (g_draw_lit && mw4fx::GetFrameLight(&fl) && fl.fx != 0.0f && fl.fy != 0.0f) {
            frame[4] = fl.fx;
            frame[5] = fl.fy;
            frame[6] = fl.cx;
            frame[7] = fl.cy;
        }
    }
    if (memcmp(frame, g_bound.frame, sizeof(frame)) != 0) {
        g_ctx->UpdateSubresource(g_cb_frame, 0, nullptr, frame, 0, 0);
        memcpy(g_bound.frame, frame, sizeof(frame));
    }
    // Viewport: Direct3D 7 clips pre-transformed primitives to it.
    D3D11_RECT sc;
    sc.left = static_cast<LONG>(s->viewport.dwX);
    sc.top = static_cast<LONG>(s->viewport.dwY);
    sc.right = static_cast<LONG>(s->viewport.dwX + s->viewport.dwWidth);
    sc.bottom = static_cast<LONG>(s->viewport.dwY + s->viewport.dwHeight);
    if (s->viewport.dwWidth == 0 || s->viewport.dwHeight == 0) {
        sc = {0, 0, static_cast<LONG>(rt->width), static_cast<LONG>(rt->height)};
    }
    if (memcmp(&sc, &g_bound.scissor, sizeof(sc)) != 0) {
        g_ctx->RSSetScissorRects(1, &sc);
        g_bound.scissor = sc;
    }

    ID3D11PixelShader* ps = s->rs[D3DRENDERSTATE_SHADEMODE] == D3DSHADE_FLAT ? g_ps_flat
                                                                             : g_ps_gouraud;
    if (ps != g_bound.ps) {
        g_ctx->PSSetShader(ps, nullptr, 0);
        g_bound.ps = ps;
    }
    ID3D11DepthStencilState* depth = DepthFor(*s);
    if (depth != g_bound.depth) {
        g_ctx->OMSetDepthStencilState(depth, 0);
        g_bound.depth = depth;
    }
    ID3D11RasterizerState* raster = RasterFor(*s);
    if (raster != g_bound.raster) {
        g_ctx->RSSetState(raster);
        g_bound.raster = raster;
    }

    struct {
        int s0c[4], s0a[4], s1c[4], s1a[4];
        float tfactor[4];
        float fog[4];
        int misc[4];
        float tone[4];
        int misc2[4];
        float lsun[4];
        float lcol[4];
        float lamb[4];
        float lrelief[4];
        float lpt[16][4];
        float lsm[4][4];
    } c{};
    static_assert(sizeof(c) == 528, "stage constants");
    static_assert(sizeof(c) == sizeof(g_bound.stages), "stage constants cache");
    const DWORD* t0 = s->tss[0];
    const DWORD* t1 = s->tss[1];
    c.s0c[0] = static_cast<int>(t0[D3DTSS_COLOROP]);
    c.s0c[1] = static_cast<int>(t0[D3DTSS_COLORARG1]);
    c.s0c[2] = static_cast<int>(t0[D3DTSS_COLORARG2]);
    c.s0c[3] = static_cast<int>(t0[D3DTSS_ALPHAOP]);
    c.s0a[0] = static_cast<int>(t0[D3DTSS_ALPHAARG1]);
    c.s0a[1] = static_cast<int>(t0[D3DTSS_ALPHAARG2]);
    c.s1c[0] = static_cast<int>(t1[D3DTSS_COLOROP]);
    c.s1c[1] = static_cast<int>(t1[D3DTSS_COLORARG1]);
    c.s1c[2] = static_cast<int>(t1[D3DTSS_COLORARG2]);
    c.s1c[3] = static_cast<int>(t1[D3DTSS_ALPHAOP]);
    c.s1a[0] = static_cast<int>(t1[D3DTSS_ALPHAARG1]);
    c.s1a[1] = static_cast<int>(t1[D3DTSS_ALPHAARG2]);
    ColorToFloat4(s->rs[D3DRENDERSTATE_TEXTUREFACTOR], c.tfactor);
    ColorToFloat4(s->rs[D3DRENDERSTATE_FOGCOLOR], c.fog);
    if (s->rs[D3DRENDERSTATE_ALPHATESTENABLE]) {
        DWORD func = s->rs[D3DRENDERSTATE_ALPHAFUNC];
        c.misc[0] = (func >= 1 && func <= 8) ? static_cast<int>(func) : 8;
        if (c.misc[0] == 8) {
            c.misc[0] = 0;  // ALWAYS
        }
        c.misc[1] = static_cast<int>(s->rs[D3DRENDERSTATE_ALPHAREF] & 0xFF);
        // A cut-out sprite's upscaled copy (issue #69) keeps a smooth alpha on
        // every level: cut at one half, its outline is a curve at any
        // distance (with the game's "more than 0" the soft rim would show).
        const GpuTexture* t0tex = s->texture[0];
        if (c.misc[0] != 0 && t0tex && t0tex->hd && t0tex->hd_cutout && mw4hdtex::Enhanced() && !g_flat_icon) {
            c.misc[0] = D3DCMP_GREATEREQUAL;
            c.misc[1] = 128;
        }
    }
    for (int stage = 0; stage < 2; ++stage) {
        const GpuTexture* tx = s->texture[stage];
        const bool toned = tx && tx->hd && mw4hdtex::Enhanced() && !g_flat_icon;
        c.tone[stage * 2] = toned ? tx->hd_gain : 1.0f;
        c.tone[stage * 2 + 1] = toned ? tx->hd_gamma : 1.0f;
    }
    c.misc[2] = s->rs[D3DRENDERSTATE_FOGENABLE] ? 1 : 0;
    c.misc[3] = s->rs[D3DRENDERSTATE_SPECULARENABLE] ? 1 : 0;
    if (s->rs[D3DRENDERSTATE_FOGENABLE] && s->rs[D3DRENDERSTATE_FOGTABLEMODE] != D3DFOG_NONE) {
        LogOnce("table fog mode (not emulated)", s->rs[D3DRENDERSTATE_FOGTABLEMODE]);
    }
    // Anti-aliasing (issue #71): an alpha-tested cut-out in the 3D picture
    // (depth on, no blending; "more than" the reference) drawn as coverage
    // of the multisampled twin, so its outline is smooth.
    const bool cut = c.misc[0] == D3DCMP_GREATER || c.misc[0] == D3DCMP_GREATEREQUAL ||
                     (c.misc[0] == D3DCMP_NOTEQUAL && c.misc[1] == 0);
    c.misc2[0] = *into_twin && g_blend_a2c && cut && !s->rs[D3DRENDERSTATE_ALPHABLENDENABLE] &&
                         s->rs[D3DRENDERSTATE_ZENABLE] && s->depth
                     ? 1
                     : 0;
    // An upscaled 1-bit mask (lattices, railings) drawn as coverage: its
    // levels blended (linear mips, below) and cut at one half, the mask's
    // own edge. With the game's "not 0" on stepped mip levels the outline
    // crept along thin bars as the view moved (owner, 2026-12-09: "like an
    // escalator" on the oil rig's derrick).
    const GpuTexture* mask_tex = s->texture[0];
    const bool a2c_mask = c.misc2[0] && mask_tex && mask_tex->hd && mw4hdtex::Enhanced() && !g_flat_icon &&
                          mask_tex->hd_alpha && !mask_tex->hd_cutout;
    if (a2c_mask) {
        c.misc[1] = 128;
    }
    if (g_draw_lit) {
        mw4fx::FrameLight light;
        if (mw4fx::GetFrameLight(&light)) {
            memcpy(c.lsun, light.to_sun, sizeof(float) * 3);
            c.lsun[3] = 1.0f;
            memcpy(c.lcol, light.sun, sizeof(float) * 3);
            c.lcol[3] = light.shadow;
            memcpy(c.lamb, light.ambient, sizeof(float) * 3);
            mw4fx::PointLight pts[mw4fx::kMaxPointLights];
            const int np = mw4fx::GetPointLights(pts);
            c.lrelief[2] = static_cast<float>(np);
            if (light.shm_on) {
                ID3D11ShaderResourceView* sv = mw4fx::ShadowMapView();
                UINT sw = 0, sh = 0;
                mw4fx::ShadowMapSize(&sw, &sh);
                if (sv && sw && sh) {
                    memcpy(c.lsm[0], light.shm, sizeof(float) * 4);
                    memcpy(c.lsm[1], light.v2w[0], sizeof(float) * 4);
                    memcpy(c.lsm[2], light.v2w[1], sizeof(float) * 4);
                    c.lsm[3][0] = 1.0f;
                    c.lsm[3][1] = light.cell;
                    c.lsm[3][2] = 1.0f / sw;
                    c.lsm[3][3] = 1.0f / sh;
                    if (g_bound.shadow_map != sv) {
                        g_ctx->PSSetShaderResources(3, 1, &sv);
                        g_ctx->PSSetSamplers(2, 1, &g_smp_linear);
                        g_bound.shadow_map = sv;
                    }
                }
            }
            c.lrelief[3] = static_cast<float>(mw4fx::DebugView());
            for (int q = 0; q < np; ++q) {
                memcpy(c.lpt[2 * q], pts[q].pos, sizeof(float) * 3);
                c.lpt[2 * q][3] = pts[q].outer;
                memcpy(c.lpt[2 * q + 1], pts[q].color, sizeof(float) * 3);
                c.lpt[2 * q + 1][3] = pts[q].inner;
            }
            GpuTexture* t0n = s->texture[0];
            const float relief = mw4fx::Relief();
            if (t0n && t0n->hd && !t0n->hd_normal && !t0n->hd_normal_tried && relief != 0.0f) {
                mw4hdtex::WantNormal(t0n);
            }
            if (t0n && t0n->hd_normal && relief != 0.0f) {
                c.lrelief[0] = relief;
                c.lrelief[1] = 1.0f;
                if (g_bound.normal != t0n->hd_normal) {
                    ID3D11ShaderResourceView* nv = t0n->hd_normal;
                    g_ctx->PSSetShaderResources(2, 1, &nv);
                    g_bound.normal = nv;
                }
            }
        }
    }
    ID3D11BlendState* blend = c.misc2[0] ? g_blend_a2c : BlendFor(*s);
    if (blend != g_bound.blend) {
        g_ctx->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);
        g_bound.blend = blend;
    }
    if (memcmp(&c, g_bound.stages, sizeof(c)) != 0) {
        g_ctx->UpdateSubresource(g_cb_stages, 0, nullptr, &c, 0, 0);
        memcpy(g_bound.stages, &c, sizeof(c));
    }

    for (int stage = 0; stage < 2; ++stage) {
        GpuTexture* tex = s->texture[stage];
        bool hd = false;
        ID3D11ShaderResourceView* srv = tex ? mw4hdtex::Pick(tex, &hd) : nullptr;
        if (tex && g_flat_icon && hd) {
            srv = tex->srv;
            hd = false;
        }
        if (stage == 0 && g_shadow_srv) {
            srv = g_shadow_srv;
        }
        if (!srv) {
            srv = g_white.srv;
            hd = false;
        }
        if (tex && tex == s->target) {
            srv = g_white.srv;  // cannot sample the target being drawn
            hd = false;
        }
        if (srv != g_bound.srv[stage]) {
            g_ctx->PSSetShaderResources(stage, 1, &srv);
            g_bound.srv[stage] = srv;
        }
        // An upscaled copy (issue #69) has a mip chain even where the game's
        // texture had none; without mips the larger picture would shimmer
        // more than the original at a distance. Cut-outs (alpha) step
        // between levels (their alpha is re-thresholded per level), so their
        // edges stay as hard as the original's.
        ID3D11SamplerState* smp;
        const DWORD mip = s->tss[stage][D3DTSS_MIPFILTER];
        const bool aniso = tex && mw4hdtex::Enhanced();
        const float terrain_bias = hd && tex->hd_terrain ? mw4hdtex::TerrainLodBias() : 0.0f;
        if (hd && (mip == D3DTFP_NONE || mip == 0 || tex->hd_alpha || tex->hd_cutout || terrain_bias != 0.0f)) {
            DWORD t[32];
            memcpy(t, s->tss[stage], sizeof(t));
            const bool smooth_mask = stage == 0 && a2c_mask;  // drawn as coverage (above)
            t[D3DTSS_MIPFILTER] = tex->hd_alpha && !tex->hd_cutout && !smooth_mask ? D3DTFP_POINT : D3DTFP_LINEAR;
            t[D3DTSS_MAXMIPLEVEL] = 0;
            if (tex->hd_cutout || smooth_mask) {
                t[D3DTSS_MAGFILTER] = D3DTFG_LINEAR;
                t[D3DTSS_MINFILTER] = D3DTFN_LINEAR;
            }
            if (terrain_bias != 0.0f) {
                // Composited terrain (issue #69): the fine detail of the 4x
                // tile fades out with distance (owner, 2026-12-04: the middle
                // distance read as noisy next to the original).
                const float b = AsFloat(t[D3DTSS_MIPMAPLODBIAS]) + terrain_bias;
                memcpy(&t[D3DTSS_MIPMAPLODBIAS], &b, sizeof(b));
            }
            smp = SamplerFor(t, aniso && (!tex->hd_alpha || tex->hd_cutout || smooth_mask));
        } else {
            smp = SamplerFor(s->tss[stage], aniso && !(hd && tex->hd_alpha));
        }
        if (smp != g_bound.smp[stage]) {
            g_ctx->PSSetSamplers(stage, 1, &smp);
            g_bound.smp[stage] = smp;
        }
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------

bool RenderInit() {
    if (g_init_tried) {
        return g_ready;
    }
    g_init_tried = true;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL got{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 4,
                                   D3D11_SDK_VERSION, &g_device, &got, &g_ctx);
    if (hr == E_INVALIDARG) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels + 1, 3,
                               D3D11_SDK_VERSION, &g_device, &got, &g_ctx);
    }
    if (FAILED(hr)) {
        Log("d3d11: D3D11CreateDevice failed (%08lX)\n", hr);
        return false;
    }
    IDXGIDevice* dxgi = nullptr;
    IDXGIAdapter* adapter = nullptr;
    if (SUCCEEDED(g_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi)))) {
        if (SUCCEEDED(dxgi->GetAdapter(&adapter))) {
            DXGI_ADAPTER_DESC desc{};
            adapter->GetDesc(&desc);
            Log("d3d11: device on %ls, feature level %x\n", desc.Description, got);
            adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&g_factory));
            adapter->Release();
        }
        dxgi->Release();
    }
    if (!g_factory) {
        Log("d3d11: no DXGI 1.2 factory\n");
        return false;
    }
    if (!CreateShaders()) {
        return false;
    }
    g_cb_frame = MakeConstantBuffer(32);
    g_cb_stages = MakeConstantBuffer(528);
    g_cb_quad = MakeConstantBuffer(sizeof(QuadConstants));
    if (!g_cb_frame || !g_cb_stages || !g_cb_quad ||
        !MakeRing(D3D11_BIND_VERTEX_BUFFER, 4 << 20, &g_vb, &g_vb_size) ||
        !MakeRing(D3D11_BIND_INDEX_BUFFER, 1 << 20, &g_ib, &g_ib_size) || !CreateFixedStates()) {
        Log("d3d11: resource setup failed\n");
        return false;
    }
    Invalidate();
    g_ready = true;
    return true;
}

void InitDrawState(DrawState* s, bool has_depth) {
    memset(s, 0, sizeof(*s));
    DWORD* rs = s->rs;
    rs[D3DRENDERSTATE_ZENABLE] = has_depth ? D3DZB_TRUE : D3DZB_FALSE;
    rs[D3DRENDERSTATE_FILLMODE] = D3DFILL_SOLID;
    rs[D3DRENDERSTATE_SHADEMODE] = D3DSHADE_GOURAUD;
    rs[D3DRENDERSTATE_ZWRITEENABLE] = TRUE;
    rs[D3DRENDERSTATE_LASTPIXEL] = TRUE;
    rs[D3DRENDERSTATE_SRCBLEND] = D3DBLEND_ONE;
    rs[D3DRENDERSTATE_DESTBLEND] = D3DBLEND_ZERO;
    rs[D3DRENDERSTATE_CULLMODE] = D3DCULL_CCW;
    rs[D3DRENDERSTATE_ZFUNC] = D3DCMP_LESSEQUAL;
    rs[D3DRENDERSTATE_ALPHAFUNC] = D3DCMP_ALWAYS;
    rs[D3DRENDERSTATE_TEXTUREPERSPECTIVE] = TRUE;
    rs[D3DRENDERSTATE_TEXTUREFACTOR] = 0xFFFFFFFF;
    rs[D3DRENDERSTATE_CLIPPING] = TRUE;
    rs[D3DRENDERSTATE_LIGHTING] = TRUE;
    rs[D3DRENDERSTATE_COLORVERTEX] = TRUE;
    for (int stage = 0; stage < 8; ++stage) {
        DWORD* t = s->tss[stage];
        t[D3DTSS_COLOROP] = stage == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE;
        t[D3DTSS_COLORARG1] = D3DTA_TEXTURE;
        t[D3DTSS_COLORARG2] = D3DTA_CURRENT;
        t[D3DTSS_ALPHAOP] = stage == 0 ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
        t[D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
        t[D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
        t[D3DTSS_TEXCOORDINDEX] = stage;
        t[D3DTSS_ADDRESS] = D3DTADDRESS_WRAP;
        t[D3DTSS_ADDRESSU] = D3DTADDRESS_WRAP;
        t[D3DTSS_ADDRESSV] = D3DTADDRESS_WRAP;
        t[D3DTSS_MAGFILTER] = D3DTFG_POINT;
        t[D3DTSS_MINFILTER] = D3DTFN_POINT;
        t[D3DTSS_MIPFILTER] = D3DTFP_NONE;
        t[D3DTSS_MAXANISOTROPY] = 1;
    }
}

bool CreateGpuTexture(GpuKind kind, UINT width, UINT height, UINT levels, GpuTexture* out) {
    *out = GpuTexture{};
    if (!g_device || width == 0 || height == 0) {
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = levels ? levels : 1;
    desc.ArraySize = 1;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    switch (kind) {
        case GpuKind::Depth:
            desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
            desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
            desc.MipLevels = 1;
            break;
        case GpuKind::RenderTarget:
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            desc.MipLevels = 1;
            break;
        default:
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            break;
    }
    HRESULT hr = g_device->CreateTexture2D(&desc, nullptr, &out->tex);
    if (FAILED(hr)) {
        Log("d3d11: CreateTexture2D %ux%u (%u levels, kind %d) failed (%08lX)\n", width, height,
            desc.MipLevels, static_cast<int>(kind), hr);
        return false;
    }
    if (kind == GpuKind::Depth) {
        hr = g_device->CreateDepthStencilView(out->tex, nullptr, &out->dsv);
    } else {
        hr = g_device->CreateShaderResourceView(out->tex, nullptr, &out->srv);
        if (SUCCEEDED(hr) && kind == GpuKind::RenderTarget) {
            hr = g_device->CreateRenderTargetView(out->tex, nullptr, &out->rtv);
        }
    }
    out->width = width;
    out->height = height;
    out->levels = desc.MipLevels;
    out->kind = kind;
    if (FAILED(hr)) {
        ReleaseGpuTexture(out);
        return false;
    }
    if (kind == GpuKind::RenderTarget) {
        const float black[4] = {0, 0, 0, 1};
        g_ctx->ClearRenderTargetView(out->rtv, black);
    } else if (kind == GpuKind::Depth) {
        g_ctx->ClearDepthStencilView(out->dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    }
    return true;
}

ID3D11Device* RenderDevice() { return g_device; }

void ForgetBound(ID3D11ShaderResourceView* srv) {
    for (int i = 0; i < 2; ++i) {
        if (srv && g_bound.srv[i] == srv) {
            ID3D11ShaderResourceView* none = nullptr;
            g_ctx->PSSetShaderResources(i, 1, &none);
            g_bound.srv[i] = nullptr;
        }
    }
}

void ReleaseGpuTexture(GpuTexture* t) {
    mw4hdtex::OnRelease(t);
    if (g_ctx) {
        ReleaseTwin(t);
    }
    if (g_ctx && (t->rtv || t->dsv || t->srv)) {
        // Do not leave a released view bound.
        if ((t->rtv && g_bound.rtv == t->rtv) || (t->dsv && g_bound.dsv == t->dsv)) {
            g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
            g_bound.rtv = nullptr;
            g_bound.dsv = nullptr;
        }
        for (int i = 0; i < 2; ++i) {
            if (t->srv && g_bound.srv[i] == t->srv) {
                ID3D11ShaderResourceView* none = nullptr;
                g_ctx->PSSetShaderResources(i, 1, &none);
                g_bound.srv[i] = nullptr;
            }
        }
    }
    if (t->srv) t->srv->Release();
    if (t->rtv) t->rtv->Release();
    if (t->dsv) t->dsv->Release();
    if (t->tex) t->tex->Release();
    *t = GpuTexture{};
}

void UploadBgra(GpuTexture* t, UINT level, const RECT* rect, const void* pixels, UINT pitch) {
    if (!t->tex || level >= t->levels) {
        return;
    }
    Resolve(t);
    Touched(t);
    const UINT lw = (t->width >> level) ? (t->width >> level) : 1;
    const UINT lh = (t->height >> level) ? (t->height >> level) : 1;
    D3D11_BOX box{0, 0, 0, lw, lh, 1};
    if (rect) {
        RECT r = *rect;
        if (!ClipRect(&r, lw, lh)) {
            return;
        }
        box.left = r.left;
        box.top = r.top;
        box.right = r.right;
        box.bottom = r.bottom;
    }
    g_ctx->UpdateSubresource(t->tex, level, &box, pixels, pitch, 0);
}

bool ReadBgra(GpuTexture* t, void* pixels, UINT pitch) {
    if (!t->tex || t->kind == GpuKind::Depth) {
        return false;
    }
    Resolve(t);
    // One staging texture, kept while reads keep the same size (the menu
    // present and the HD movie snapshots read the 800x600 frame often).
    static ID3D11Texture2D* staging = nullptr;
    static UINT staging_w = 0, staging_h = 0;
    if (!staging || staging_w != t->width || staging_h != t->height) {
        if (staging) {
            staging->Release();
            staging = nullptr;
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = t->width;
        desc.Height = t->height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_device->CreateTexture2D(&desc, nullptr, &staging))) {
            staging = nullptr;
            return false;
        }
        staging_w = t->width;
        staging_h = t->height;
    }
    g_ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, t->tex, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE mapped;
    bool ok = SUCCEEDED(g_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped));
    if (ok) {
        for (UINT y = 0; y < t->height; ++y) {
            memcpy(static_cast<BYTE*>(pixels) + static_cast<size_t>(pitch) * y,
                   static_cast<const BYTE*>(mapped.pData) + static_cast<size_t>(mapped.RowPitch) * y,
                   t->width * 4);
        }
        g_ctx->Unmap(staging, 0);
    }
    return ok;
}

void BltQuad(GpuTexture* dst, const RECT& dst_rect, GpuTexture* src, const RECT& src_rect,
             bool linear) {
    if (!dst->rtv || !src->srv || src == dst) {
        return;
    }
    RECT dr = dst_rect;
    if (IsRectEmpty(&dr)) {
        return;
    }
    Resolve(src);
    Resolve(dst);
    Touched(dst);
    const float uv[4] = {static_cast<float>(src_rect.left) / src->width,
                         static_cast<float>(src_rect.top) / src->height,
                         static_cast<float>(src_rect.right) / src->width,
                         static_cast<float>(src_rect.bottom) / src->height};
    g_ctx->OMSetRenderTargets(1, &dst->rtv, nullptr);
    SetViewport(dst->width, dst->height);
    g_ctx->OMSetBlendState(g_blend_copy_rgb, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_depth_off, 0);
    g_ctx->PSSetShader(g_ps_blt, nullptr, 0);
    g_ctx->PSSetShaderResources(0, 1, &src->srv);
    ID3D11SamplerState* smp = linear ? g_smp_linear : g_smp_point;
    g_ctx->PSSetSamplers(0, 1, &smp);
    DrawQuad(dr, dst->width, dst->height, uv, nullptr, 0.0f);
    UnbindTextures();
    Invalidate();
}

ID3D11ShaderResourceView* ComposeCamo(ID3D11ShaderResourceView* camo,
                                      ID3D11ShaderResourceView* base, UINT size,
                                      ID3D11ShaderResourceView* game, UINT game_size,
                                      const float* offset, unsigned long long* bytes) {
    if (!g_ready || !g_ps_camo || !camo || !base || size == 0) {
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = size;
    desc.Height = size;
    desc.MipLevels = 0;  // the full chain, filled by GenerateMips
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_device->CreateTexture2D(&desc, nullptr, &tex))) {
        return nullptr;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = desc.Format;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rd.Texture2D.MipSlice = 0;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(g_device->CreateRenderTargetView(tex, &rd, &rtv)) ||
        FAILED(g_device->CreateShaderResourceView(tex, nullptr, &srv))) {
        if (rtv) {
            rtv->Release();
        }
        tex->Release();
        return nullptr;
    }
    const float opaque[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    g_ctx->ClearRenderTargetView(rtv, opaque);
    g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
    SetViewport(size, size);
    g_ctx->OMSetBlendState(g_blend_copy_rgb, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_depth_off, 0);
    g_ctx->PSSetShader(g_ps_camo, nullptr, 0);
    ID3D11ShaderResourceView* views[3] = {camo, base, game};
    g_ctx->PSSetShaderResources(0, 3, views);
    // Mip levels needed (the comparison at the game's size): the repeating
    // sampler, which has them (the plain linear one stops at level 0).
    ID3D11SamplerState* lin = g_smp_wrap ? g_smp_wrap : g_smp_linear;
    ID3D11SamplerState* smp[2] = {lin, lin};
    g_ctx->PSSetSamplers(0, 2, smp);
    const RECT all = {0, 0, static_cast<LONG>(size), static_cast<LONG>(size)};
    const float uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    // Where the game's skin differs from base + camouflage by more than
    // 0.10..0.20 (the upscale itself stays well inside that), it is kept.
    float lod = 0.0f;
    for (UINT s2 = game_size; game && s2 && s2 < size; s2 *= 2) {
        lod += 1.0f;
    }
    const float decal[4] = {lod, 0.10f, 0.20f, game && game_size ? 1.0f : 0.0f};
    // The game's per-channel offset of this skin (0..255), applied to the
    // painted picture so it is as dark or light as the game's.
    float off[3] = {0, 0, 0};
    for (int k = 0; k < 3 && offset; ++k) {
        off[k] = offset[k] / 255.0f;
    }
    DrawQuad(all, size, size, uv, decal, 0.0f, off);
    ID3D11ShaderResourceView* none3[3] = {};
    g_ctx->PSSetShaderResources(0, 3, none3);
    UnbindTextures();
    ID3D11RenderTargetView* none = nullptr;
    g_ctx->OMSetRenderTargets(1, &none, nullptr);
    Invalidate();
    g_ctx->GenerateMips(srv);
    rtv->Release();
    tex->Release();
    *bytes = static_cast<unsigned long long>(size) * size * 4 * 4 / 3;
    return srv;
}

// The composited tile (hd, size across, with mips) on the game's own colours
// (ps_tmatch): the game's tile (32-bit BGRA, game_w across) reduced to match_px (64 by default),
// the resolution of the baked level-1 page and of the far pages' colour
// (tools/hdtextures/compost_pages.py --match-page), so near and far agree.
ID3D11ShaderResourceView* MatchTerrain(ID3D11ShaderResourceView* hd, UINT size, const BYTE* game, int game_w,
                                       int match_px) {
    if (!g_ps_tmatch || !g_smp_clamp_mip || !g_smp_linear) {
        return nullptr;
    }
    // match_px: 64 (compost.txt 'match 1', the far pages' scale); 128 with
    // 'match 2' (2026-12-10, Griffon Base: the original asphalt's grime
    // blotches are finer than 4 units and were lost at 64).
    const int want = match_px > 0 ? match_px : 64;
    const int low = game_w < want ? game_w : want;
    const int k = game_w / low;
    if (k * low != game_w || size % static_cast<UINT>(low) != 0) {
        return nullptr;
    }
    float level = 0.0f;
    for (UINT s = size; s > static_cast<UINT>(low); s /= 2) {
        level += 1.0f;
    }
    if ((static_cast<UINT>(low) << static_cast<int>(level)) != size) {
        return nullptr;  // the mip chain would not line up with the reduced tile
    }
    // The game's tile box-reduced, 16 bits a channel (RGBA).
    std::vector<uint16_t> px(static_cast<size_t>(low) * low * 4);
    for (int y = 0; y < low; ++y) {
        for (int x = 0; x < low; ++x) {
            unsigned sum[3] = {0, 0, 0};
            for (int j = 0; j < k; ++j) {
                const BYTE* row = game + (static_cast<size_t>(y * k + j) * game_w + x * k) * 4;
                for (int i = 0; i < k; ++i) {
                    sum[0] += row[i * 4 + 2];
                    sum[1] += row[i * 4 + 1];
                    sum[2] += row[i * 4];
                }
            }
            uint16_t* o = &px[(static_cast<size_t>(y) * low + x) * 4];
            for (int c = 0; c < 3; ++c) {
                o[c] = static_cast<uint16_t>((sum[c] * 257u + (k * k) / 2) / (k * k));
            }
            o[3] = 0xFFFF;
        }
    }
    D3D11_TEXTURE2D_DESC ld{};
    ld.Width = ld.Height = static_cast<UINT>(low);
    ld.MipLevels = 1;
    ld.ArraySize = 1;
    ld.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
    ld.SampleDesc.Count = 1;
    ld.Usage = D3D11_USAGE_IMMUTABLE;
    ld.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{px.data(), static_cast<UINT>(low) * 8, 0};
    ID3D11Texture2D* gtex = nullptr;
    ID3D11ShaderResourceView* gsrv = nullptr;
    if (FAILED(g_device->CreateTexture2D(&ld, &init, &gtex)) ||
        FAILED(g_device->CreateShaderResourceView(gtex, nullptr, &gsrv))) {
        if (gtex) {
            gtex->Release();
        }
        return nullptr;
    }
    gtex->Release();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = size;
    desc.MipLevels = 0;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ID3D11Texture2D* tex = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = desc.Format;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(g_device->CreateTexture2D(&desc, nullptr, &tex)) ||
        FAILED(g_device->CreateRenderTargetView(tex, &rd, &rtv)) ||
        FAILED(g_device->CreateShaderResourceView(tex, nullptr, &srv))) {
        if (rtv) {
            rtv->Release();
        }
        if (tex) {
            tex->Release();
        }
        gsrv->Release();
        return nullptr;
    }
    g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
    SetViewport(size, size);
    g_ctx->OMSetBlendState(g_blend_copy_rgb, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_depth_off, 0);
    g_ctx->PSSetShader(g_ps_tmatch, nullptr, 0);
    ID3D11ShaderResourceView* views[2] = {hd, gsrv};
    g_ctx->PSSetShaderResources(0, 2, views);
    ID3D11SamplerState* smp[2] = {g_smp_clamp_mip, g_smp_linear};
    g_ctx->PSSetSamplers(0, 2, smp);
    const RECT all = {0, 0, static_cast<LONG>(size), static_cast<LONG>(size)};
    const float uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    const float c[4] = {level, static_cast<float>(low), 0.0f, 0.0f};
    DrawQuad(all, size, size, uv, c, 0.0f);
    ID3D11ShaderResourceView* none2[2] = {};
    g_ctx->PSSetShaderResources(0, 2, none2);
    UnbindTextures();
    ID3D11RenderTargetView* none = nullptr;
    g_ctx->OMSetRenderTargets(1, &none, nullptr);
    Invalidate();
    g_ctx->GenerateMips(srv);
    rtv->Release();
    tex->Release();
    gsrv->Release();
    return srv;
}

ID3D11ShaderResourceView* ComposeTerrain(const CompostDraw* draws, size_t count, float tile_x,
                                         float tile_y, float tile_units, UINT size,
                                         unsigned long long* bytes, const BYTE* game, int game_w, int match_px) {
    if (!g_ready || !g_ps_compost || !g_blend_over_rgb || !g_blend_mul_rgb || !g_blend_add_rgb || !g_smp_wrap ||
        size == 0) {
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = size;
    desc.Height = size;
    desc.MipLevels = 0;  // the full chain, filled by GenerateMips
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_device->CreateTexture2D(&desc, nullptr, &tex))) {
        return nullptr;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = desc.Format;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(g_device->CreateRenderTargetView(tex, &rd, &rtv)) ||
        FAILED(g_device->CreateShaderResourceView(tex, nullptr, &srv))) {
        if (rtv) {
            rtv->Release();
        }
        tex->Release();
        return nullptr;
    }
    const float opaque[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    g_ctx->ClearRenderTargetView(rtv, opaque);
    g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
    SetViewport(size, size);
    g_ctx->OMSetDepthStencilState(g_depth_off, 0);
    g_ctx->PSSetShader(g_ps_compost, nullptr, 0);
    ID3D11SamplerState* smp[2] = {g_smp_wrap, g_smp_linear};
    g_ctx->PSSetSamplers(0, 2, smp);
    const float scale = size / tile_units;  // output texels per map unit
    for (size_t i = 0; i < count; ++i) {
        const CompostDraw& d = draws[i];
        // The step's part of the tile, in map units and output texels.
        const float x0 = d.x0 > tile_x ? d.x0 : tile_x;
        const float y0 = d.y0 > tile_y ? d.y0 : tile_y;
        const float x1 = d.x1 < tile_x + tile_units ? d.x1 : tile_x + tile_units;
        const float y1 = d.y1 < tile_y + tile_units ? d.y1 : tile_y + tile_units;
        if (x1 <= x0 || y1 <= y0 || (!d.colour && d.kind != 6)) {
            continue;
        }
        RECT r = {static_cast<LONG>((x0 - tile_x) * scale), static_cast<LONG>((y0 - tile_y) * scale),
                  static_cast<LONG>((x1 - tile_x) * scale + 0.999f),
                  static_cast<LONG>((y1 - tile_y) * scale + 0.999f)};
        // uv = map units at the rect's texel edges (the rect is whole texels).
        const float uv[4] = {tile_x + r.left / scale, tile_y + r.top / scale, tile_x + r.right / scale,
                             tile_y + r.bottom / scale};
        float color[4] = {0, 0, 0, 0};
        // depth.x: 1 / map units for the light (its rect spans the map, so
        // 1 / d.x1; smaller maps are 2048..6144 across, issue #81).
        float depth[4] = {d.kind == 2 ? 1.0f / d.x1 : 0.0f, d.offset, static_cast<float>(d.kind),
                          static_cast<float>(d.flags)};
        float extra[4] = {d.cox, d.coy, d.cpx > 0 ? 1.0f / d.cpx : 1.0f / 256, d.cpy > 0 ? 1.0f / d.cpy : 1.0f / 256};
        ID3D11ShaderResourceView* views[2] = {d.colour ? d.colour : g_white.srv, d.mask ? d.mask : g_white.srv};
        if (d.kind == 2 || d.kind == 6) {
            memcpy(color, d.tint, sizeof(d.tint));
            g_ctx->OMSetBlendState(d.kind == 2 ? g_blend_mul_rgb : g_blend_add_rgb, nullptr, 0xFFFFFFFF);
        } else if (d.kind == 5 || d.kind == 7) {
            color[0] = d.mx0;
            color[1] = d.my0;
            color[2] = 1.0f / (d.mx1 - d.mx0);
            color[3] = 1.0f / (d.my1 - d.my0);
            g_ctx->OMSetBlendState(d.kind == 5 ? g_blend_mul_rgb : g_blend_add_rgb, nullptr, 0xFFFFFFFF);
        } else {
            color[0] = d.mx0;
            color[1] = d.my0;
            color[2] = 1.0f / (d.mx1 - d.mx0);
            color[3] = 1.0f / (d.my1 - d.my0);
            g_ctx->OMSetBlendState(d.kind == 0   ? g_blend_copy_rgb
                                   : d.kind == 8 ? g_blend_mul_rgb
                                                 : g_blend_over_rgb,
                                   nullptr, 0xFFFFFFFF);
        }
        g_ctx->PSSetShaderResources(0, 2, views);
        QuadConstants q{};
        q.pos[0] = r.left * 2.0f / size - 1.0f;
        q.pos[1] = 1.0f - r.top * 2.0f / size;
        q.pos[2] = r.right * 2.0f / size - 1.0f;
        q.pos[3] = 1.0f - r.bottom * 2.0f / size;
        memcpy(q.uv, uv, sizeof(q.uv));
        memcpy(q.color, color, sizeof(q.color));
        memcpy(q.depth, depth, sizeof(q.depth));
        memcpy(q.extra, extra, sizeof(q.extra));
        g_ctx->UpdateSubresource(g_cb_quad, 0, nullptr, &q, 0, 0);
        g_ctx->IASetInputLayout(nullptr);
        g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        g_ctx->VSSetShader(g_vs_quad, nullptr, 0);
        g_ctx->VSSetConstantBuffers(1, 1, &g_cb_quad);
        g_ctx->PSSetConstantBuffers(1, 1, &g_cb_quad);
        g_ctx->RSSetState(g_raster_quad);
        g_ctx->Draw(4, 0);
    }
    UnbindTextures();
    ID3D11RenderTargetView* none = nullptr;
    g_ctx->OMSetRenderTargets(1, &none, nullptr);
    Invalidate();
    g_ctx->GenerateMips(srv);
    rtv->Release();
    tex->Release();
    *bytes = static_cast<unsigned long long>(size) * size * 4 * 4 / 3;
    if (game && game_w > 0) {
        if (ID3D11ShaderResourceView* matched = MatchTerrain(srv, size, game, game_w, match_px)) {
            srv->Release();
            srv = matched;
        }
    }
    return srv;
}

void FillRect(GpuTexture* dst, const RECT& rect, DWORD argb) {
    if (!dst->rtv) {
        return;
    }
    RECT r = rect;
    if (!ClipRect(&r, dst->width, dst->height)) {
        return;
    }
    float color[4];
    ColorToFloat4(argb, color);
    color[3] = 1.0f;
    if (r.left == 0 && r.top == 0 && r.right == static_cast<LONG>(dst->width) &&
        r.bottom == static_cast<LONG>(dst->height)) {
        g_ctx->ClearRenderTargetView(dst->rtv, color);
        if (dst->ms_rtv) {
            // Cleared whole: both copies the same, nothing to copy over.
            g_ctx->ClearRenderTargetView(dst->ms_rtv, color);
            dst->ms_newer = false;
            dst->single_newer = false;
        }
        return;
    }
    Resolve(dst);
    Touched(dst);
    g_ctx->OMSetRenderTargets(1, &dst->rtv, nullptr);
    SetViewport(dst->width, dst->height);
    g_ctx->OMSetBlendState(g_blend_copy_rgb, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_depth_off, 0);
    g_ctx->PSSetShader(g_ps_fill, nullptr, 0);
    DrawQuad(r, dst->width, dst->height, nullptr, color, 0.0f);
    Invalidate();
}

void ClearDepth(GpuTexture* depth, const RECT* rect, float z) {
    if (!depth->dsv) {
        return;
    }
    RECT r = rect ? *rect : RECT{0, 0, static_cast<LONG>(depth->width),
                                 static_cast<LONG>(depth->height)};
    if (!ClipRect(&r, depth->width, depth->height)) {
        return;
    }
    if (r.left == 0 && r.top == 0 && r.right == static_cast<LONG>(depth->width) &&
        r.bottom == static_cast<LONG>(depth->height)) {
        g_ctx->ClearDepthStencilView(depth->dsv, D3D11_CLEAR_DEPTH, z, 0);
        if (depth->ms_dsv) {
            g_ctx->ClearDepthStencilView(depth->ms_dsv, D3D11_CLEAR_DEPTH, z, 0);
        }
        return;
    }
    // The anti-aliasing twin (issue #71) too.
    for (ID3D11DepthStencilView* view : {depth->dsv, depth->ms_dsv}) {
        if (!view) {
            continue;
        }
        g_ctx->OMSetRenderTargets(0, nullptr, view);
        SetViewport(depth->width, depth->height);
        g_ctx->OMSetBlendState(g_blend_none, nullptr, 0xFFFFFFFF);
        g_ctx->OMSetDepthStencilState(g_depth_always, 0);
        g_ctx->PSSetShader(g_ps_fill, nullptr, 0);
        DrawQuad(r, depth->width, depth->height, nullptr, nullptr, z);
    }
    Invalidate();
}

// The mouse in the pixels of the frame last presented. false: unknown, or
// the frame is not scaled into the window (nothing to do for the cursor).
bool MouseInFrame(float* mx, float* my) {
    if (!g_present_hwnd || g_present_w <= 0 || g_present_h <= 0) {
        return false;
    }
    const int vw = g_present_view.right - g_present_view.left;
    const int vh = g_present_view.bottom - g_present_view.top;
    POINT p{};
    if (vw <= 0 || vh <= 0 || vh <= g_present_h || !GetCursorPos(&p) || !ScreenToClient(g_present_hwnd, &p)) {
        return false;
    }
    *mx = static_cast<float>(p.x - g_present_view.left) * g_present_w / vw;
    *my = static_cast<float>(p.y - g_present_view.top) * g_present_h / vh;
    return true;
}

// A 'Mech shadow draw (issue #69): the game's 64x64 silhouette texture
// (clamped, no copy from the pack) on ground triangles in the shadows'
// vertex colour (white, alpha 0x66; measured 2026-12-04 with the trace).
bool IsMechShadow(const DrawState* s, const Vertex& v) {
    const GpuTexture* t = s->texture[0];
    return t && !t->hd && t->width == 64 && t->height == 64 && v.diffuse == 0x66FFFFFF &&
           s->tss[0][D3DTSS_ADDRESSU] == D3DTADDRESS_CLAMP && s->tss[0][D3DTSS_ADDRESSV] == D3DTADDRESS_CLAMP;
}

// The silhouette again at 256x256 with smooth edges (ps_shadow), once per
// frame per shadow texture (the game redraws them as the 'Mechs move).
ID3D11ShaderResourceView* SmoothShadow(GpuTexture* src) {
    struct Copy {
        const GpuTexture* src;
        ID3D11Texture2D* tex;
        ID3D11RenderTargetView* rtv;
        ID3D11ShaderResourceView* srv;
        unsigned frame;
    };
    static std::vector<Copy> copies;
    constexpr UINT kSize = 256;
    if (!g_ps_shadow || !src->srv) {
        return nullptr;
    }
    Copy* c = nullptr;
    for (Copy& e : copies) {
        if (e.src == src) {
            c = &e;
        }
    }
    if (!c) {
        if (copies.size() >= 64) {
            // Shadows of 'Mechs that are gone: reuse the oldest.
            c = &copies[0];
            for (Copy& e : copies) {
                if (e.frame < c->frame) {
                    c = &e;
                }
            }
        } else {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = desc.Height = kSize;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            Copy n{};
            if (FAILED(g_device->CreateTexture2D(&desc, nullptr, &n.tex)) ||
                FAILED(g_device->CreateRenderTargetView(n.tex, nullptr, &n.rtv)) ||
                FAILED(g_device->CreateShaderResourceView(n.tex, nullptr, &n.srv))) {
                if (n.rtv) {
                    n.rtv->Release();
                }
                if (n.tex) {
                    n.tex->Release();
                }
                return nullptr;
            }
            copies.push_back(n);
            c = &copies.back();
        }
        c->src = src;
        c->frame = g_frame - 1;
    }
    if (c->frame != g_frame) {
        c->frame = g_frame;
        g_ctx->OMSetRenderTargets(1, &c->rtv, nullptr);
        SetViewport(kSize, kSize);
        g_ctx->OMSetBlendState(g_blend_copy_all, nullptr, 0xFFFFFFFF);
        g_ctx->OMSetDepthStencilState(g_depth_off, 0);
        g_ctx->PSSetShader(g_ps_shadow, nullptr, 0);
        g_ctx->PSSetShaderResources(0, 1, &src->srv);
        g_ctx->PSSetSamplers(0, 1, &g_smp_linear);
        const RECT all = {0, 0, static_cast<LONG>(kSize), static_cast<LONG>(kSize)};
        const float uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        const float size[4] = {static_cast<float>(src->width), static_cast<float>(src->height), 0.0f, 0.0f};
        DrawQuad(all, kSize, kSize, uv, size, 0.0f);
        UnbindTextures();
        ID3D11RenderTargetView* none = nullptr;
        g_ctx->OMSetRenderTargets(1, &none, nullptr);
        Invalidate();
    }
    return c->srv;
}

HRESULT Draw(DrawState* s, D3DPRIMITIVETYPE type, DWORD fvf, const void* vertices,
             DWORD vertex_count, const WORD* indices, DWORD index_count) {
    if (!g_ready || !vertices || vertex_count == 0) {
        return D3D_OK;
    }
    const void* data = GameVertices(fvf, vertices, vertex_count);
    if (!data) {
        LogOnce("draw with an unsupported vertex format", fvf);
        return D3D_OK;
    }
    D3D11_PRIMITIVE_TOPOLOGY topology;
    switch (type) {
        case D3DPT_POINTLIST: topology = D3D11_PRIMITIVE_TOPOLOGY_POINTLIST; break;
        case D3DPT_LINELIST: topology = D3D11_PRIMITIVE_TOPOLOGY_LINELIST; break;
        case D3DPT_LINESTRIP: topology = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP; break;
        case D3DPT_TRIANGLELIST: topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST; break;
        case D3DPT_TRIANGLESTRIP: topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
        case D3DPT_TRIANGLEFAN: {
            // No fans in Direct3D 11: make a triangle list.
            const DWORD n = indices ? index_count : vertex_count;
            if (n < 3) {
                return D3D_OK;
            }
            g_fan.resize((n - 2) * 3);
            for (DWORD i = 0; i + 2 < n; ++i) {
                g_fan[i * 3 + 0] = indices ? indices[0] : 0;
                g_fan[i * 3 + 1] = indices ? indices[i + 1] : static_cast<WORD>(i + 1);
                g_fan[i * 3 + 2] = indices ? indices[i + 2] : static_cast<WORD>(i + 2);
            }
            indices = g_fan.data();
            index_count = static_cast<DWORD>(g_fan.size());
            topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            break;
        }
        default:
            LogOnce("unsupported primitive type", type);
            return D3D_OK;
    }
    // A flat screen-space draw (every vertex at one depth and 1 / w): the
    // game's 2D overlays, such as the full-screen fade at a mission's start,
    // the letterbox bars and the pause menu's veil. Never the lit meshes'
    // vertices, but GameOS reuses its vertex batches, so their specular can
    // still look like one of our normals: with a translucent alpha in the
    // mark's range, "unmarking" made that triangle opaque (half the fade
    // quad black, cut along the screen's diagonal; 3.0.1, Eaton).
    // 3.0.2 asked for exactly one depth and 1 / w, and the fade still went
    // half black (owner, 3.0.2, Eaton; fixed with this, owner-tested
    // 2026-12-11): the test now allows rounding, and a
    // blended draw of a few vertices that covers the viewport (a full-screen
    // veil, whatever its depths) counts too.
    bool flat_2d = vertex_count >= 3;
    bool covers_screen = false;
    {
        const Vertex* fv = static_cast<const Vertex*>(data);
        const float z_tol = 1e-5f + 1e-4f * std::fabs(fv[0].z);
        const float w_tol = 1e-7f + 1e-4f * std::fabs(fv[0].rhw);
        for (DWORD i = 1; flat_2d && i < vertex_count; ++i) {
            flat_2d = std::fabs(fv[i].z - fv[0].z) <= z_tol && std::fabs(fv[i].rhw - fv[0].rhw) <= w_tol;
        }
        if (vertex_count >= 3 && vertex_count <= 12 && s->rs[D3DRENDERSTATE_ALPHABLENDENABLE] &&
            s->viewport.dwWidth > 0 && s->viewport.dwHeight > 0) {
            float x0 = fv[0].x, x1 = fv[0].x, y0 = fv[0].y, y1 = fv[0].y;
            for (DWORD i = 1; i < vertex_count; ++i) {
                x0 = (std::min)(x0, fv[i].x);
                x1 = (std::max)(x1, fv[i].x);
                y0 = (std::min)(y0, fv[i].y);
                y1 = (std::max)(y1, fv[i].y);
            }
            covers_screen = x1 - x0 >= 0.9f * s->viewport.dwWidth && y1 - y0 >= 0.9f * s->viewport.dwHeight;
        }
        if (covers_screen && mw4fx::LightLog() && mw4ddraw::ShellMode() == 0) {
            // [debug] light_log: what the game's full-screen veils look like
            // (first few only). Eaton's opening fade: 4 vertices, 6 indices,
            // z 0.9, rhw 1, black with alpha FF falling, Z on, and stale
            // specular such as 006FA007 that reads as a normal.
            static int logged = 0;
            if (logged < 8) {
                ++logged;
                Log("overlay: full-screen blended draw, type %d, %lu vertices, %lu indices, z %d, flat %d, "
                    "marked %d\n",
                    static_cast<int>(type), vertex_count, index_count,
                    static_cast<int>(s->rs[D3DRENDERSTATE_ZENABLE]), flat_2d ? 1 : 0,
                    mw4fx::AnyMarked(static_cast<const BYTE*>(data), sizeof(Vertex), offsetof(Vertex, diffuse),
                                     offsetof(Vertex, specular), vertex_count)
                        ? 1
                        : 0);
                for (DWORD i = 0; i < vertex_count && i < 6; ++i) {
                    Log("overlay:   %.2f %.2f z %.7g rhw %.7g diffuse %08lX specular %08lX\n", fv[i].x, fv[i].y,
                        fv[i].z, fv[i].rhw, fv[i].diffuse, fv[i].specular);
                }
            }
        }
    }
    flat_2d = flat_2d || covers_screen;
    // Per-pixel lighting (issue #71): a mission draw of opaque models
    // (cut-outs such as foliage cards keep the game's light) whose vertices
    // carry normals (effects.cpp put them in the specular colour); checked
    // on a copy, as the vertices are the game's.
    g_draw_lit = false;
    if (!flat_2d && mw4fx::Lighting() && s->depth && s->rs[D3DRENDERSTATE_ZENABLE] &&
        !s->rs[D3DRENDERSTATE_ALPHATESTENABLE] && !s->rs[D3DRENDERSTATE_ALPHABLENDENABLE] &&
        topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST && mw4ddraw::ShellMode() == 0) {
        if (data != g_convert.data()) {
            g_convert.resize(vertex_count);
            memcpy(g_convert.data(), data, vertex_count * sizeof(Vertex));
            data = g_convert.data();
        }
        g_draw_lit = mw4fx::CheckNormals(reinterpret_cast<BYTE*>(g_convert.data()), sizeof(Vertex),
                                         offsetof(Vertex, diffuse), offsetof(Vertex, specular),
                                         vertex_count) > 0;
    }
    if (!g_draw_lit && !flat_2d && mw4fx::Lighting() && s->depth &&
        mw4fx::AnyMarked(static_cast<const BYTE*>(data), sizeof(Vertex), offsetof(Vertex, diffuse),
                         offsetof(Vertex, specular), vertex_count)) {
        // A draw keeping the game's light holds vertices given a normal
        // (their alpha carries the terrain shadow): the game's alpha back.
        if (data != g_convert.data()) {
            g_convert.resize(vertex_count);
            memcpy(g_convert.data(), data, vertex_count * sizeof(Vertex));
            data = g_convert.data();
        }
        mw4fx::UnmarkVertices(reinterpret_cast<BYTE*>(g_convert.data()), sizeof(Vertex), offsetof(Vertex, diffuse),
                              offsetof(Vertex, specular), vertex_count);
    }
    const Vertex* tv = static_cast<const Vertex*>(data);
    if (mw4hdtex::LightFit() && topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST && s->depth &&
        s->rs[D3DRENDERSTATE_ZENABLE] && mw4ddraw::ShellMode() == 0) {
        LightFitDraw(s, tv, vertex_count, indices, index_count);
    }
    if (mw4fx::LightLog() && s->depth && s->rs[D3DRENDERSTATE_ZENABLE]) {
        mw4fx::NoteVertices(&tv->specular, sizeof(Vertex), vertex_count);
    }
    if (mw4hdtex::Tracing() && s->texture[0] && s->texture[0]->width >= 64) {
        // [debug] tex_dump: the first draw of each texture with alpha test or
        // blending on (cut-out sprites: how the game draws them).
        static std::vector<const void*> seen;
        const GpuTexture* t0 = s->texture[0];
        const bool test = s->rs[D3DRENDERSTATE_ALPHATESTENABLE] != 0;
        const bool blend = s->rs[D3DRENDERSTATE_ALPHABLENDENABLE] != 0;
        static std::vector<const void*> plain;
        if (test && !t0->hd && t0->width == t0->height && plain.size() < 60 &&
            std::find(plain.begin(), plain.end(), t0) == plain.end()) {
            // An alpha-tested texture without an upscaled copy: its picture.
            plain.push_back(t0);
            Log("trace: alpha-tested without a copy %ux%u (%p), blend %d, %lu vertices\n", t0->width, t0->height,
                static_cast<const void*>(t0), blend ? 1 : 0, vertex_count);
            mw4hdtex::Snapshot(const_cast<GpuTexture*>(t0), 0x7000 + static_cast<unsigned>(plain.size()));
        }
        if ((test || blend) && t0->hd_alpha && seen.size() < 200 &&
            std::find(seen.begin(), seen.end(), t0) == seen.end()) {
            seen.push_back(t0);
            Log("trace: alpha draw %ux%u hd %d cutout %d key %016llx: test %d func %lu ref %lu, blend %d %lu/%lu, "
                "filter mag %lu min %lu mip %lu, lod bias %.2f max level %lu, %lu vertices\n",
                t0->width, t0->height, t0->hd ? 1 : 0, t0->hd_cutout ? 1 : 0, t0->hd_key, test ? 1 : 0,
                s->rs[D3DRENDERSTATE_ALPHAFUNC], s->rs[D3DRENDERSTATE_ALPHAREF], blend ? 1 : 0,
                s->rs[D3DRENDERSTATE_SRCBLEND], s->rs[D3DRENDERSTATE_DESTBLEND], s->tss[0][D3DTSS_MAGFILTER],
                s->tss[0][D3DTSS_MINFILTER], s->tss[0][D3DTSS_MIPFILTER],
                AsFloat(s->tss[0][D3DTSS_MIPMAPLODBIAS]), s->tss[0][D3DTSS_MAXMIPLEVEL], vertex_count);
        }
    }
    g_shadow_srv = nullptr;
    if (IsMechShadow(s, tv[0]) && mw4hdtex::Enhanced()) {
        g_shadow_srv = SmoothShadow(s->texture[0]);
    }
    g_flat_icon = false;
    if (s->texture[0] && vertex_count <= 6 && tv[0].z <= 1e-3f) {
        // The 2D interface: a quad at the front of the screen (depth 0 on
        // every vertex), as the menus and the cursor draw (the mission
        // menu's cursor is cut from a 256 x 256 sheet). The pack leaves the
        // interface out; a colour-signature match there is a mistake.
        g_flat_icon = true;
        for (DWORD i = 1; i < vertex_count; ++i) {
            if (tv[i].z != tv[0].z || tv[i].rhw != tv[0].rhw) {
                g_flat_icon = false;
                break;
            }
        }
    }
    // The menus' cursor at the mission menu's size: the interface quad of
    // cursor size whose top-left corner is at the mouse (or that cuts the
    // same part of the same sheet as the last one found, when the mouse
    // moved since the game read it) is not drawn into the 800x600 frame;
    // Present draws it into the window at its own size, its corner (the
    // arrow's tip) where the scaled frame puts it, so clicks land where
    // they did.
    if (g_flat_icon && (vertex_count == 4 || vertex_count == 6) && mw4ddraw::ShellMode() != 0 &&
        s->target && s->target->width == 800 && s->target->height == 600) {
        float x0 = tv[0].x, x1 = tv[0].x, y0 = tv[0].y, y1 = tv[0].y;
        float u0 = tv[0].u, u1 = tv[0].u, v0 = tv[0].v, v1 = tv[0].v;
        for (DWORD i = 1; i < vertex_count; ++i) {
            x0 = (std::min)(x0, tv[i].x);
            x1 = (std::max)(x1, tv[i].x);
            y0 = (std::min)(y0, tv[i].y);
            y1 = (std::max)(y1, tv[i].y);
            u0 = (std::min)(u0, tv[i].u);
            u1 = (std::max)(u1, tv[i].u);
            v0 = (std::min)(v0, tv[i].v);
            v1 = (std::max)(v1, tv[i].v);
        }
        float mx = 0, my = 0;
        if (x1 - x0 >= 8 && x1 - x0 <= 48 && y1 - y0 >= 8 && y1 - y0 <= 48 && MouseInFrame(&mx, &my)) {
            // A picture counts as the cursor once it has followed the mouse
            // to three places (an icon under the mouse never moves with
            // it); from then on the same cut and size near the mouse is the
            // cursor (the game read the mouse a little earlier).
            struct Cut {
                float uv[4], w, h;
                bool Same(const float* o, float ow, float oh) const {
                    return std::fabs(uv[0] - o[0]) < 1e-4f && std::fabs(uv[1] - o[1]) < 1e-4f &&
                           std::fabs(uv[2] - o[2]) < 1e-4f && std::fabs(uv[3] - o[3]) < 1e-4f &&
                           std::fabs(w - ow) < 0.5f && std::fabs(h - oh) < 0.5f;
                }
            };
            static Cut confirmed{}, candidate{};
            static bool have_confirmed = false;
            static float cand_x = -1, cand_y = -1;
            static int cand_moves = 0;
            const float uv[4] = {u0, v0, u1, v1};
            const float w = x1 - x0, h = y1 - y0;
            const bool at_mouse = std::fabs(x0 - mx) <= 3.0f && std::fabs(y0 - my) <= 3.0f;
            const bool near_mouse = std::fabs(x0 - mx) <= 64.0f && std::fabs(y0 - my) <= 64.0f;
            bool is_cursor = have_confirmed && near_mouse && confirmed.Same(uv, w, h);
            if (!is_cursor && at_mouse) {
                if (candidate.Same(uv, w, h)) {
                    if (x0 != cand_x || y0 != cand_y) {
                        ++cand_moves;
                    }
                } else {
                    candidate = Cut{{u0, v0, u1, v1}, w, h};
                    cand_moves = 0;
                }
                cand_x = x0;
                cand_y = y0;
                if (cand_moves >= 3) {
                    confirmed = candidate;
                    have_confirmed = true;
                    is_cursor = true;
                }
            }
            if (is_cursor) {
                g_menu_cursor.valid = s->texture[0]->srv != nullptr;
                g_menu_cursor.srv = s->texture[0]->srv;  // the game's own picture
                // Direct3D 7 pixel centres are at integers: the quad's edges
                // are half a pixel out.
                g_menu_cursor.x = x0 + 0.5f;
                g_menu_cursor.y = y0 + 0.5f;
                g_menu_cursor.w = x1 - x0;
                g_menu_cursor.h = y1 - y0;
                g_menu_cursor.uv[0] = u0;
                g_menu_cursor.uv[1] = v0;
                g_menu_cursor.uv[2] = u1;
                g_menu_cursor.uv[3] = v1;
                g_flat_icon = false;
                return D3D_OK;
            }
        }
    }
    bool into_twin = false;
    const bool applied = ApplyState(s, &into_twin);
    g_shadow_srv = nullptr;
    g_flat_icon = false;
    if (!applied) {
        return D3D_OK;
    }
    if (into_twin) {
        s->target->ms_newer = true;
    } else {
        Touched(s->target);
    }
    if (s->texture[0] && mw4hdtex::Tracing() &&
        (mw4hdtex::Traced(s->texture[0]) || tv[0].diffuse == 0x66FFFFFF)) {
        // [debug] tex_dump: what the 'Mech shadow draws look like (the mask
        // and every draw with the shadows' vertex colour): two draws per
        // texture, 40 textures.
        static std::vector<std::pair<const void*, int>> seen;
        int* count = nullptr;
        for (auto& e : seen) {
            if (e.first == s->texture[0]) {
                count = &e.second;
            }
        }
        if (!count && seen.size() < 40) {
            seen.push_back({s->texture[0], 0});
            count = &seen.back().second;
        }
        if (count && *count < 2) {
            ++*count;
            if (!s->texture[0]->hd) {
                static unsigned snaps = 0;
                mw4hdtex::Snapshot(s->texture[0], ++snaps);
            }
            const Vertex* v = tv;
            Log("trace: shadow draw type %d, %lu vertices, %lu indices, texture %p %ux%u (hd %d, mask %d), "
                "src %lu dst %lu, addr %lu/%lu, filter %lu/%lu\n",
                static_cast<int>(type), vertex_count, index_count, static_cast<const void*>(s->texture[0]),
                s->texture[0]->width, s->texture[0]->height, s->texture[0]->hd ? 1 : 0,
                mw4hdtex::Traced(s->texture[0]) ? 1 : 0,
                s->rs[D3DRENDERSTATE_SRCBLEND], s->rs[D3DRENDERSTATE_DESTBLEND],
                s->tss[0][D3DTSS_ADDRESSU], s->tss[0][D3DTSS_ADDRESSV], s->tss[0][D3DTSS_MAGFILTER],
                s->tss[0][D3DTSS_MINFILTER]);
            for (DWORD i = 0; i < vertex_count && i < 8; ++i) {
                Log("trace:   %.1f %.1f %.4f rhw %.4f diffuse %08lx uv %.3f %.3f\n", v[i].x, v[i].y, v[i].z,
                    v[i].rhw, v[i].diffuse, v[i].u, v[i].v);
            }
        }
    }
    const UINT voffset = RingWrite(D3D11_BIND_VERTEX_BUFFER, &g_vb, &g_vb_size, &g_vb_pos, data,
                                   vertex_count * sizeof(Vertex));
    if (voffset == ~0u) {
        return D3D_OK;
    }
    if (g_bound.topology != topology) {
        g_ctx->IASetPrimitiveTopology(topology);
        g_bound.topology = topology;
    }
    // The ring may have been re-created at a larger size.
    static ID3D11Buffer* bound_vb = nullptr;
    static ID3D11Buffer* bound_ib = nullptr;
    if (bound_vb != g_vb) {
        UINT stride = sizeof(Vertex);
        UINT zero = 0;
        g_ctx->IASetVertexBuffers(0, 1, &g_vb, &stride, &zero);
        bound_vb = g_vb;
    }
    const UINT base = voffset / sizeof(Vertex);
    if (indices) {
        if (index_count == 0) {
            return D3D_OK;
        }
        const UINT ioffset = RingWrite(D3D11_BIND_INDEX_BUFFER, &g_ib, &g_ib_size, &g_ib_pos,
                                       indices, index_count * sizeof(WORD));
        if (ioffset == ~0u) {
            return D3D_OK;
        }
        if (bound_ib != g_ib) {
            g_ctx->IASetIndexBuffer(g_ib, DXGI_FORMAT_R16_UINT, 0);
            bound_ib = g_ib;
        }
        g_ctx->DrawIndexed(index_count, ioffset / sizeof(WORD), static_cast<INT>(base));
    } else {
        g_ctx->Draw(vertex_count, base);
    }
    return D3D_OK;
}

HRESULT Clear(DrawState* s, DWORD count, const D3DRECT* rects, DWORD flags, DWORD color,
              float z, DWORD) {
    if (!g_ready || !s->target) {
        return D3D_OK;
    }
    RECT vp = {static_cast<LONG>(s->viewport.dwX), static_cast<LONG>(s->viewport.dwY),
               static_cast<LONG>(s->viewport.dwX + s->viewport.dwWidth),
               static_cast<LONG>(s->viewport.dwY + s->viewport.dwHeight)};
    if (s->viewport.dwWidth == 0 || s->viewport.dwHeight == 0) {
        vp = {0, 0, static_cast<LONG>(s->target->width), static_cast<LONG>(s->target->height)};
    }
    const DWORD n = (count && rects) ? count : 1;
    for (DWORD i = 0; i < n; ++i) {
        RECT r = vp;
        if (count && rects) {
            RECT want = {rects[i].x1, rects[i].y1, rects[i].x2, rects[i].y2};
            if (!IntersectRect(&r, &want, &vp)) {
                continue;
            }
        }
        if (flags & D3DCLEAR_TARGET) {
            FillRect(s->target, r, color);
        }
        if ((flags & D3DCLEAR_ZBUFFER) && s->depth) {
            ClearDepth(s->depth, &r, z);
        }
    }
    return D3D_OK;
}

namespace {

// The 800x600 shell scaled into the window the way the Direct3D 7 path does
// it (ddraw_proxy.cpp PresentLanczos): the frame is read back, an HD movie
// covering the whole picture replaces the scale, the rest is scaled with
// Lanczos-3 (menu_scaler.cpp), and movies drawn in boxes get their HD
// copies painted over the scaled picture (hdmovie.cpp, issue #52). The
// result is uploaded and drawn 1:1 into |view|.
std::vector<BYTE> g_menu_full;
std::vector<BYTE> g_menu_src;
std::vector<BYTE> g_menu_view;
GpuTexture g_menu_tex;

bool PresentMenu(GpuTexture* src, const RECT& content, const RECT& view) {
    const int sw = content.right - content.left;
    const int sh = content.bottom - content.top;
    const int vw = view.right - view.left;
    const int vh = view.bottom - view.top;
    if (sw <= 0 || sh <= 0 || vw <= 0 || vh <= 0 || content.right > static_cast<LONG>(src->width) ||
        content.bottom > static_cast<LONG>(src->height)) {
        return false;
    }
    g_menu_full.resize(static_cast<size_t>(src->width) * src->height * 4);
    if (!ReadBgra(src, g_menu_full.data(), src->width * 4)) {
        return false;
    }
    g_menu_src.resize(static_cast<size_t>(sw) * sh * 4);
    for (int y = 0; y < sh; ++y) {
        memcpy(&g_menu_src[static_cast<size_t>(y) * sw * 4],
               &g_menu_full[(static_cast<size_t>(content.top + y) * src->width + content.left) * 4],
               static_cast<size_t>(sw) * 4);
    }
    g_menu_view.resize(static_cast<size_t>(vw) * vh * 4);
    const bool hd_frame =
        mw4movie::Present(g_menu_view.data(), vw, vh, content, g_menu_src.data(), sw * 4, true);
    if (!hd_frame && !mw4scale::ScaleLanczos(g_menu_src.data(), sw * 4, sw, sh,
                                             g_menu_view.data(), vw * 4, vw, vh)) {
        return false;
    }
    mw4movie::Present(g_menu_view.data(), vw, vh, content, g_menu_src.data(), sw * 4, false);
    if (g_menu_tex.width != static_cast<UINT>(vw) || g_menu_tex.height != static_cast<UINT>(vh)) {
        ReleaseGpuTexture(&g_menu_tex);
        if (!CreateGpuTexture(GpuKind::Upload, vw, vh, 1, &g_menu_tex)) {
            return false;
        }
        Log("d3d11: menu present Lanczos %dx%d -> %dx%d\n", sw, sh, vw, vh);
    }
    UploadBgra(&g_menu_tex, 0, nullptr, g_menu_view.data(), vw * 4);
    const float uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    g_ctx->OMSetRenderTargets(1, &g_swap.rtv, nullptr);
    SetViewport(g_swap.width, g_swap.height);
    g_ctx->OMSetBlendState(g_blend_copy_all, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_depth_off, 0);
    g_ctx->PSSetShader(g_ps_blt, nullptr, 0);
    g_ctx->PSSetShaderResources(0, 1, &g_menu_tex.srv);
    g_ctx->PSSetSamplers(0, 1, &g_smp_point);
    DrawQuad(view, g_swap.width, g_swap.height, uv, nullptr, 0.0f);
    UnbindTextures();
    Invalidate();
    return true;
}

// Solid-colour triangles through the normal draw path (no texture, no
// blending, no depth), clipped to |clip|.
void DrawSolid(GpuTexture* dst, const RECT& clip, const Vertex* vertices, UINT count) {
    static DrawState state;
    static bool ready = false;
    if (!ready) {
        InitDrawState(&state, false);
        state.tss[0][D3DTSS_COLOROP] = D3DTOP_SELECTARG2;
        state.tss[0][D3DTSS_COLORARG2] = D3DTA_DIFFUSE;
        state.tss[0][D3DTSS_ALPHAOP] = D3DTOP_SELECTARG2;
        state.tss[0][D3DTSS_ALPHAARG2] = D3DTA_DIFFUSE;
        state.rs[D3DRENDERSTATE_CULLMODE] = D3DCULL_NONE;
        state.rs[D3DRENDERSTATE_ZENABLE] = FALSE;
        ready = true;
    }
    RECT r = clip;
    if (!ClipRect(&r, dst->width, dst->height)) {
        return;
    }
    state.target = dst;
    state.depth = nullptr;
    state.viewport = {static_cast<DWORD>(r.left), static_cast<DWORD>(r.top),
                      static_cast<DWORD>(r.right - r.left), static_cast<DWORD>(r.bottom - r.top),
                      0.0f, 1.0f};
    Draw(&state, D3DPT_TRIANGLELIST, kGameFvf, vertices, count, nullptr, 0);
}

void PushQuad(std::vector<Vertex>* out, const float (&x)[4], const float (&y)[4], DWORD argb) {
    const int order[6] = {0, 1, 2, 2, 1, 3};
    for (int i : order) {
        out->push_back({x[i], y[i], 0.0f, 1.0f, argb, 0xFF000000, 0.0f, 0.0f});
    }
}

}  // namespace

void FillRects(GpuTexture* dst, const RECT& clip, const RECT* rects, int count, int grow,
               DWORD rgb) {
    if (!g_ready || !dst || !dst->rtv || count <= 0) {
        return;
    }
    std::vector<Vertex> v;
    v.reserve(static_cast<size_t>(count) * 6);
    for (int i = 0; i < count; ++i) {
        // Pixels left..right-1 have their centres at integer coordinates in
        // Direct3D 7 terms, so the quad's edges are half a pixel outside.
        const float l = rects[i].left - grow - 0.5f, t = rects[i].top - grow - 0.5f;
        const float r = rects[i].right + grow - 0.5f, b = rects[i].bottom + grow - 0.5f;
        PushQuad(&v, {l, r, l, r}, {t, t, b, b}, 0xFF000000 | rgb);
    }
    DrawSolid(dst, clip, v.data(), static_cast<UINT>(v.size()));
}

void DrawLine(GpuTexture* dst, const RECT& clip, float x0, float y0, float x1, float y1,
              float width, DWORD rgb) {
    if (!g_ready || !dst || !dst->rtv) {
        return;
    }
    float dx = x1 - x0, dy = y1 - y0;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.5f) {
        return;
    }
    dx /= len;
    dy /= len;
    // A rectangle along the line, half the width to each side and past each
    // end (GDI's wide pens end round; square ends at these widths).
    const float h = width * 0.5f;
    const float ax = x0 - dx * h, ay = y0 - dy * h;
    const float bx = x1 + dx * h, by = y1 + dy * h;
    const float nx = -dy * h, ny = dx * h;
    std::vector<Vertex> v;
    PushQuad(&v, {ax + nx, bx + nx, ax - nx, bx - nx}, {ay + ny, by + ny, ay - ny, by - ny},
             0xFF000000 | rgb);
    DrawSolid(dst, clip, v.data(), static_cast<UINT>(v.size()));
}

HRESULT Present(HWND hwnd, GpuTexture* src, const RECT& src_rect) {
    ++g_frame;
    if (!g_ready || !hwnd || !src || !src->srv) {
        return DD_OK;
    }
    Resolve(src);
    if (mw4hdtex::LightFit() && mw4ddraw::ShellMode() == 0) {
        LightFitFrame();
    }
    RECT client{};
    GetClientRect(hwnd, &client);
    if (client.right <= 0 || client.bottom <= 0 || IsIconic(hwnd)) {
        return DD_OK;
    }
    if (!EnsureSwap(hwnd, client.right, client.bottom)) {
        return DD_OK;
    }
    const int content_w = src_rect.right - src_rect.left;
    const int content_h = src_rect.bottom - src_rect.top;
    if (content_w <= 0 || content_h <= 0) {
        return DD_OK;
    }
    const bool same = content_w == client.right && content_h == client.bottom;
    const RECT view = same ? client : mw4ddraw::FitAspect(client.right, client.bottom, content_w,
                                                          content_h);
    g_present_hwnd = hwnd;
    g_present_view = view;
    g_present_w = content_w;
    g_present_h = content_h;
    const float black[4] = {0, 0, 0, 1};
    g_ctx->ClearRenderTargetView(g_swap.rtv, black);
    // Menus (anything but a mission) scaled like the Direct3D 7 path: Lanczos
    // and the HD movies. Missions are scaled on the GPU.
    const bool menu = !same && mw4ddraw::MenuLanczos() && mw4ddraw::ShellMode() != 0 &&
                      PresentMenu(src, src_rect, view);
    if (!menu) {
    const float uv[4] = {static_cast<float>(src_rect.left) / src->width,
                         static_cast<float>(src_rect.top) / src->height,
                         static_cast<float>(src_rect.right) / src->width,
                         static_cast<float>(src_rect.bottom) / src->height};
    g_ctx->OMSetRenderTargets(1, &g_swap.rtv, nullptr);
    SetViewport(g_swap.width, g_swap.height);
    g_ctx->OMSetBlendState(g_blend_copy_all, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_depth_off, 0);
    g_ctx->PSSetShader(g_ps_blt, nullptr, 0);
    g_ctx->PSSetShaderResources(0, 1, &src->srv);
    ID3D11SamplerState* smp = same ? g_smp_point : g_smp_linear;
    g_ctx->PSSetSamplers(0, 1, &smp);
    DrawQuad(view, g_swap.width, g_swap.height, uv, nullptr, 0.0f);
    UnbindTextures();
    Invalidate();
    }
    if (g_menu_cursor.valid && !same && g_menu_cursor.srv) {
        // The menus' cursor (taken out of the frame in Draw) at its own size,
        // its corner where the scaled frame puts it.
        const float sx = static_cast<float>(view.right - view.left) / content_w;
        const float sy = static_cast<float>(view.bottom - view.top) / content_h;
        const LONG cx = view.left + static_cast<LONG>((g_menu_cursor.x - src_rect.left) * sx + 0.5f);
        const LONG cy = view.top + static_cast<LONG>((g_menu_cursor.y - src_rect.top) * sy + 0.5f);
        const RECT r = {cx, cy, cx + static_cast<LONG>(g_menu_cursor.w + 0.5f),
                        cy + static_cast<LONG>(g_menu_cursor.h + 0.5f)};
        g_ctx->OMSetRenderTargets(1, &g_swap.rtv, nullptr);
        SetViewport(g_swap.width, g_swap.height);
        g_ctx->OMSetBlendState(g_blend_over_rgb ? g_blend_over_rgb : g_blend_copy_rgb, nullptr, 0xFFFFFFFF);
        g_ctx->OMSetDepthStencilState(g_depth_off, 0);
        g_ctx->PSSetShader(g_ps_blt, nullptr, 0);
        g_ctx->PSSetShaderResources(0, 1, &g_menu_cursor.srv);
        g_ctx->PSSetSamplers(0, 1, &g_smp_point);
        DrawQuad(r, g_swap.width, g_swap.height, g_menu_cursor.uv, nullptr, 0.0f);
        UnbindTextures();
        Invalidate();
    }
    g_menu_cursor.valid = false;
    if (!same) {
        mw4ddraw::PublishFrontendView(view, content_w, content_h);
    }
    if (mw4ddraw::CaptureEnabled()) {
        static wchar_t pending[MAX_PATH] = {};
        if (pending[0] || mw4ddraw::TakeShotRequest(pending, MAX_PATH)) {
            // "<name>.raw.bmp": the render target 1:1, as the Direct3D 7 path.
            const size_t len = wcslen(pending);
            const bool raw = len > 8 && _wcsicmp(pending + len - 8, L".raw.bmp") == 0;
            WriteShot(pending, raw ? src->tex : nullptr, raw ? src_rect : RECT{});
            pending[0] = L'\0';
        }
    }
    HRESULT hr = g_swap.chain->Present(0, 0);
    if (FAILED(hr)) {
        static HRESULT logged = S_OK;
        if (hr != logged) {
            logged = hr;
            Log("d3d11: Present failed (%08lX)\n", hr);
        }
    }
    return DD_OK;
}

// ---------------------------------------------------------------------------
// Pixel formats
// ---------------------------------------------------------------------------

int BitsPerPixel(const DDPIXELFORMAT& f) {
    if (f.dwFlags & DDPF_ZBUFFER) {
        return static_cast<int>(f.dwZBufferBitDepth);
    }
    if (f.dwFlags & DDPF_PALETTEINDEXED8) {
        return 8;
    }
    if (f.dwFlags & (DDPF_RGB | DDPF_ALPHA | DDPF_LUMINANCE)) {
        return static_cast<int>(f.dwRGBBitCount);
    }
    return 32;
}

namespace {

struct Channel {
    DWORD mask;
    int shift;
    int bits;
};

Channel MakeChannel(DWORD mask) {
    Channel c{mask, 0, 0};
    if (!mask) {
        return c;
    }
    while (!((mask >> c.shift) & 1)) {
        ++c.shift;
    }
    while ((mask >> (c.shift + c.bits)) & 1) {
        ++c.bits;
    }
    return c;
}

// n-bit value to 8 bits as a UNORM conversion: round(v * 255 / (2^n - 1)).
// Measured against the Direct3D 7 path (menu frames, 2026-12-03): bit
// replication was off by one in about a third of the dark texels.
inline BYTE Expand(DWORD v, int bits) {
    if (bits >= 8) {
        return static_cast<BYTE>(v >> (bits - 8));
    }
    if (bits <= 0) {
        return 0xFF;
    }
    const DWORD max = (1u << bits) - 1;
    return static_cast<BYTE>((v * 255 + max / 2) / max);
}

inline DWORD Pack(BYTE v, const Channel& c) {
    if (!c.mask) {
        return 0;
    }
    const DWORD value = c.bits >= 8 ? (static_cast<DWORD>(v) << (c.bits - 8)) : (v >> (8 - c.bits));
    return (value << c.shift) & c.mask;
}

}  // namespace

void ToBgra(const DDPIXELFORMAT& f, const BYTE* src, int src_pitch, int width, int height,
            BYTE* dst, int dst_pitch) {
    const int bpp = BitsPerPixel(f);
    const bool has_alpha = (f.dwFlags & DDPF_ALPHAPIXELS) && f.dwRGBAlphaBitMask;
    if (bpp == 32 && f.dwRBitMask == 0xFF0000 && f.dwGBitMask == 0xFF00 && f.dwBBitMask == 0xFF) {
        for (int y = 0; y < height; ++y) {
            const DWORD* s = reinterpret_cast<const DWORD*>(src + static_cast<size_t>(src_pitch) * y);
            DWORD* d = reinterpret_cast<DWORD*>(dst + static_cast<size_t>(dst_pitch) * y);
            if (has_alpha && f.dwRGBAlphaBitMask == 0xFF000000) {
                memcpy(d, s, static_cast<size_t>(width) * 4);
            } else {
                for (int x = 0; x < width; ++x) {
                    d[x] = s[x] | 0xFF000000;
                }
            }
        }
        return;
    }
    if (bpp != 16 && bpp != 32 && bpp != 24) {
        // Palettized or unknown: grey so it is visible in a comparison.
        for (int y = 0; y < height; ++y) {
            memset(dst + static_cast<size_t>(dst_pitch) * y, 0x80, static_cast<size_t>(width) * 4);
        }
        return;
    }
    const Channel r = MakeChannel(f.dwRBitMask);
    const Channel g = MakeChannel(f.dwGBitMask);
    const Channel b = MakeChannel(f.dwBBitMask);
    const Channel a = MakeChannel(has_alpha ? f.dwRGBAlphaBitMask : 0);
    if (bpp == 16) {
        for (int y = 0; y < height; ++y) {
            const WORD* s = reinterpret_cast<const WORD*>(src + static_cast<size_t>(src_pitch) * y);
            DWORD* d = reinterpret_cast<DWORD*>(dst + static_cast<size_t>(dst_pitch) * y);
            for (int x = 0; x < width; ++x) {
                const DWORD p = s[x];
                const DWORD rr = Expand((p & r.mask) >> r.shift, r.bits);
                const DWORD gg = Expand((p & g.mask) >> g.shift, g.bits);
                const DWORD bb = Expand((p & b.mask) >> b.shift, b.bits);
                const DWORD aa = a.mask ? Expand((p & a.mask) >> a.shift, a.bits) : 0xFF;
                d[x] = (aa << 24) | (rr << 16) | (gg << 8) | bb;
            }
        }
        return;
    }
    const int bytes = bpp / 8;
    for (int y = 0; y < height; ++y) {
        const BYTE* s = src + static_cast<size_t>(src_pitch) * y;
        DWORD* d = reinterpret_cast<DWORD*>(dst + static_cast<size_t>(dst_pitch) * y);
        for (int x = 0; x < width; ++x, s += bytes) {
            DWORD p = s[0] | (s[1] << 8) | (s[2] << 16) | (bytes == 4 ? (s[3] << 24) : 0);
            const DWORD rr = Expand((p & r.mask) >> r.shift, r.bits);
            const DWORD gg = Expand((p & g.mask) >> g.shift, g.bits);
            const DWORD bb = Expand((p & b.mask) >> b.shift, b.bits);
            const DWORD aa = a.mask ? Expand((p & a.mask) >> a.shift, a.bits) : 0xFF;
            d[x] = (aa << 24) | (rr << 16) | (gg << 8) | bb;
        }
    }
}

void FromBgra(const DDPIXELFORMAT& f, const BYTE* src, int src_pitch, int width, int height,
              BYTE* dst, int dst_pitch) {
    const int bpp = BitsPerPixel(f);
    if (bpp == 32 && f.dwRBitMask == 0xFF0000 && f.dwGBitMask == 0xFF00 && f.dwBBitMask == 0xFF) {
        for (int y = 0; y < height; ++y) {
            memcpy(dst + static_cast<size_t>(dst_pitch) * y, src + static_cast<size_t>(src_pitch) * y,
                   static_cast<size_t>(width) * 4);
        }
        return;
    }
    if (bpp != 16 && bpp != 32 && bpp != 24) {
        return;
    }
    const bool has_alpha = (f.dwFlags & DDPF_ALPHAPIXELS) && f.dwRGBAlphaBitMask;
    const Channel r = MakeChannel(f.dwRBitMask);
    const Channel g = MakeChannel(f.dwGBitMask);
    const Channel b = MakeChannel(f.dwBBitMask);
    const Channel a = MakeChannel(has_alpha ? f.dwRGBAlphaBitMask : 0);
    const int bytes = bpp / 8;
    for (int y = 0; y < height; ++y) {
        const BYTE* s = src + static_cast<size_t>(src_pitch) * y;
        BYTE* d = dst + static_cast<size_t>(dst_pitch) * y;
        for (int x = 0; x < width; ++x, s += 4, d += bytes) {
            const DWORD p = Pack(s[2], r) | Pack(s[1], g) | Pack(s[0], b) | Pack(s[3], a);
            d[0] = static_cast<BYTE>(p);
            d[1] = static_cast<BYTE>(p >> 8);
            if (bytes >= 3) {
                d[2] = static_cast<BYTE>(p >> 16);
            }
            if (bytes == 4) {
                d[3] = static_cast<BYTE>(p >> 24);
            }
        }
    }
}

}  // namespace mw4d3d11
