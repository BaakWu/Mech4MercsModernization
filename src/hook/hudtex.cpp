// Sharper HUD text at high resolutions (issue #27).
//
// The mission HUD's small texts are not drawn with a font: the 'Mech names in
// the lance roster, the weapon-group digits, the damage-section labels
// (HD LT CT ...) and the HUD graphics are pre-drawn images in 256x256 texture
// atlases, textures\hud\*.tga (hud4/hud5/hud6..., num.tga). A name is about
// 6 texels tall and is drawn about 1.8 times larger at 1080p, so it looks
// blocky.
//
// When the game fetches one of those images from its archive (the member
// fetch hook in shellscript.cpp), the hook replaces it with a copy four times
// larger in each direction. The texts are white masks (the game tints them):
// their alpha is upscaled with Lanczos-3 and the edges firmed a little, so
// they stay crisp instead of soft. Every other texel is copied as it is
// (see Upscale), so the rest of the HUD looks exactly as before.
// Direct3D texture coordinates are 0..1, so the larger atlas draws in exactly
// the same places; only the texel density changes. The new image is
// allocated with the game's own allocator (the one the fetch uses), so the
// game frees it as usual. Only compressed members are replaced (their buffer
// belongs to the entry; an uncompressed member points into the archive).
//
// [hud] sharp=0 turns it off.
#include "hook.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace mw4hook {
namespace {

using GameAlloc_t = void*(__cdecl*)(DWORD size, DWORD heap);
using GameFree_t = void(__cdecl*)(void* block);
GameAlloc_t g_alloc = nullptr;
GameFree_t g_free = nullptr;

constexpr int kMaxFactor = 4;
constexpr int kTaps = 6;          // Lanczos-3
constexpr float kFirm = 2.0f;     // alpha edge contrast (0 = plain Lanczos)
// Edge threshold: below 0.5 so thin, partly covered strokes (the diagonals of
// K, W, A) keep their weight instead of thinning out.
constexpr float kPivot = 0.35f;

// Archive entry layout (see shellscript.cpp).
constexpr size_t kEntryData = 0x08;
constexpr size_t kEntryStored = 0x18;
constexpr size_t kEntrySize = 0x1C;
constexpr size_t kEntryOffset = 0x20;
constexpr size_t kEntryOwned = 0x26;
constexpr size_t kEntryNameLen = 0x27;
constexpr size_t kEntryName = 0x28;
constexpr size_t kArchiveHeap = 0x24;

float Lanczos3(float t) {
    t = std::fabs(t);
    if (t < 1e-6f) {
        return 1.0f;
    }
    if (t >= 3.0f) {
        return 0.0f;
    }
    const float pi = 3.14159265f;
    return 3.0f * std::sin(pi * t) * std::sin(pi * t / 3.0f) / (pi * pi * t * t);
}

// Weights for output phase p (0..factor-1): source taps first..first+5.
struct Phase {
    int offset;  // first tap relative to the source index (dst / factor)
    float w[kTaps];
};

void BuildPhases(Phase phases[kMaxFactor], int factor) {
    for (int p = 0; p < factor; ++p) {
        const float center = (p + 0.5f) / factor - 0.5f;  // relative to source i
        const int first = static_cast<int>(std::floor(center)) - 2;
        float sum = 0.0f;
        for (int k = 0; k < kTaps; ++k) {
            phases[p].w[k] = Lanczos3(center - static_cast<float>(first + k));
            sum += phases[p].w[k];
        }
        for (float& w : phases[p].w) {
            w /= sum;
        }
        phases[p].offset = first;
    }
}

// A texel is part of a mask drawing when it is pure white (the game tints
// these at draw time) or fully transparent. The HUD's texts - 'Mech names,
// digits, labels - are such masks: white with an anti-aliased alpha on a
// transparent background.
inline bool MaskTexel(const unsigned char* p) {
    return p[3] == 0 || (p[0] == 255 && p[1] == 255 && p[2] == 255);
}

// Pixel-art doubling for the coloured HUD art (the radar's rings, rim and
// scale numbers, the damage labels, the paper doll; issue #43): 2xBR without
// blending. Each source texel becomes 2x2; a corner takes the colour of a
// neighbour where the 5x5 neighbourhood shows an edge running diagonally past
// it, so curves and slopes come out smooth instead of stair-stepped. Only
// colours of the original texels are used (nothing is blurred, and nothing
// new bleeds between tightly packed drawings), and straight edges and
// rectangle corners stay as they are.
struct Yuva {
    float y, u, v, a;
};

inline Yuva ToYuva(const unsigned char* p) {
    if (p[3] == 0) {
        return {0.0f, 0.0f, 0.0f, 0.0f};  // fully transparent: colour irrelevant
    }
    const float b = p[0], g = p[1], r = p[2];
    return {0.299f * r + 0.587f * g + 0.114f * b, -0.169f * r - 0.331f * g + 0.5f * b,
            0.5f * r - 0.419f * g - 0.081f * b, static_cast<float>(p[3])};
}

inline float Dist(const Yuva& p, const Yuva& q) {
    return 48.0f * std::fabs(p.y - q.y) + 7.0f * std::fabs(p.u - q.u) +
           6.0f * std::fabs(p.v - q.v) + 40.0f * std::fabs(p.a - q.a);
}

void XbrDouble(const unsigned char* src, int w, int h, unsigned char* dst) {
    const int W = w * 2;
    std::vector<Yuva> c(static_cast<size_t>(w) * h);
    for (int i = 0; i < w * h; ++i) {
        c[i] = ToYuva(src + static_cast<size_t>(i) * 4);
    }
    auto at = [&](int x, int y) -> const Yuva& {
        x = x < 0 ? 0 : (x >= w ? w - 1 : x);
        y = y < 0 ? 0 : (y >= h ? h - 1 : y);
        return c[static_cast<size_t>(y) * w + x];
    };
    auto texel = [&](int x, int y) {
        x = x < 0 ? 0 : (x >= w ? w - 1 : x);
        y = y < 0 ? 0 : (y >= h ? h - 1 : y);
        return src + (static_cast<size_t>(y) * w + x) * 4;
    };
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const unsigned char* e = texel(x, y);
            for (int corner = 0; corner < 4; ++corner) {
                // (dx, dy): the corner's direction; the rotated neighbourhood is
                // read through (u, v) -> (x + u*dx - ..., ...).
                const int dx = (corner & 1) ? 1 : -1;
                const int dy = (corner & 2) ? 1 : -1;
                // Neighbour at (along-x a, along-y b) in the corner's frame.
                auto n = [&](int a, int b) -> const Yuva& { return at(x + a * dx, y + b * dy); };
                const Yuva& E = n(0, 0);
                const Yuva& F = n(1, 0);
                const Yuva& H = n(0, 1);
                const Yuva& I = n(1, 1);
                const Yuva& C = n(1, -1);
                const Yuva& G = n(-1, 1);
                const Yuva& D = n(-1, 0);
                const Yuva& B = n(0, -1);
                const Yuva& F4 = n(2, 0);
                const Yuva& H5 = n(0, 2);
                const Yuva& I4 = n(2, 1);
                const Yuva& I5 = n(1, 2);
                const Yuva& C4 = n(2, -1);
                const Yuva& G5 = n(-1, 2);
                auto same = [](const Yuva& p, const Yuva& q) { return Dist(p, q) < 1.0f; };
                // Not the inside corner of a 1-texel stroke (keeps the small
                // letters' corners: HD, LT, CT, ...), and only where the
                // stroke continues past the step (a curve or a slope, not
                // the 1-texel arm of a tick mark).
                const bool corner_ok = (!same(F, B) && !same(H, D)) ||
                                       (same(E, I) && !same(F, I4) && !same(H, I5)) ||
                                       same(E, G) || same(E, C);
                const bool continues = same(F, C4) || same(H, G5);
                const unsigned char* out = e;
                if (!same(E, F) && !same(E, H) && corner_ok && continues) {
                    const float wd1 = Dist(E, C) + Dist(E, G) + Dist(I, F4) + Dist(I, H5) +
                                      4.0f * Dist(H, F);
                    const float wd2 = Dist(H, D) + Dist(H, I5) + Dist(F, I4) + Dist(F, B) +
                                      4.0f * Dist(E, I);
                    if (wd1 < wd2) {
                        out = Dist(E, F) <= Dist(E, H) ? texel(x + dx, y) : texel(x, y + dy);
                    }
                }
                const int ox = 2 * x + (dx > 0 ? 1 : 0);
                const int oy = 2 * y + (dy > 0 ? 1 : 0);
                memcpy(dst + (static_cast<size_t>(oy) * W + ox) * 4, out, 4);
            }
        }
    }
}

// The coloured art at |factor| (2 or 4) by repeated doubling.
std::vector<unsigned char> XbrUpscale(const unsigned char* src, int w, int h, int factor) {
    std::vector<unsigned char> cur(src, src + static_cast<size_t>(w) * h * 4);
    for (int f = 1; f < factor; f *= 2) {
        std::vector<unsigned char> next(cur.size() * 4);
        XbrDouble(cur.data(), w * f, h * f, next.data());
        cur.swap(next);
    }
    return cur;
}

// BGRA bytes (w x h) -> BGRA bytes (w*4 x h*4). Where the filter's whole 7x7
// source neighbourhood is mask texels, the alpha is upscaled with Lanczos-3
// and its edges firmed (colour stays white): smooth, crisp text. Everywhere
// else - translucent panels, coloured lines and digits, tightly packed boxes -
// the pixel-art doubling above is used, which only ever reuses the original
// texels' colours, so nothing bleeds between neighbouring drawings. (An
// earlier version that filtered every texel doubled the radar rings.)
//
// The white texts are filtered at |mask_factor| (at most kFactor) and copied
// up to kFactor texel for texel: the small pixel-font digits and labels look
// best filtered close to the scale they are drawn at; filtering them at 4x
// and letting the game shrink the result made them blobby (issue #43).
void Upscale(const unsigned char* src, int w, int h, int kFactor, int mask_factor,
             unsigned char* dst) {
    const std::vector<unsigned char> art = XbrUpscale(src, w, h, kFactor);
    const int fm = mask_factor < kFactor ? mask_factor : kFactor;
    const int step = kFactor / fm;  // output texels per mask texel
    Phase phases[kMaxFactor];
    BuildPhases(phases, fm);
    const int W = w * kFactor;
    const int H = h * kFactor;
    const int Wm = w * fm;
    // ok[y][x]: every texel within 3 of (x, y) is a mask texel.
    std::vector<int> bad(static_cast<size_t>(w + 1) * (h + 1), 0);  // summed area
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int v = MaskTexel(&src[(static_cast<size_t>(y) * w + x) * 4]) ? 0 : 1;
            bad[(y + 1) * (w + 1) + x + 1] = v + bad[y * (w + 1) + x + 1] +
                                             bad[(y + 1) * (w + 1) + x] - bad[y * (w + 1) + x];
        }
    }
    auto ok = [&](int x, int y) {
        const int x0 = x - 3 < 0 ? 0 : x - 3, y0 = y - 3 < 0 ? 0 : y - 3;
        const int x1 = x + 4 > w ? w : x + 4, y1 = y + 4 > h ? h : y + 4;
        return bad[y1 * (w + 1) + x1] - bad[y0 * (w + 1) + x1] - bad[y1 * (w + 1) + x0] +
                   bad[y0 * (w + 1) + x0] ==
               0;
    };
    // Alpha, horizontal: w x h -> Wm x h.
    std::vector<float> mid(static_cast<size_t>(Wm) * h);
    for (int y = 0; y < h; ++y) {
        const unsigned char* row = &src[static_cast<size_t>(y) * w * 4];
        for (int x = 0; x < Wm; ++x) {
            const Phase& ph = phases[x % fm];
            const int base = x / fm + ph.offset;
            float acc = 0.0f;
            for (int k = 0; k < kTaps; ++k) {
                int sx = base + k;
                sx = sx < 0 ? 0 : (sx >= w ? w - 1 : sx);
                acc += row[sx * 4 + 3] * ph.w[k];
            }
            mid[static_cast<size_t>(y) * Wm + x] = acc;
        }
    }
    // Vertical, then compose.
    for (int y = 0; y < H; ++y) {
        const int my = y / step;  // row in the mask-factor image
        const Phase& ph = phases[my % fm];
        const int sy0 = y / kFactor;
        const int base = my / fm + ph.offset;
        for (int x = 0; x < W; ++x) {
            const int sx0 = x / kFactor;
            const int mx = x / step;
            unsigned char* o = &dst[(static_cast<size_t>(y) * W + x) * 4];
            if (!ok(sx0, sy0)) {
                memcpy(o, &art[(static_cast<size_t>(y) * W + x) * 4], 4);
                continue;
            }
            float acc = 0.0f;
            for (int k = 0; k < kTaps; ++k) {
                int sy = base + k;
                sy = sy < 0 ? 0 : (sy >= h ? h - 1 : sy);
                acc += mid[static_cast<size_t>(sy) * Wm + mx] * ph.w[k];
            }
            float a = acc / 255.0f;
            a = (a - kPivot) * (1.0f + kFirm) + 0.5f;
            a = a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
            o[0] = o[1] = o[2] = 255;
            o[3] = static_cast<unsigned char>(a * 255.0f + 0.5f);
        }
    }
}

bool IsHudImage(const char* name, int len) {
    static const char kPrefix[] = "textures\\hud\\";
    const int prefix = sizeof(kPrefix) - 1;
    return len > prefix + 4 && _strnicmp(name, kPrefix, prefix) == 0 &&
           _strnicmp(name + len - 4, ".tga", 4) == 0;
}

int g_replaced = 0;

// ---------------------------------------------------------------------------
// 'Mech names in the lance roster, drawn from the game's own font.
//
// HUDComm (the lance roster) registers one name image per chassis index c
// (0..127) in hud5m / hud6a, 7 texels tall (3.1c 0x006A5801; the right edges
// are a float table read from that code):
//   c  0..21  hud5m  x 54  .. edge  y 8c+54
//   c 22..43  hud5m  x 143 .. edge  y 8(c-22)+54
//   c 44..73  hud6a  x 2   .. edge  y 8(c-44)+5
//   c 74..103 hud6a  x 85  .. edge  y 8(c-74)+5
//   c 104..   hud6a  x 161 .. edge  y 8(c-104)+5
// The letters fill the top 6 rows, from 2 texels in to the right edge. In the
// upscaled atlas each of these is redrawn from MicroStyle Bold Extended - the
// typeface of the original images, shipped with the game as GameOS .d3f
// bitmap fonts for the menus - at the atlas's new resolution, so the roster
// names are as sharp as the pilot names beside them. The text is the
// chassis's name from ScriptStrings_MERCS.dll (string 4500 + c), in capitals.

constexpr int kChassis = 128;
constexpr DWORD kD3fHeader = 1625;

struct D3fFont {
    std::vector<unsigned char> data;  // the .d3f file
    int k = 1;                        // glyph sheet = 256k x 256k texels; the
                                      // tables stay in 256 units (MW4Engine's
                                      // fonts are k = 4, issue #64)
    int cell = 0;                     // glyph cell height (rows)
    int cap_top = 0;                  // rows of a capital in the cell
    int cap_bottom = 0;
};
std::vector<D3fFont> g_fonts;  // MicroStyle Bold Extended sizes seen so far

struct NameRect {
    bool hud6a;
    float x0, y0, x1;  // texels of the 256x256 atlas
};
NameRect g_rects[kChassis];
bool g_rects_ok = false;
std::string g_names[kChassis];
bool g_names_loaded = false;

const unsigned char* D3fTable(const D3fFont& f, int which) {
    return f.data.data() + 0x155 + 256 * which;  // x, y, width, before, after
}

// 256k x 256k glyph sheet for a file of this size: k, or 0.
int SheetScale(DWORD size) {
    for (int k = 1; k <= 8; k *= 2) {
        if (size == kD3fHeader + static_cast<DWORD>(256 * k) * (256 * k)) {
            return k;
        }
    }
    return 0;
}

void CaptureFont(const char* name, int len, const unsigned char* data, DWORD size) {
    const int k = SheetScale(size);
    if (len < 16 || !k || memcmp(data, "D3F4", 4) != 0 ||
        _strnicmp(name + len - 11, "boldext.d3f", 11) != 0) {
        return;
    }
    bool micro = false;
    for (int i = 0; i + 10 <= len; ++i) {
        micro = micro || _strnicmp(name + i, "microstyle", 10) == 0;
    }
    if (!micro) {
        return;
    }
    D3fFont font;
    font.k = k;
    font.data.assign(data, data + size);
    font.cell = *reinterpret_cast<const int*>(data + 0x50) >> 8;  // row spacing
    if (font.cell < 6 || font.cell > 64) {
        return;
    }
    // Capital height from 'H': rows with a mostly covered texel.
    const unsigned char* x = D3fTable(font, 0);
    const unsigned char* y = D3fTable(font, 1);
    const unsigned char* w = D3fTable(font, 2);
    const unsigned char* tex = font.data.data() + kD3fHeader;
    int top = -1, bottom = -1;
    for (int r = 0; r < font.cell; ++r) {
        for (int c = 0; c < w['H']; ++c) {
            const int ty = y['H'] + r, tx = x['H'] + c;
            const int side = 256 * k;
            if (ty < 256 && tx < 256 && tex[(ty * k + k / 2) * side + tx * k + k / 2] > 128) {
                if (top < 0) top = r;
                bottom = r + 1;
            }
        }
    }
    if (top < 0 || bottom - top < 4) {
        return;
    }
    font.cap_top = top;
    font.cap_bottom = bottom;
    for (const D3fFont& f : g_fonts) {
        if (f.cap_bottom - f.cap_top == bottom - top) {
            return;  // have this size
        }
    }
    g_fonts.push_back(std::move(font));
    Log("hud: font %.*s (capitals %d px, sheet %d)\n", len, name, bottom - top, 256 * k);
}

// Under Reforged the game reads its fonts from MW4Engine's Content\Fonts
// (MW4Engine's P12), not through the archive fetch this module watches, so
// the MicroStyle Bold Extended sizes are read from there: MW4Engine's
// stand-ins (Exo 2 ExtraBold, 1024x1024 sheets), the face its menus use.
void LoadReforgedFonts() {
    static bool done = false;
    if (done || !Reforged()) {
        return;
    }
    done = true;
    wchar_t base[MAX_PATH];
    const DWORD len = GetModuleFileNameW(nullptr, base, MAX_PATH);
    wchar_t* slash = (len && len < MAX_PATH) ? wcsrchr(base, L'\\') : nullptr;
    if (!slash) {
        return;
    }
    slash[1] = L'\0';
    for (int size : {8, 9, 10, 12, 14, 18}) {
        wchar_t path[MAX_PATH];
        swprintf_s(path, L"%lsContent\\Fonts\\MercsShellScripts\\Graphics\\Fonts\\microstyle%dboldext.d3f",
                   base, size);
        HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            continue;
        }
        std::vector<unsigned char> data(GetFileSize(file, nullptr));
        DWORD read = 0;
        const bool ok = !data.empty() &&
                        ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) &&
                        read == data.size();
        CloseHandle(file);
        if (ok) {
            char name[64];
            sprintf_s(name, "microstyle%dboldext.d3f", size);
            CaptureFont(name, static_cast<int>(strlen(name)), data.data(), read);
        }
    }
}

void FindNameRects() {
    if (g_rects_ok) {
        return;
    }
    // mov [esp+14h],-2Ch; mov eax,[esp+14h]; mov [esp+18h], <right-edge table>
    unsigned char* code =
        FindUnique("hud_name_table", "C7 44 24 14 D4 FF FF FF 8B 44 24 14 C7 44 24 18");
    if (!code) {
        return;
    }
    // The column starts, pushed as floats in the five branches.
    static const struct {
        int offset;
        DWORD value;
    } kColumns[] = {{0x61, 0x42580000}, {0xBE, 0x430F0000}, {0x111, 0x40000000},
                    {0x165, 0x42AA0000}, {0x1AD, 0x43210000}};
    for (const auto& c : kColumns) {
        if (code[c.offset] != 0x68 || *reinterpret_cast<DWORD*>(code + c.offset + 1) != c.value) {
            Log("hud: name table layout not recognised; names not redrawn\n");
            return;
        }
    }
    const float* edge = *reinterpret_cast<float**>(code + 16);
    if (IsBadReadPtr(edge, kChassis * sizeof(float))) {
        return;
    }
    for (int c = 0; c < kChassis; ++c) {
        NameRect& r = g_rects[c];
        const float right = edge[c] + 1.0f;
        if (c < 22) {
            r = {false, 54.0f, 8.0f * c + 54.0f, right};
        } else if (c < 44) {
            r = {false, 143.0f, 8.0f * (c - 22) + 54.0f, right};
        } else if (c < 74) {
            r = {true, 2.0f, 8.0f * (c - 44) + 5.0f, right};
        } else if (c < 104) {
            r = {true, 85.0f, 8.0f * (c - 74) + 5.0f, right};
        } else {
            r = {true, 161.0f, 8.0f * (c - 104) + 5.0f, right};
        }
    }
    g_rects_ok = true;
}

void LoadNames() {
    if (g_names_loaded) {
        return;
    }
    g_names_loaded = true;
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    wchar_t* slash = n ? wcsrchr(path, L'\\') : nullptr;
    if (!slash) {
        return;
    }
    wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"ScriptStrings_MERCS.dll");
    HMODULE strings = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_AS_DATAFILE);
    if (!strings) {
        Log("hud: ScriptStrings_MERCS.dll not loaded (%lu)\n", GetLastError());
        return;
    }
    int loaded = 0;
    for (int c = 0; c < kChassis; ++c) {
        wchar_t text[64] = {};
        if (LoadStringW(strings, 4500 + c, text, 64) <= 0) {
            continue;
        }
        std::string name;
        for (const wchar_t* p = text; *p; ++p) {
            wchar_t ch = *p;
            if (ch == L'_' || ch == L'-') {
                ch = L' ';
            }
            if (ch >= L'a' && ch <= L'z') {
                ch = static_cast<wchar_t>(ch - L'a' + L'A');
            }
            if (ch < 0x20 || ch > 0x7E) {
                continue;
            }
            name += static_cast<char>(ch);
        }
        // As on the original images.
        const size_t mark = name.find("MARK II");
        if (mark != std::string::npos) {
            name.replace(mark, 7, "MKII");
        }
        g_names[c] = name;
        ++loaded;
    }
    FreeLibrary(strings);
    Log("hud: %d 'Mech names loaded\n", loaded);
}

// The font whose capitals are closest to the target height (a little larger
// is better than smaller: it is scaled down, not up).
const D3fFont* PickFont(float cap_px) {
    const D3fFont* best = nullptr;
    float best_score = 1e9f;
    for (const D3fFont& f : g_fonts) {
        const float ratio = (f.cap_bottom - f.cap_top) / cap_px;
        const float score = ratio >= 1.0f ? ratio - 1.0f : (1.0f / ratio - 1.0f) * 1.5f;
        if (score < best_score) {
            best_score = score;
            best = &f;
        }
    }
    return best;
}

// Bilinear sample of the font sheet, limited to one glyph's cell.
float SampleGlyph(const unsigned char* tex, int k, int gx, int gy, int gw, int gh, float u, float v) {
    if (u < 0.0f || v < 0.0f || u >= gw || v >= gh) {
        return 0.0f;
    }
    // Sheet texels: the tables are in 256 units, the sheet k times finer.
    const int side = 256 * k;
    gx *= k;
    gy *= k;
    gw *= k;
    gh *= k;
    u *= k;
    v *= k;
    const float fu = u - 0.5f, fv = v - 0.5f;
    const int u0 = static_cast<int>(std::floor(fu)), v0 = static_cast<int>(std::floor(fv));
    const float au = fu - u0, av = fv - v0;
    float acc = 0.0f;
    for (int dv = 0; dv < 2; ++dv) {
        for (int du = 0; du < 2; ++du) {
            const int cu = u0 + du, cv = v0 + dv;
            if (cu < 0 || cv < 0 || cu >= gw || cv >= gh || gy + cv >= side || gx + cu >= side) {
                continue;
            }
            const float wgt = (du ? au : 1.0f - au) * (dv ? av : 1.0f - av);
            acc += tex[(gy + cv) * side + gx + cu] * wgt;
        }
    }
    return acc / 255.0f;
}

// Draws `text` into the BGRA image (W x H, rows top-down via `row`) so its
// capitals span [top, top + cap) and it runs from `left` to `right`.
template <typename RowFn>
void DrawName(const std::string& text, const D3fFont& font, float left, float right, float top,
              float cap, int W, int H, RowFn row, bool spread = true) {
    const unsigned char* gx = D3fTable(font, 0);
    const unsigned char* gy = D3fTable(font, 1);
    const unsigned char* gw = D3fTable(font, 2);
    const unsigned char* pre = D3fTable(font, 3);
    const unsigned char* post = D3fTable(font, 4);
    const unsigned char* tex = font.data.data() + kD3fHeader;
    auto s8 = [](unsigned char v) { return v > 127 ? v - 256 : static_cast<int>(v); };
    const float scale = cap / (font.cap_bottom - font.cap_top);
    // Natural width, then spread or squeeze to fill the original's span.
    float natural = 0.0f;
    const int n = static_cast<int>(text.size());
    for (int i = 0; i < n; ++i) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        natural += (s8(pre[ch]) + gw[ch] + (i + 1 < n ? s8(post[ch]) : 0)) * scale;
    }
    const float avail = right - left;
    float sx = 1.0f, gap = 0.0f;
    if (natural > avail) {
        sx = avail / natural;
    } else if (n > 1 && spread) {
        gap = (avail - natural) / (n - 1);
        if (gap > cap * 0.35f) {
            gap = cap * 0.35f;  // keep short names left-aligned, like the originals
        }
    }
    float pen = left;
    for (int i = 0; i < n; ++i) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        pen += s8(pre[ch]) * scale * sx;
        const float gw_px = gw[ch] * scale * sx;
        const float cell_top = top - font.cap_top * scale;  // row 0 of the cell
        const int x0 = static_cast<int>(std::floor(pen)), x1 = static_cast<int>(std::ceil(pen + gw_px));
        const int y0 = static_cast<int>(std::floor(cell_top));
        const int y1 = static_cast<int>(std::ceil(cell_top + font.cell * scale));
        for (int y = y0 < 0 ? 0 : y0; y < y1 && y < H; ++y) {
            unsigned char* line = row(y);
            for (int x = x0 < 0 ? 0 : x0; x < x1 && x < W; ++x) {
                // 4x4 supersampled coverage of this output pixel.
                float cov = 0.0f;
                for (int sy = 0; sy < 4; ++sy) {
                    for (int sxs = 0; sxs < 4; ++sxs) {
                        const float px = x + (sxs + 0.5f) / 4.0f, py = y + (sy + 0.5f) / 4.0f;
                        cov += SampleGlyph(tex, font.k, gx[ch], gy[ch], gw[ch], font.cell,
                                           (px - pen) / (scale * sx), (py - cell_top) / scale);
                    }
                }
                cov /= 16.0f;
                unsigned char* o = line + x * 4;
                const int a = static_cast<int>(cov * 255.0f + 0.5f);
                if (a > o[3]) {
                    o[0] = o[1] = o[2] = 255;
                    o[3] = static_cast<unsigned char>(a > 255 ? 255 : a);
                }
            }
        }
        pen += gw_px + (i + 1 < n ? s8(post[ch]) * scale * sx : 0.0f) + gap;
    }
}

// Redraws the roster names in an upscaled hud5m / hud6a (BGRA, W x H).
void RedrawNames(bool hud6a, unsigned char* pixels, int W, int H, int factor, bool top_down) {
    FindNameRects();
    LoadNames();
    LoadReforgedFonts();
    const float cap = 6.0f * factor;
    const D3fFont* font = PickFont(cap);
    if (!g_rects_ok || !font) {
        Log("hud: names not redrawn (table %d, fonts %d)\n", g_rects_ok ? 1 : 0,
            static_cast<int>(g_fonts.size()));
        return;
    }
    auto row = [&](int y) { return pixels + static_cast<size_t>(top_down ? y : H - 1 - y) * W * 4; };
    int drawn = 0;
    for (int c = 0; c < kChassis; ++c) {
        const NameRect& r = g_rects[c];
        if (r.hud6a != hud6a || g_names[c].empty() || r.x1 <= r.x0 + 4.0f) {
            continue;
        }
        // Clear the original image, then draw the name.
        const int cx0 = static_cast<int>(r.x0 * factor), cx1 = static_cast<int>(r.x1 * factor);
        const int cy0 = static_cast<int>(r.y0 * factor), cy1 = static_cast<int>((r.y0 + 7.0f) * factor);
        for (int y = cy0; y < cy1 && y < H; ++y) {
            unsigned char* line = row(y);
            for (int x = cx0; x < cx1 && x < W; ++x) {
                unsigned char* o = line + x * 4;
                o[0] = o[1] = o[2] = 255;
                o[3] = 0;
            }
        }
        DrawName(g_names[c], *font, (r.x0 + 2.0f) * factor, r.x1 * factor, r.y0 * factor, cap, W,
                 H, row);
        ++drawn;
    }
    Log("hud: %d 'Mech names redrawn in %s (font capitals %d px, target %.0f px)\n", drawn,
        hud6a ? "hud6a" : "hud5m", font->cap_bottom - font->cap_top, cap);
}

// Texels per original texel, a power of two so every copy stays a
// power-of-two texture, which Direct3D 7 handles everywhere (issue #38).
// 4x from 960 px tall (the HUD scale, height / 600, is then 1.6 or more):
// the game filters the atlas down to the screen, and with 4x4 texels per
// original texel the smoothed curves of the radar and the other coloured art
// come out clean without skipping detail (issue #43). 2x below.
// ---------------------------------------------------------------------------
// The radar's rings, redrawn as circles (issue #43).
//
// The radar picture in hud4.tga (texels 104..235 x 128..255) is pixel art: a
// translucent disk, two 1-texel brown range rings and a rim of a dark brown
// ring with a grey outline, on the light panel above and the dark panel
// below. Magnified, the rings are staircases that the pixel-art upscaler can
// only round off where they run near 45 degrees. In the upscaled atlas the
// rings are therefore drawn again as anti-aliased circles of the same colour,
// width, centre and radius (fitted to the texture: centre 168.0, 191.5 in
// texel units, radii 26.13 and 42.37, rim 55.13 and outline 56.13). Only
// output pixels whose source texel is one of the ring, disk or panel colours
// are touched, so the scale numbers, ticks and markers stay exactly as they
// are. The texture is checked first: the ring and rim texels must lie on
// those circles, or nothing is changed.
// ---------------------------------------------------------------------------
// The target panel's weapon names, drawn from the game's font (issue #43).
//
// When the reticle is on a 'Mech, the target panel lists its weapons as small
// images: one per weapon type, 28 x 4 texels, in a 3 x 4 pixel font on a
// 4-texel grid. HUDTargetDamage registers them in two loops (3.1c 0x0065205D:
// hud4, ids 100.., x 60..88, y 24 + 4i, 58 rows; 0x006520B7: hud4x, 9 rows).
// Four texels tall, they are hard to read at any size. Each row is decoded
// from its pixels (the table below; the game has no text for them) and drawn
// again in MicroStyle Bold Extended, the HUD's typeface, at the atlas's new
// resolution: same text, place and height, left-aligned like the original.
// A row with a glyph not in the table is left as it is.
namespace weapons {

// 3 x 4 glyph, rows top to bottom, bit 2 = left column.
struct Glyph {
    unsigned short bits;
    char ch;
};
constexpr unsigned short G(int r0, int r1, int r2, int r3) {
    return static_cast<unsigned short>((r0 << 9) | (r1 << 6) | (r2 << 3) | r3);
}
// The font draws M two ways; one of them (0b111 in row 3) is also its N,
// which only "LNG TOM" uses (fixed up below).
const Glyph kGlyphs[] = {
    {G(4, 4, 4, 7), 'L'}, {G(7, 7, 6, 5), 'R'}, {G(3, 4, 4, 3), 'C'}, {G(5, 7, 5, 5), 'M'},
    {G(5, 7, 7, 5), 'M'}, {G(7, 4, 2, 7), 'S'}, {G(2, 5, 7, 5), 'A'}, {G(7, 5, 5, 7), 'O'},
    {G(7, 2, 2, 2), 'T'}, {G(7, 7, 4, 4), 'P'}, {G(3, 4, 5, 3), 'G'}, {G(5, 5, 5, 7), 'U'},
    {G(7, 1, 7, 7), '2'}, {G(6, 2, 2, 7), '1'}, {G(7, 4, 6, 7), 'E'}, {G(5, 7, 2, 5), 'X'},
    {G(6, 5, 7, 7), 'B'}, {G(7, 6, 3, 7), '5'}, {G(6, 5, 5, 7), 'D'}, {G(3, 5, 7, 1), '4'},
    {G(7, 4, 6, 4), 'F'}, {G(5, 5, 7, 5), 'H'}, {G(5, 5, 6, 5), 'K'}, {G(4, 4, 7, 7), '6'},
    {G(7, 2, 2, 7), 'I'}, {G(7, 1, 3, 7), '3'}, {G(6, 5, 5, 6), 'D'},
};
constexpr int kX0 = 60, kX1 = 88, kY0 = 24;

// The text of row i (y = kY0 + 4i), or "" if a glyph is unknown.
std::string Decode(const unsigned char* src, int w, bool top_down, int y) {
    auto on = [&](int x, int yy) {
        const unsigned char* p = src + (static_cast<size_t>(top_down ? yy : w - 1 - yy) * w + x) * 4;
        return p[3] > 127 && p[2] > 127;
    };
    std::string text;
    int x = kX0, prev_end = -1;
    while (x < kX1) {
        bool col = false;
        for (int r = 0; r < 4; ++r) {
            col = col || on(x, y + r);
        }
        if (!col) {
            ++x;
            continue;
        }
        const int start = x;
        while (x < kX1) {
            bool c = false;
            for (int r = 0; r < 4; ++r) {
                c = c || on(x, y + r);
            }
            if (!c) {
                break;
            }
            ++x;
        }
        if (x - start != 3) {
            return "";
        }
        unsigned short bits = 0;
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 3; ++c) {
                bits = static_cast<unsigned short>(bits | (on(start + c, y + r) ? 1 << ((3 - r) * 3 + 2 - c) : 0));
            }
        }
        char ch = 0;
        for (const Glyph& g : kGlyphs) {
            ch = g.bits == bits ? g.ch : ch;
        }
        if (!ch) {
            return "";
        }
        if (prev_end >= 0 && start - prev_end >= 2) {
            text += ' ';
        }
        text += ch;
        prev_end = x;
    }
    for (size_t i = 0; i < text.size(); ++i) {  // O next to a digit is a zero
        const bool digit_near = (i > 0 && isdigit(static_cast<unsigned char>(text[i - 1]))) ||
                                (i + 1 < text.size() && isdigit(static_cast<unsigned char>(text[i + 1])));
        if (text[i] == 'O' && digit_near) {
            text[i] = '0';
        }
    }
    // The ambiguous M/N glyph: N in NARC and LNG TOM (also "C NARC").
    for (const char* word : {"MARC", "LMG"}) {
        const size_t at = text.find(word);
        if (at != std::string::npos && (at == 0 || text[at - 1] == ' ')) {
            text[at + (word[0] == 'M' ? 0 : 1)] = 'N';
        }
    }
    return text;
}

void Redraw(const unsigned char* src, int w, bool top_down, unsigned char* out, int W, int H,
            int factor, int rows, const char* atlas) {
    const float cap = 4.0f * factor;
    LoadReforgedFonts();
    const D3fFont* font = PickFont(cap);
    if (!font) {
        Log("hud: %s weapon names not redrawn (no font yet)\n", atlas);
        return;
    }
    auto row = [&](int y) { return out + static_cast<size_t>(top_down ? y : H - 1 - y) * W * 4; };
    int drawn = 0, skipped = 0;
    std::string list;
    for (int i = 0; i < rows; ++i) {
        const int y = kY0 + 4 * i;
        const std::string text = Decode(src, w, top_down, y);
        if (text.empty()) {
            ++skipped;
            continue;
        }
        for (int yy = y * factor; yy < (y + 4) * factor && yy < H; ++yy) {
            unsigned char* line = row(yy);
            for (int x = kX0 * factor; x < kX1 * factor && x < W; ++x) {
                unsigned char* o = line + x * 4;
                o[0] = o[1] = o[2] = 255;
                o[3] = 0;
            }
        }
        DrawName(text, *font, (kX0 + 1.0f) * factor, static_cast<float>(kX1 * factor),
                 static_cast<float>(y * factor), cap, W, H, row, false);
        list += (drawn ? ", " : "") + text;
        ++drawn;
    }
    Log("hud: %d weapon names redrawn in %s (%d left as they were): %s\n", drawn, atlas, skipped,
        list.c_str());
}

}  // namespace weapons

namespace radar {

struct Bgra {
    unsigned char b, g, r, a;
};
constexpr Bgra kInside = {248, 251, 248, 77};
constexpr Bgra kRing = {42, 97, 146, 251};
constexpr Bgra kRim = {12, 48, 69, 251};
constexpr Bgra kOutline = {86, 86, 86, 251};
constexpr Bgra kLight = {236, 243, 236, 109};
constexpr Bgra kDark = {64, 64, 74, 251};
constexpr float kCx = 168.0f, kCy = 191.5f;  // texel units, continuous
constexpr float kRings[2] = {26.13f, 42.37f};
constexpr float kRimR = 55.13f, kOutlineR = 56.13f;
constexpr int kX0 = 104, kY0 = 128, kX1 = 236, kY1 = 256;
constexpr float kAa = 0.3f;  // edge softness, texels

inline bool Is(const unsigned char* p, const Bgra& c) {
    return p[0] == c.b && p[1] == c.g && p[2] == c.r && p[3] == c.a;
}

// Ring and rim texels must lie on the fitted circles.
bool Matches(const unsigned char* src, int w, bool top_down) {
    auto texel = [&](int x, int y) {
        return src + (static_cast<size_t>(top_down ? y : w - 1 - y) * w + x) * 4;
    };
    int ring = 0, ring_on = 0, rim = 0, rim_on = 0;
    for (int y = kY0; y < kY1; ++y) {
        for (int x = kX0; x < kX1; ++x) {
            const unsigned char* p = texel(x, y);
            const float d = std::hypot(x + 0.5f - kCx, y + 0.5f - kCy);
            if (Is(p, kRing)) {
                ++ring;
                ring_on += std::fabs(d - kRings[0]) < 1.2f || std::fabs(d - kRings[1]) < 1.2f;
            } else if (Is(p, kRim)) {
                ++rim;
                rim_on += std::fabs(d - kRimR) < 1.5f;
            }
        }
    }
    return ring > 300 && rim > 250 && ring_on * 100 >= ring * 97 && rim_on * 100 >= rim * 97;
}

void Over(float* c, const Bgra& k, float a) {
    c[0] = c[0] * (1 - a) + k.b * a;
    c[1] = c[1] * (1 - a) + k.g * a;
    c[2] = c[2] * (1 - a) + k.r * a;
    c[3] = c[3] * (1 - a) + k.a * a;
}

float Stroke(float d, float r) {  // coverage of a 1-texel stroke at radius r
    const float c = (0.5f - std::fabs(d - r)) / kAa + 0.5f;
    return c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
}

// src: the original 256x256 BGRA texels; out: the upscaled W x H BGRA image.
void Redraw(const unsigned char* src, int w, unsigned char* out, int W, int factor, bool top_down) {
    auto texel = [&](int x, int y) {
        x = x < 0 ? 0 : (x >= w ? w - 1 : x);
        y = y < 0 ? 0 : (y >= w ? w - 1 : y);
        return src + (static_cast<size_t>(top_down ? y : w - 1 - y) * w + x) * 4;
    };
    const Bgra* known[] = {&kInside, &kRing, &kRim, &kOutline, &kLight, &kDark};
    int changed = 0;
    for (int Y = kY0 * factor; Y < kY1 * factor; ++Y) {
        unsigned char* row = out + static_cast<size_t>(top_down ? Y : W - 1 - Y) * W * 4;
        for (int X = kX0 * factor; X < kX1 * factor; ++X) {
            const float px = (X + 0.5f) / factor, py = (Y + 0.5f) / factor;
            const float d = std::hypot(px - kCx, py - kCy);
            if (d >= kOutlineR + 1.0f) {
                continue;
            }
            const unsigned char* t = texel(X / factor, Y / factor);
            bool is_known = false;
            for (const Bgra* k : known) {
                is_known = is_known || Is(t, *k);
            }
            if (!is_known) {
                continue;  // a tick, number or marker: keep it
            }
            // The panel just outside the rim along this ray.
            const float ux = d > 1e-4f ? (px - kCx) / d : 1.0f;
            const float uy = d > 1e-4f ? (py - kCy) / d : 0.0f;
            const Bgra* outside = nullptr;
            for (float step = 1.6f; step < 6.0f && !outside; step += 1.0f) {
                const unsigned char* o = texel(static_cast<int>(kCx + ux * (kOutlineR + step)),
                                               static_cast<int>(kCy + uy * (kOutlineR + step)));
                outside = Is(o, kLight) ? &kLight : (Is(o, kDark) ? &kDark : nullptr);
            }
            if (!outside && d >= kOutlineR - 0.5f) {
                continue;
            }
            const Bgra& base = outside ? *outside : kInside;
            float c[4] = {static_cast<float>(base.b), static_cast<float>(base.g),
                          static_cast<float>(base.r), static_cast<float>(base.a)};
            float inside = (kOutlineR + 0.5f - d) / kAa + 0.5f;
            inside = inside < 0.0f ? 0.0f : (inside > 1.0f ? 1.0f : inside);
            Over(c, kInside, inside);
            Over(c, kRing, Stroke(d, kRings[0]));
            Over(c, kRing, Stroke(d, kRings[1]));
            Over(c, kRim, Stroke(d, kRimR));
            Over(c, kOutline, Stroke(d, kOutlineR));
            unsigned char* o = row + static_cast<size_t>(X) * 4;
            for (int i = 0; i < 4; ++i) {
                o[i] = static_cast<unsigned char>(c[i] + 0.5f);
            }
            ++changed;
        }
    }
    Log("hud: radar rings redrawn as circles (%d pixels)\n", changed);
}

}  // namespace radar

// The white texts' filter factor: 2x up to 1200 px tall, 4x above (as before
// issue #43), so they are filtered close to the scale they are drawn at.
int MaskFactor() {
    int w = 0, h = 0;
    SelectedSize(&w, &h);
    return h > 1200 ? 4 : 2;
}

int HudFactor() {
    int w = 0, h = 0;
    SelectedSize(&w, &h);
    const int f = h >= 960 ? 4 : 2;
    const int forced = GetConfig().debug_hud_factor;  // test aid
    return forced == 2 || forced == 4 ? forced : f;
}

}  // namespace

void SetGameAllocator(void* alloc, void* free_fn) {
    g_alloc = reinterpret_cast<GameAlloc_t>(alloc);
    g_free = reinterpret_cast<GameFree_t>(free_fn);
}

// Called by the archive member fetch hook after the game filled the entry.
void SharpenHudImage(unsigned char* entry, void* archive) {
    if (!GetConfig().hud_sharp || !g_alloc || !g_free || !archive) {
        return;
    }
    const int len = entry[kEntryNameLen];
    const char* name = reinterpret_cast<const char*>(entry + kEntryName);
    {
        const unsigned char* fdata = *reinterpret_cast<unsigned char**>(entry + kEntryData);
        const DWORD fsize = *reinterpret_cast<DWORD*>(entry + kEntrySize);
        if (fdata && len > 4 && _strnicmp(name + len - 4, ".d3f", 4) == 0) {
            CaptureFont(name, len, fdata, fsize);
            return;
        }
    }
    if (!IsHudImage(name, len)) {
        return;
    }
    if (GetConfig().debug_hud_dump) {
        // Test aid: the original image as mw4hook-hud\<name>.tga.
        const unsigned char* d = *reinterpret_cast<unsigned char**>(entry + kEntryData);
        const DWORD n = *reinterpret_cast<DWORD*>(entry + kEntrySize);
        wchar_t path[MAX_PATH];
        DWORD plen = GetModuleFileNameW(nullptr, path, MAX_PATH);
        wchar_t* slash = plen ? wcsrchr(path, L'\\') : nullptr;
        const char* base = name + len;
        while (base > name && base[-1] != '\\') {
            --base;
        }
        if (d && slash) {
            wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"mw4hook-hud");
            CreateDirectoryW(path, nullptr);
            swprintf_s(slash + 1, MAX_PATH - (slash + 1 - path), L"mw4hook-hud\\%.*hs",
                       static_cast<int>(name + len - base), base);
            HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                WriteFile(f, d, n, &written, nullptr);
                CloseHandle(f);
            }
        }
    }
    const DWORD stored = *reinterpret_cast<DWORD*>(entry + kEntryStored);
    const DWORD size = *reinterpret_cast<DWORD*>(entry + kEntrySize);
    unsigned char* data = *reinterpret_cast<unsigned char**>(entry + kEntryData);
    // Only a decompressed member owns its buffer (see above).
    if (!data || stored >= size || !entry[kEntryOwned] ||
        *reinterpret_cast<int*>(entry + kEntryOffset) == -1 || size < 18) {
        return;
    }
    // Uncompressed 32-bit true-colour TGA, no colour map, at most 512 wide.
    const int id_len = data[0];
    const int w = data[12] | (data[13] << 8);
    const int h = data[14] | (data[15] << 8);
    if (data[1] != 0 || data[2] != 2 || data[16] != 32 || w <= 0 || h <= 0 || w > 512 ||
        h > 512) {
        return;
    }
    const DWORD pixels = static_cast<DWORD>(w) * h * 4;
    if (18u + id_len + pixels > size) {
        return;
    }
    const int factor = HudFactor();
    const int W = w * factor;
    const int H = h * factor;
    const DWORD out_size = 18u + static_cast<DWORD>(W) * H * 4;
    const DWORD heap = *reinterpret_cast<DWORD*>(static_cast<char*>(archive) + kArchiveHeap);
    auto* out = static_cast<unsigned char*>(g_alloc(out_size, heap));
    if (!out) {
        return;
    }
    memset(out, 0, 18);
    out[2] = 2;
    out[12] = static_cast<unsigned char>(W & 0xFF);
    out[13] = static_cast<unsigned char>(W >> 8);
    out[14] = static_cast<unsigned char>(H & 0xFF);
    out[15] = static_cast<unsigned char>(H >> 8);
    out[16] = 32;
    out[17] = data[17];  // alpha bits and row order unchanged
    const DWORD upscale_start = GetTickCount();
    Upscale(data + 18 + id_len, w, h, factor, MaskFactor(), out + 18);
    const DWORD upscale_ms = GetTickCount() - upscale_start;
    if (w == 256 && h == 256 && len >= 8 && _strnicmp(name + len - 8, "hud4.tga", 8) == 0 &&
        (len == 8 || name[len - 9] == '\\')) {
        const bool top_down = (data[17] & 0x20) != 0;
        if (radar::Matches(data + 18 + id_len, w, top_down)) {
            radar::Redraw(data + 18 + id_len, w, out + 18, W, factor, top_down);
        } else {
            Log("hud: hud4 radar not as expected; rings left as they are\n");
        }
    }
    if (GetConfig().hud_names && w == 256 && h == 256) {
        const bool hud4 = len >= 8 && _strnicmp(name + len - 8, "hud4.tga", 8) == 0 &&
                          (len == 8 || name[len - 9] == '\\');
        const bool hud4x = len >= 9 && _strnicmp(name + len - 9, "hud4x.tga", 9) == 0;
        if (hud4 || hud4x) {
            weapons::Redraw(data + 18 + id_len, w, (data[17] & 0x20) != 0, out + 18, W, H, factor,
                            hud4 ? 58 : 9, hud4 ? "hud4" : "hud4x");
        }
        const bool hud5m = len >= 9 && _strnicmp(name + len - 9, "hud5m.tga", 9) == 0;
        const bool hud6a = len >= 9 && _strnicmp(name + len - 9, "hud6a.tga", 9) == 0;
        if (hud5m || hud6a) {
            RedrawNames(hud6a, out + 18, W, H, factor, (data[17] & 0x20) != 0);
        }
    }
    g_free(data);
    *reinterpret_cast<unsigned char**>(entry + kEntryData) = out;
    *reinterpret_cast<DWORD*>(entry + kEntrySize) = out_size;
    if (g_replaced++ < 40) {
        Log("hud: %.*s %dx%d -> %dx%d (%lu ms)\n", len, name, w, h, W, H, upscale_ms);
    }
}

}  // namespace mw4hook
