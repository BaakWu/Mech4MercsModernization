// Upscaled textures (issue #69) on the Direct3D 11 backend.
//
// [graphics] hd_textures=1 loads <game>\<hd_textures_dir>\index.txt (built by
// tools/hdtextures/build.py). When the game uploads a texture (the Blt from a
// system-memory texture into a video-memory one), level 0 is identified by
// HdKey and, when the pack has a copy, that copy (a BC7 .dds with its own mip
// chain) is loaded once and drawn instead. The game's own texture is still
// uploaded and kept, so Ctrl+F10 switches between the two at once. The game's
// coordinates are 0..1, so the larger copy draws in the same place.
//
// [debug] tex_dump=1 writes each uploaded texture the pack does not have to
// mw4hook-texdump\<key>.bmp (and logs its size and format), to check the
// lookup keys against the extracted textures.
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "d3d11_backend.h"

namespace mw4hdtex {

using mw4ddraw::Log;
using namespace mw4d3d11;

namespace {

constexpr uint64_t kK = 0x9E3779B97F4A7C15ull;
// textures\\@pilot.tga (64 x 64): its alpha signature identifies the mission
// portrait even when the game changes the pilot's colour tone.
constexpr uint64_t kPilotAlphaKey = 0xcb6a78e40e5dd896ull;

struct IndexEntry {
    std::wstring file;
    bool alpha;
    bool cutout;  // index flag 'c': smooth alpha on every level, cut at one half
    bool has_akey;  // index lines "<key> <file> a <alpha key>"
    uint64_t akey;
};

// Painted 'Mech skins (camo.txt, tools/hdtextures/build.py write_camo).
struct CamoPicture {
    int level;  // 0: 512 .. 5: 16 (the game paints every level)
    int size;
    std::wstring dds;  // the upscaled level-0 picture
    std::string name;
    std::vector<BYTE> v;  // per point: r g b a (base) or r g b (camouflage)
    size_t point_count = 0;
};
constexpr size_t kMaxCamoPoints = 4096;
constexpr int kMaxCamoCoord = 1023;
constexpr int kMaxCompostTiles = 64;
constexpr UINT kMaxDdsDimension = 16384;
std::vector<POINT> g_camo_points;
std::vector<CamoPicture> g_camo_bases, g_camo_skins;

// Composited terrain (compost\<map>\compost.txt, tools/hdtextures/compost.py):
// the game blends the ground near the camera at run time, one tile of the
// map's grid at a time; such a tile is recognised by its signature (sig: 8 x
// 8 RGB of compost.py's own composite of the recipe; older packs: of the
// baked page block) and blended again from the upscaled layers.
struct CompostPic {
    std::wstring file;
    ID3D11ShaderResourceView* srv = nullptr;
    bool tried = false;
    uint64_t bytes = 0;
};
struct CompostStep {
    int kind;  // 0 background, 1 layer, 2 light, 3 piece, 4 picture (CompostDraw)
    int colour, mask;
    float x0, y0, x1, y1, offset;
    float mx0 = 0, my0 = 0, mx1 = 0, my1 = 0;  // the mask's (picture's) rect
    float cox = 0, coy = 0, cpx = 256, cpy = 256;  // the colour's origin and repeat
    int flags = 0;
};
constexpr int kSig = 8 * 8 * 3;
struct CompostMap {
    std::string name;
    std::wstring dir;
    int tiles = 32;
    float units = 8192;
    float tint[3] = {1, 1, 1};
    float offset[3] = {0, 0, 0};  // added after the tint (the bake's ambient term)
    int match = 0;  // compost.txt 'match N': tiles on the game's colours at 64 x N px a tile (ps_tmatch)
    std::vector<CompostPic> pics;
    std::vector<CompostStep> steps;
    std::vector<std::array<float, kSig>> sig;  // index ty * tiles + tx
    std::vector<std::array<float, 3>> sig_mean;
    std::vector<std::wstring> pages;  // the map's baked page files (compost.txt 'pages')
};
std::vector<CompostMap> g_compost;
// The map being played: the one whose baked page the pack replaced last
// (every map's composited tiles would be ~90 x 1024 signatures to search).
std::unordered_map<uint64_t, int> g_page_map;  // page file name key -> g_compost index
int g_active_map = -1;

// The map being played: set from any terrain page the pack replaced, by key
// or by signature (2026-12-08: the owner's pilot uploads every texture in a
// changed tone, so the pages were matched by signature and the map was never
// set; the tiles were then searched across every map and matched to others).
// The map named by the game's own files (Mw4TerrainMap: the dinput proxy sees
// the map's .fgd / compost index read from its archive). Once known it wins
// over the pages: 2026-12-09, Halloran V - Escort (hallor03, no compositing
// data) uploaded a plain green page in the pilot's tone, the signature search
// took an Eaton page for it, the map was set to eaton01 and 40 of Escort's
// ground tiles were drawn from eaton01's recipe.
bool g_map_by_name = false;
std::string g_map_name;
uint64_t g_terrain_pic_bytes = 0;
constexpr uint64_t kMaxTerrainPicBytes = 128ull << 20;
constexpr size_t kMaxTerrainPics = 512;

void ReleaseCompostPicsExcept(int keep) {
    for (size_t i = 0; i < g_compost.size(); ++i) {
        if (static_cast<int>(i) == keep) {
            continue;
        }
        for (CompostPic& p : g_compost[i].pics) {
            if (p.srv) {
                mw4d3d11::ForgetBound(p.srv);
                p.srv->Release();
                p.srv = nullptr;
                p.bytes = 0;
                p.tried = false;  // reload if this map is played again
            }
        }
    }
    g_terrain_pic_bytes = 0;
    if (keep >= 0 && static_cast<size_t>(keep) < g_compost.size()) {
        for (const CompostPic& p : g_compost[keep].pics) {
            g_terrain_pic_bytes += p.bytes;
        }
    }
}

void NoteMapPage(uint64_t file_key) {
    if (g_map_by_name) {
        return;
    }
    auto page = g_page_map.find(file_key);
    if (page != g_page_map.end() && page->second != g_active_map) {
        g_active_map = page->second;
        ReleaseCompostPicsExcept(g_active_map);
        Log("hdtex: map %s (from its terrain page)\n", g_compost[g_active_map].name.c_str());
    }
}

// Colour signatures (sigs.txt, tools/hdtextures/build.py write_sigs): the
// second lookup when the exact key misses. For some pilots the game uploads
// every texture with its tone changed (2026-12-04: about gamma 1.09 darker,
// alpha unchanged), so no key matches; the 8 x 8 average colours still
// identify the picture once a gain and gamma are fitted.
constexpr int kSigCells = 64;
struct SigEntry {
    std::wstring file;
    char kind;  // 'o' opaque, 'a' alpha, 'c' cut-out
    bool has_akey;
    uint64_t akey;
    uint64_t mask;
    uint8_t v[kSigCells * 3];
};
std::vector<SigEntry> g_sigs;
std::unordered_map<uint64_t, std::vector<int>> g_sigs_by_size;  // (w << 16) | h
std::unordered_map<uint64_t, int> g_sig_seen;                    // upload key ^ alpha key -> entry or -1
struct SessionTone {
    bool known = false;
    float gain = 1.0f, gamma = 1.0f;
    std::vector<float> gains, gammas;
} g_tone;

struct Loaded {
    ID3D11ShaderResourceView* srv = nullptr;
    int users = 0;
    uint64_t bytes = 0;
    bool alpha = false;
    bool cutout = false;
};

bool g_init = false;
bool g_pilot_portraits = true;
float g_terrain_bias = 0.0f;  // [graphics] hd_terrain_lod_bias
unsigned g_antialias = 0;     // [graphics] antialias (issue #71)
// Upload time (the hitches of issue #69 on Tharkad): total and worst, and
// what a slow one did (OnUploadImpl's path; g_made: a copy was made).
double g_upload_ms = 0, g_upload_max_ms = 0;
const char* g_upload_path = "";
bool g_made = false;
bool g_pack = false;    // index loaded
bool g_dump = false;
bool g_light_fit = false;  // [debug] light_fit (issue #71 experiment)
std::wstring g_dir;
std::wstring g_normal_dir;  // [graphics] normal_maps_dir (issue #173)
struct NormalEntry {
    ID3D11ShaderResourceView* srv = nullptr;
    uint64_t bytes = 0;
    unsigned users = 0;
    uint64_t last_use = 0;
};
std::unordered_map<std::string, NormalEntry> g_normals;
std::unordered_set<std::string> g_missing_normals;
uint64_t g_normal_clock = 0;
uint64_t g_normal_bytes = 0;
constexpr uint64_t kMaxNormalBytes = 96ull << 20;
constexpr size_t kMaxNormalMaps = 256;
constexpr size_t kMaxNormalLookups = 2048;
std::unordered_map<uint64_t, std::vector<IndexEntry>> g_index;
std::unordered_map<uint64_t, Loaded> g_loaded;
std::unordered_map<uint64_t, bool> g_missing;  // failed DDS/composite keys (negative cache)
std::unordered_map<uint64_t, bool> g_dumped;
unsigned g_uploads = 0, g_hits = 0, g_misses = 0, g_failed = 0;
uint64_t g_bytes = 0;

uint64_t Mix(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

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

bool ReadFileAll(const std::wstring& path, std::vector<BYTE>* out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (256ll << 20);
    if (ok) {
        out->resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, out->data(), static_cast<DWORD>(out->size()), &got, nullptr) &&
             got == out->size();
    }
    CloseHandle(f);
    return ok;
}

void LoadIndex() {
    std::vector<BYTE> text;
    const std::wstring path = g_dir + L"index.txt";
    if (!ReadFileAll(path, &text)) {
        Log("hdtex: no index at %ls\n", path.c_str());
        return;
    }
    text.push_back('\n');
    size_t files = 0;
    std::unordered_map<std::string, bool> seen;
    const char* p = reinterpret_cast<const char*>(text.data());
    const char* end = p + text.size();
    while (p < end) {
        const char* eol = static_cast<const char*>(memchr(p, '\n', end - p));
        if (!eol) {
            break;
        }
        if (*p != '#' && eol - p > 18) {
            char* after = nullptr;
            const uint64_t key = _strtoui64(p, &after, 16);
            if (after && *after == ' ') {
                const char* name = after + 1;
                const char* name_end = name;
                while (name_end < eol && *name_end != ' ' && *name_end != '\r') {
                    ++name_end;
                }
                std::string file(name, name_end);
                const bool cutout = name_end + 1 < eol && name_end[1] == 'c';
                const bool alpha = cutout || (name_end + 1 < eol && name_end[1] == 'a');
                IndexEntry e{std::wstring(file.begin(), file.end()), alpha, cutout, false, 0};
                if (alpha && name_end + 3 < eol && name_end[2] == ' ') {
                    char* akey_end = nullptr;
                    e.akey = _strtoui64(name_end + 3, &akey_end, 16);
                    e.has_akey = akey_end && akey_end > name_end + 3;
                }
                if (!seen.count(file)) {
                    seen[file] = true;
                    ++files;
                }
                g_index[key].push_back(e);
            }
        }
        p = eol + 1;
    }
    g_pack = !g_index.empty();
    Log("hdtex: %zu textures, %zu keys from %ls\n", files, g_index.size(), path.c_str());
}

int HexByte(const char* p) {
    auto nib = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    };
    const int hi = nib(p[0]), lo = nib(p[1]);
    return hi < 0 || lo < 0 ? -1 : hi * 16 + lo;
}

// camo.txt: "points x,y ..." then "base|camo <level> <size> <dds> <name> <hex>".
void LoadCamo() {
    std::vector<BYTE> text;
    const std::wstring path = g_dir + L"camo.txt";
    if (!ReadFileAll(path, &text)) {
        return;  // a pack without painted skins
    }
    text.push_back('\n');
    const char* p = reinterpret_cast<const char*>(text.data());
    const char* end = p + text.size();
    while (p < end) {
        const char* eol = static_cast<const char*>(memchr(p, '\n', end - p));
        if (!eol) {
            break;
        }
        std::string line(p, eol);
        p = eol + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("points ", 0) == 0) {
            std::vector<POINT> points;
            const char* q = line.c_str() + 7;
            bool ok = true;
            while (*q) {
                char* after = nullptr;
                const long x = strtol(q, &after, 10);
                if (!after || *after != ',') {
                    ok = false;
                    break;
                }
                const long y = strtol(after + 1, &after, 10);
                if (x < 0 || y < 0 || x > kMaxCamoCoord || y > kMaxCamoCoord ||
                    points.size() >= kMaxCamoPoints) {
                    ok = false;
                    break;
                }
                points.push_back({x, y});
                q = after;
                while (*q == ' ') {
                    ++q;
                }
            }
            // A later points line invalidates pictures loaded against the old
            // list; malformed coordinates disable painted skins instead of
            // allowing out-of-bounds lookups later.
            g_camo_bases.clear();
            g_camo_skins.clear();
            if (ok && !points.empty()) {
                g_camo_points.swap(points);
            } else {
                g_camo_points.clear();
                Log("hdtex: camo.txt: invalid or empty points line; painted skins off\n");
            }
            continue;
        }
        const bool base = line.rfind("base ", 0) == 0;
        if (!base && line.rfind("camo ", 0) != 0) {
            continue;
        }
        // kind level size dds name hex
        size_t f[6] = {};
        size_t pos = 0;
        int n = 0;
        while (n < 6 && pos < line.size()) {
            f[n++] = pos;
            const size_t sp = line.find(' ', pos);
            if (sp == std::string::npos) {
                break;
            }
            pos = sp + 1;
        }
        if (n < 6) {
            continue;
        }
        CamoPicture c;
        c.level = atoi(line.c_str() + f[1]);
        c.size = atoi(line.c_str() + f[2]);
        const std::string dds = line.substr(f[3], f[4] - f[3] - 1);
        c.dds.assign(dds.begin(), dds.end());
        c.name = line.substr(f[4], f[5] - f[4] - 1);
        const size_t stride = base ? 4 : 3;
        const char* hex = line.c_str() + f[5];
        const size_t count = (line.size() - f[5]) / 2;
        // Levels 0..5 (512..16 px): the game paints a 'Mech's skin at
        // every level from that level's base and camouflage files (issue
        // #84, checked on dumped 128/64/32/16 px skins).
        if (g_camo_points.empty() || g_camo_points.size() > kMaxCamoPoints ||
            count != g_camo_points.size() * stride || c.level < 0 || c.level > 5 ||
            c.size != (512 >> c.level)) {
            continue;
        }
        c.point_count = g_camo_points.size();
        c.v.resize(count);
        bool ok = true;
        for (size_t i = 0; i < count && ok; ++i) {
            const int b = HexByte(hex + i * 2);
            ok = b >= 0;
            c.v[i] = static_cast<BYTE>(b);
        }
        if (ok) {
            (base ? g_camo_bases : g_camo_skins).push_back(std::move(c));
        }
    }
    Log("hdtex: painted skins: %zu base and %zu camouflage pictures, %zu points\n",
        g_camo_bases.size(), g_camo_skins.size(), g_camo_points.size());
}

int HexByte(const char* p);

void LoadSigs() {
    std::vector<BYTE> text;
    if (!ReadFileAll(g_dir + L"sigs.txt", &text)) {
        return;
    }
    text.push_back(0);
    char* save = nullptr;
    for (char* line = strtok_s(reinterpret_cast<char*>(text.data()), "\r\n", &save); line;
         line = strtok_s(nullptr, "\r\n", &save)) {
        if (line[0] == '#') {
            continue;
        }
        char file[64] = {}, kind[4] = {}, akey[24] = {}, mask[24] = {};
        int w = 0, h = 0, n = 0;
        if (sscanf_s(line, "%63s %d %d %3s %23s %23s %n", file, 64, &w, &h, kind, 4, akey, 24, mask, 24, &n) < 6 ||
            strlen(line + n) < kSigCells * 6) {
            continue;
        }
        SigEntry e;
        e.file = std::wstring(file, file + strlen(file));
        e.kind = kind[0];
        e.has_akey = akey[0] != '-';
        e.akey = e.has_akey ? _strtoui64(akey, nullptr, 16) : 0;
        e.mask = _strtoui64(mask, nullptr, 16);
        for (int i = 0; i < kSigCells * 3; ++i) {
            e.v[i] = static_cast<uint8_t>(HexByte(line + n + i * 2));
        }
        g_sigs_by_size[(static_cast<uint64_t>(w) << 16) | static_cast<uint64_t>(h)].push_back(
            static_cast<int>(g_sigs.size()));
        g_sigs.push_back(std::move(e));
    }
    Log("hdtex: %zu colour signatures\n", g_sigs.size());
}

uint64_t NameKey(const std::wstring& s);

void LoadCompost() {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_dir + L"compost\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') {
            continue;
        }
        CompostMap m;
        m.dir = g_dir + L"compost\\" + fd.cFileName + L"\\";
        std::vector<BYTE> text;
        if (!ReadFileAll(m.dir + L"compost.txt", &text)) {
            continue;
        }
        text.push_back(0);
        char* save = nullptr;
        for (char* line = strtok_s(reinterpret_cast<char*>(text.data()), "\r\n", &save); line;
             line = strtok_s(nullptr, "\r\n", &save)) {
            char word[16] = {}, a[64] = {}, b[16] = {};
            if (sscanf_s(line, "%15s", word, 16) != 1 || word[0] == '#') {
                continue;
            }
            const std::string w = word;
            if (w == "map") {
                sscanf_s(line, "%*s %63s", a, 64);
                m.name = a;
            } else if (w == "size") {
                if (sscanf_s(line, "%*s %f %d", &m.units, &m.tiles) != 2 ||
                    m.tiles < 8 || m.tiles > kMaxCompostTiles) {
                    m.tiles = 0;  // invalid recipe: ignore its signature rows
                }
            } else if (w == "tint") {
                sscanf_s(line, "%*s %f %f %f", &m.tint[0], &m.tint[1], &m.tint[2]);
            } else if (w == "offset") {
                sscanf_s(line, "%*s %f %f %f", &m.offset[0], &m.offset[1], &m.offset[2]);
            } else if (w == "match") {
                int v = 0;
                sscanf_s(line, "%*s %d", &v);
                m.match = v > 0 ? v : 0;
            } else if (w == "pic") {
                int i = -1;
                if (sscanf_s(line, "%*s %d %63s %15s", &i, a, 64, b, 16) == 3 && i >= 0 && i < 256) {
                    if (m.pics.size() <= static_cast<size_t>(i)) {
                        m.pics.resize(i + 1);
                    }
                    m.pics[i].file = m.dir + std::wstring(a, a + strlen(a));
                }
            } else if (w == "step") {
                // compost.py's recipe (2026-12-08): kind colour mask x0 y0 x1 y1
                // mx0 my0 mx1 my1 cox coy cpx cpy flags offset (uv).
                CompostStep st{0, -1, -1, 0, 0, 0, 0, 0};
                if (sscanf_s(line, "%*s %d %d %d %f %f %f %f %f %f %f %f %f %f %f %f %d %f", &st.kind, &st.colour,
                             &st.mask, &st.x0, &st.y0, &st.x1, &st.y1, &st.mx0, &st.my0, &st.mx1, &st.my1, &st.cox,
                             &st.coy, &st.cpx, &st.cpy, &st.flags, &st.offset) == 17) {
                    m.steps.push_back(st);
                }
            } else if (w == "bg") {
                // Older recipes: every colour repeating once per 256 units.
                CompostStep st{0, -1, -1, 0, 0, m.units, m.units, 0};
                sscanf_s(line, "%*s %d", &st.colour);
                st.mx1 = st.my1 = m.units;
                m.steps.push_back(st);
            } else if (w == "layer") {
                CompostStep st{1, -1, -1, 0, 0, 0, 0, 0};
                int size = 0;
                sscanf_s(line, "%*s %d %d %f %f %f %f %f %d", &st.colour, &st.mask, &st.x0, &st.y0, &st.x1,
                         &st.y1, &st.offset, &size);
                st.offset = size > 0 ? st.offset / size : 0;
                st.mx0 = st.x0;
                st.my0 = st.y0;
                st.mx1 = st.x1;
                st.my1 = st.y1;
                if (st.mask < 0) {
                    st.kind = 3;  // a patch: overwrites its rect
                }
                m.steps.push_back(st);
            } else if (w == "light") {
                CompostStep st{2, -1, -1, 0, 0, m.units, m.units, 0};
                int size = 0;
                sscanf_s(line, "%*s %d %f %d", &st.colour, &st.offset, &size);
                st.offset = size > 0 ? st.offset / size : 0;
                m.steps.push_back(st);
            } else if (w == "pages") {
                char* save2 = nullptr;
                char* tok = strtok_s(line + 5, " \t", &save2);
                for (; tok; tok = strtok_s(nullptr, " \t", &save2)) {
                    m.pages.emplace_back(tok, tok + strlen(tok));
                }
            } else if (w == "sig") {
                int tx = -1, ty = -1, n = 0;
                if (m.tiles < 8 || m.tiles > kMaxCompostTiles ||
                    sscanf_s(line, "%*s %d %d %n", &tx, &ty, &n) < 2 || tx < 0 || ty < 0 ||
                    tx >= m.tiles || ty >= m.tiles) {
                    continue;
                }
                const char* hex = line + n;
                if (strlen(hex) < kSig * 2) {
                    continue;
                }
                const size_t cells = static_cast<size_t>(m.tiles) * m.tiles;
                if (m.sig.empty()) {
                    m.sig.resize(cells);
                    m.sig_mean.resize(cells);
                }
                const size_t cell = static_cast<size_t>(ty) * m.tiles + tx;
                if (cell >= m.sig.size() || cell >= m.sig_mean.size()) {
                    continue;
                }
                auto& sg = m.sig[cell];
                auto& mean = m.sig_mean[cell];
                mean = {0, 0, 0};
                for (int i = 0; i < kSig; ++i) {
                    sg[i] = static_cast<float>(HexByte(hex + i * 2));
                    mean[i % 3] += sg[i] / (kSig / 3);
                }
            }
        }
        // Maps are 8x8..32x32 tiles of 256 units (2048..8192 across, issue
        // #81; eaton01, measured 2026-12-04, is 32x32).
        if (!m.name.empty() && !m.steps.empty() && !m.sig.empty() &&
            m.tiles >= 8 && m.tiles <= kMaxCompostTiles &&
            m.units == static_cast<float>(m.tiles) * 256.0f) {
            Log("hdtex: terrain compositing for %s: %zu pictures, %zu steps\n", m.name.c_str(), m.pics.size(),
                m.steps.size());
            g_compost.push_back(std::move(m));
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void Init() {
    if (g_init) {
        return;
    }
    g_init = true;
    const std::wstring dir = GameDir();
    const std::wstring ini = dir + L"mw4hook.ini";
    g_dump = GetPrivateProfileIntW(L"debug", L"tex_dump", 0, ini.c_str()) != 0;
    g_light_fit = GetPrivateProfileIntW(L"debug", L"light_fit", 0, ini.c_str()) != 0;
    if (GetPrivateProfileIntW(L"graphics", L"hd_textures", 0, ini.c_str()) == 0 && !g_dump) {
        return;
    }
    wchar_t sub[MAX_PATH] = {};
    GetPrivateProfileStringW(L"graphics", L"hd_textures_dir", L"mw4patch-hd-textures", sub, MAX_PATH,
                             ini.c_str());
    g_dir = (wcschr(sub, L':') ? std::wstring(sub) : dir + sub);
    if (!g_dir.empty() && g_dir.back() != L'\\') {
        g_dir += L'\\';
    }
    {
        wchar_t bias[32] = {};
        GetPrivateProfileStringW(L"graphics", L"hd_terrain_lod_bias", L"0", bias, 32, ini.c_str());
        g_terrain_bias = static_cast<float>(_wtof(bias));
    }
    {
        const int aa = GetPrivateProfileIntW(L"graphics", L"antialias", 0, ini.c_str());
        g_antialias = aa >= 2 ? static_cast<unsigned>(aa > 8 ? 8 : aa) : 0;
        if (g_antialias) {
            Log("hdtex: anti-aliasing %ux in missions (with the enhanced look)\n", g_antialias);
        }
    }
    {
        wchar_t nd[MAX_PATH] = {};
        GetPrivateProfileStringW(L"graphics", L"normal_maps_dir", L"mw4patch-hd-normals", nd, MAX_PATH,
                                 ini.c_str());
        g_normal_dir = wcschr(nd, L':') ? std::wstring(nd) : dir + nd;
        if (!g_normal_dir.empty() && g_normal_dir.back() != L'\\') {
            g_normal_dir += L'\\';
        }
    }
    if (GetPrivateProfileIntW(L"graphics", L"hd_textures", 0, ini.c_str()) != 0) {
        g_pilot_portraits = GetPrivateProfileIntW(L"graphics", L"pilot_portraits", 1, ini.c_str()) != 0;
        LoadMenuIcons((g_dir + L"menu-icons.bin").c_str(), g_pilot_portraits);
        LoadIndex();
        if (g_pack) {
            LoadCamo();
            LoadCompost();
            for (size_t i = 0; i < g_compost.size(); ++i) {
                for (const std::wstring& page : g_compost[i].pages) {
                    g_page_map[NameKey(page)] = static_cast<int>(i);
                }
            }
            LoadSigs();
        }
    }
    Log("hdtex: %s, shown %d, on the new look's switch (ctrl+f10)%s\n",
        g_pack ? "pack loaded" : "no pack", mw4fx::Remastered() ? 1 : 0,
        g_dump ? ", dumping" : "");
}

// --- DDS -------------------------------------------------------------------

UINT BlockBytes(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
            return 8;
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return 16;
        default:
            return 0;
    }
}

ID3D11ShaderResourceView* LoadDds(const std::wstring& path, uint64_t* bytes) {
    std::vector<BYTE> data;
    if (!ReadFileAll(path, &data) || data.size() < 148 || memcmp(data.data(), "DDS ", 4) != 0) {
        return nullptr;
    }
    auto u32 = [&](size_t off) { DWORD v; memcpy(&v, &data[off], 4); return v; };
    const UINT height = u32(12), width = u32(16);
    UINT levels = u32(28);
    levels = levels ? levels : 1;
    // DX10 header, or texconv's own BC5 ("BC5U" / "ATI2": the normal maps).
    const bool bc5 = memcmp(&data[84], "BC5U", 4) == 0 || memcmp(&data[84], "ATI2", 4) == 0;
    if ((!bc5 && memcmp(&data[84], "DX10", 4) != 0) || width == 0 || height == 0 ||
        width > kMaxDdsDimension || height > kMaxDdsDimension || levels == 0 || levels > 16) {
        return nullptr;
    }
    const DXGI_FORMAT format = bc5 ? DXGI_FORMAT_BC5_UNORM : static_cast<DXGI_FORMAT>(u32(128));
    const size_t header = bc5 ? 128 : 148;
    const UINT block = BlockBytes(format);
    if (!block && format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        return nullptr;
    }
    std::vector<D3D11_SUBRESOURCE_DATA> init(levels);
    uint64_t off = header;
    UINT w = width, h = height;
    for (UINT i = 0; i < levels; ++i) {
        const uint64_t pitch = block ? ((static_cast<uint64_t>(w) + 3) / 4) * block
                                     : static_cast<uint64_t>(w) * 4;
        const uint64_t rows = block ? (static_cast<uint64_t>(h) + 3) / 4 : h;
        const uint64_t size = pitch * rows;
        if (pitch > 0xFFFFFFFFull || rows > 0xFFFFFFFFull ||
            off + size > data.size() || off + size < off) {
            return nullptr;
        }
        init[i] = {&data[static_cast<size_t>(off)], static_cast<UINT>(pitch), 0};
        off += size;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    ID3D11Device* device = RenderDevice();
    if (!device) {
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = levels;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(device->CreateTexture2D(&desc, init.data(), &tex))) {
        return nullptr;
    }
    ID3D11ShaderResourceView* srv = nullptr;
    HRESULT hr = device->CreateShaderResourceView(tex, nullptr, &srv);
    tex->Release();
    if (FAILED(hr)) {
        return nullptr;
    }
    *bytes = off - header;
    return srv;
}

void WriteDump(uint64_t key, const BYTE* bgra, int w, int h, int bpp) {
    if (g_dumped.count(key) || g_dumped.size() >= 20000) {
        return;
    }
    g_dumped[key] = true;
    const std::wstring dir = GameDir() + L"mw4hook-texdump\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    wchar_t name[64];
    swprintf_s(name, L"%016llx.bmp", static_cast<unsigned long long>(key));
    HANDLE f = CreateFileW((dir + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return;
    }
    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(bi);
    bi.biWidth = w;
    bi.biHeight = -h;
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    const DWORD image = static_cast<DWORD>(w) * h * 4;
    BITMAPFILEHEADER bf{};
    bf.bfType = 0x4D42;
    bf.bfOffBits = sizeof(bf) + sizeof(bi);
    bf.bfSize = bf.bfOffBits + image;
    DWORD put = 0;
    WriteFile(f, &bf, sizeof(bf), &put, nullptr);
    WriteFile(f, &bi, sizeof(bi), &put, nullptr);
    WriteFile(f, bgra, image, &put, nullptr);
    CloseHandle(f);
    Log("hdtex: dump %016llx %dx%d %d bpp\n", static_cast<unsigned long long>(key), w, h, bpp);
}

void Unuse(GpuTexture* t) {
    if (!t->hd) {
        return;
    }
    auto it = g_loaded.find(t->hd_key);
    if (it != g_loaded.end() && --it->second.users <= 0) {
        g_bytes -= it->second.bytes;
        ForgetBound(it->second.srv);
        it->second.srv->Release();
        g_loaded.erase(it);
    }
    t->hd = nullptr;
    if (t->hd_normal) {
        // At most 256 resident maps. Never evict a view borrowed by a texture.
        for (auto& item : g_normals) {
            if (item.second.srv == t->hd_normal) {
                --item.second.users;
                item.second.last_use = ++g_normal_clock;
                break;
            }
        }
        t->hd_normal = nullptr;
    }
    t->hd_file = nullptr;
    t->hd_normal_tried = false;
    t->hd_key = 0;
    t->hd_alpha = false;
    t->hd_skin = false;
    t->hd_terrain = false;
    t->terrain_tile = 0;
    t->hd_page = false;
    t->hd_headlamp = false;
    t->hd_point_projection = false;
    t->fire_sheet = FireSheet::None;
    t->hd_cutout = false;
    t->hd_portrait = false;
    t->hd_gain = 1.0f;
    t->hd_gamma = 1.0f;
}

void Stats() {
    Log("hdtex: %u uploads, %u replaced, %u without a copy, %u failed; %zu copies loaded, %llu MB; "
        "normal maps %zu (%llu MB), terrain pictures %llu MB; lookup %.1f ms in all, %.2f ms worst\n",
        g_uploads, g_hits, g_misses, g_failed, g_loaded.size(), static_cast<unsigned long long>(g_bytes >> 20),
        g_normals.size(), static_cast<unsigned long long>(g_normal_bytes >> 20),
        static_cast<unsigned long long>(g_terrain_pic_bytes >> 20),
        g_upload_ms, g_upload_max_ms);
}

}  // namespace

// Computes both lookup keys (colour and alpha) and the alpha range in one
// pass over the upload (issue #210); the old code walked the image twice.
void ComputeUploadKeys(const BYTE* bgra, int width, int height, int pitch, uint64_t* key,
                       uint64_t* akey, int* amin, int* amax) {
    uint64_t csum = 0, asum = 0, power = 1;
    int lo = 255, hi = 0;
    for (int y = 0; y < height; ++y) {
        const BYTE* p = bgra + static_cast<size_t>(pitch) * y;
        for (int x = 0; x < width; ++x, p += 4) {
            const uint64_t v = (static_cast<uint64_t>(p[2] >> 4) << 8) |
                               (static_cast<uint64_t>(p[1] >> 4) << 4) | (p[0] >> 4);
            csum += v * power;
            const BYTE a = p[3];
            lo = a < lo ? a : lo;
            hi = a > hi ? a : hi;
            asum += static_cast<uint64_t>(a >> 4) * power;
            power *= kK;
        }
    }
    const uint64_t dim = (static_cast<uint64_t>(width) << 32) | static_cast<uint32_t>(height);
    *key = Mix(csum ^ dim);
    *akey = Mix(asum ^ dim ^ 0xA1FA);
    *amin = lo;
    *amax = hi;
}

uint64_t HdKey(const BYTE* bgra, int width, int height, int pitch) {
    uint64_t sum = 0, power = 1;
    for (int y = 0; y < height; ++y) {
        const BYTE* p = bgra + static_cast<size_t>(pitch) * y;
        for (int x = 0; x < width; ++x, p += 4) {
            const uint64_t v = (static_cast<uint64_t>(p[2] >> 4) << 8) |
                               (static_cast<uint64_t>(p[1] >> 4) << 4) | (p[0] >> 4);
            sum += v * power;
            power *= kK;
        }
    }
    return Mix(sum ^ ((static_cast<uint64_t>(width) << 32) | static_cast<uint32_t>(height)));
}

namespace {

// The pack's picture for an upload: the one with this alpha; an opaque one
// only when the upload's alpha is flat (opaque textures come with alpha 255,
// 0 or a little noise) and the key names one opaque picture.
const IndexEntry* Find(uint64_t key, uint64_t akey, bool flat_alpha) {
    auto it = g_index.find(key);
    if (it == g_index.end()) {
        return nullptr;
    }
    const IndexEntry* opaque = nullptr;
    const IndexEntry* legacy = nullptr;  // an index without alpha keys
    int opaque_count = 0;
    for (const IndexEntry& e : it->second) {
        if (e.has_akey) {
            if (e.akey == akey) {
                return &e;
            }
        } else if (!e.alpha) {
            opaque = &e;
            ++opaque_count;
        } else {
            legacy = &e;
        }
    }
    if (opaque && opaque_count == 1 && flat_alpha) {
        return opaque;
    }
    return legacy;
}

uint64_t NameKey(const std::wstring& s) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (wchar_t c : s) {
        h = (h ^ static_cast<uint64_t>(c)) * 0x100000001B3ull;
    }
    return h;
}

// Pack filenames of the five original detail levels of each effects
// sheet. Only specific UV cells emit light (see FireLights in the renderer).
FireSheet IdentifyFireSheet(uint64_t key) {
    static const std::unordered_map<uint64_t, FireSheet> sheets = {
        {NameKey(L"a370ac431d645e62.dds"), FireSheet::Fx3},
        {NameKey(L"eda48aeb610a4d5e.dds"), FireSheet::Fx3},
        {NameKey(L"2d7e4a6779309654.dds"), FireSheet::Fx3},
        {NameKey(L"028180ebf105e8fc.dds"), FireSheet::Fx3},
        {NameKey(L"fa3dd43f17723349.dds"), FireSheet::Fx3},
        {NameKey(L"0b36cc642dd8ea4b.dds"), FireSheet::Fx45},
        {NameKey(L"4cb819fc1569ba15.dds"), FireSheet::Fx45},
        {NameKey(L"b8ff6e3d3a8124ab.dds"), FireSheet::Fx45},
        {NameKey(L"893644aded01d5a7.dds"), FireSheet::Fx45},
        {NameKey(L"a4fc1417e1c9e1a8.dds"), FireSheet::Fx45},
        {NameKey(L"33d4ed2483320ce8.dds"), FireSheet::Fx45},
        {NameKey(L"6675065a89ce1e38.dds"), FireSheet::Fx45},
        {NameKey(L"e5f73a7c5dc826e7.dds"), FireSheet::Fx45},
        {NameKey(L"d8735358282f0bd0.dds"), FireSheet::Fx45},
        {NameKey(L"e9ac02a9eeacc140.dds"), FireSheet::Fx45},
        {NameKey(L"3aa96665b85cdafc.dds"), FireSheet::Blast},
        {NameKey(L"1dcb535c22e33fa3.dds"), FireSheet::Blast},
        {NameKey(L"77344c9e50fcc9d1.dds"), FireSheet::Blast},
        {NameKey(L"4d0a8941c5fd7f2f.dds"), FireSheet::Blast},
        {NameKey(L"256a1c32a7f80615.dds"), FireSheet::Blast},
        {NameKey(L"091ae5ddf629ca0e.dds"), FireSheet::Mushroom},
        {NameKey(L"bd7b30da40c4a9b9.dds"), FireSheet::Mushroom},
        {NameKey(L"d9a99efdd77e65cc.dds"), FireSheet::Mushroom},
        {NameKey(L"320cf90a287bf56d.dds"), FireSheet::Mushroom},
        {NameKey(L"3fa9cb5a0ba1f297.dds"), FireSheet::Mushroom},
    };
    const auto it = sheets.find(key);
    return it == sheets.end() ? FireSheet::None : it->second;
}

// Shares the cached copy |key| with |t|, making it with |make| first.
template <class Make>
bool Attach(GpuTexture* t, uint64_t key, bool alpha, Make make, const wchar_t* what, bool cutout = false,
            bool portrait = false) {
    // The mission HUD uses @pilot.tga outside the menu icon pack.
    if (portrait && !g_pilot_portraits) {
        return false;
    }
    t->hd_portrait = portrait;
    auto it = g_loaded.find(key);
    if (it == g_loaded.end()) {
        if (g_missing.count(key)) {
            return false;  // failed earlier: do not reopen/parse it every upload
        }
        Loaded l;
        g_made = true;
        l.srv = make(&l.bytes);
        if (!l.srv) {
            if (g_missing.size() < 200000) {
                g_missing[key] = true;
            }
            ++g_failed;
            if (g_failed <= 20) {
                Log("hdtex: cannot load %ls\n", what);
            }
            return false;
        }
        l.alpha = alpha;
        l.cutout = cutout;
        g_bytes += l.bytes;
        it = g_loaded.emplace(key, l).first;
    }
    ++it->second.users;
    t->hd = it->second.srv;
    t->hd_key = key;
    static const uint64_t headlamp = NameKey(L"c9249d6f314034a1.dds");
    t->hd_headlamp = key == headlamp;
    static const uint64_t point_projection = NameKey(L"937d89645993ca85.dds");
    t->hd_point_projection = key == point_projection;
    t->fire_sheet = IdentifyFireSheet(key);
    t->hd_alpha = it->second.alpha;
    t->hd_cutout = it->second.cutout;
    return true;
}

// Missing files consume no GPU slots. Evict only unreferenced maps, and
// leave temporary budget failures eligible for a later upload.
ID3D11ShaderResourceView* AcquireNormal(const std::string& key, const std::wstring& stem) {
    auto it = g_normals.find(key);
    if (it == g_normals.end()) {
        if (g_missing_normals.count(key)) return nullptr;
        uint64_t bytes = 0;
        auto* srv = LoadDds(g_normal_dir + stem + L".dds", &bytes);
        if (!srv) {
            if (g_missing_normals.size() >= kMaxNormalLookups) g_missing_normals.clear();
            g_missing_normals.insert(key);
            return nullptr;
        }
        if (bytes > kMaxNormalBytes) {
            srv->Release();
            return nullptr;
        }
        while (g_normals.size() >= kMaxNormalMaps || g_normal_bytes + bytes > kMaxNormalBytes) {
            auto victim = g_normals.end();
            for (auto candidate = g_normals.begin(); candidate != g_normals.end(); ++candidate) {
                if (!candidate->second.users && (victim == g_normals.end() ||
                    candidate->second.last_use < victim->second.last_use)) {
                    victim = candidate;
                }
            }
            if (victim == g_normals.end()) {
                srv->Release();
                return nullptr;
            }
            ForgetBound(victim->second.srv);
            victim->second.srv->Release();
            g_normal_bytes -= victim->second.bytes;
            g_normals.erase(victim);
        }
        it = g_normals.emplace(key, NormalEntry{srv, bytes}).first;
        g_normal_bytes += bytes;
        Log("hdtex: normal map %s loaded\n", key.c_str());
    }
    ++it->second.users;
    it->second.last_use = ++g_normal_clock;
    return it->second.srv;
}

// Normal maps of the 'Mech skins' bases (issue #173): <normal_maps_dir>\
// <family>.dds (tools/hdtextures/skin_normals.py), family = the base's file
// name without its level digit (textures\@amad3.tga -> @amad). Loaded on
// first use and retained while referenced.

ID3D11ShaderResourceView* NormalFor(const std::string& base_name) {
    if (g_normal_dir.empty()) {
        return nullptr;
    }
    std::string family = base_name;
    const size_t slash = family.find_last_of("\\/");
    if (slash != std::string::npos) {
        family = family.substr(slash + 1);
    }
    const size_t dot = family.rfind('.');
    if (dot != std::string::npos) {
        family.resize(dot);
    }
    if (!family.empty() && family.back() >= '0' && family.back() <= '9') {
        family.pop_back();
    }
    for (char& ch : family) {
        ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    }
    return AcquireNormal(family, std::wstring(family.begin(), family.end()));
}

struct PaintedSkin {
    const CamoPicture* base = nullptr;
    const CamoPicture* camo = nullptr;
    double error = 0.0;
    float offset[3] = {0, 0, 0};  // the game's skin minus base + camouflage, per channel (0..255)
};

// Is the upload a skin the game painted (camouflage where the base is
// transparent)? Its texels at the camo.txt points are compared with every
// base where the base is opaque, then with every camouflage where the best
// base is transparent, then the mix at all points. Errors are mean absolute
// differences per channel; the game's 16-bit skins are within about 3.
// Mean of the best-fitting share of point errors (owner, 2026-12-04: the
// player's Mad Cat carries the pilot's insignia, painted into the skin, and
// failed the plain mean; the insignia is put back from the game's skin when
// the skin is painted again, see Paint).
double Trimmed(std::vector<int>& e) {
    if (e.empty()) {
        return 1e9;
    }
    const size_t keep = e.size() * 85 / 100 > 0 ? e.size() * 85 / 100 : e.size();
    std::nth_element(e.begin(), e.begin() + (keep - 1), e.end());
    long sum = 0;
    for (size_t i = 0; i < keep; ++i) {
        sum += e[i];
    }
    return sum / (3.0 * keep);
}

PaintedSkin FindPainted(const BYTE* bgra, int w, int h) {
    constexpr double kLimit = 8.0;
    constexpr int kMinPoints = 24;
    PaintedSkin none;
    const size_t n = g_camo_points.size();
    if (n == 0 || n > kMaxCamoPoints || w != h || w < 16 || w > 512 || (w & (w - 1)) != 0) {
        return none;
    }
    // Level 0 = 512 .. 5 = 16: the smaller skins of distant 'Mechs are
    // painted the same way (issue #84).
    int level = 0;
    for (int s = 512; s > w; s >>= 1) {
        ++level;
    }
    // Reused scratch buffers (the upload thread only): avoids per-upload
    // allocations while scanning every base/camouflage (issue #210).
    static std::vector<int> u, errs, mixes;
    u.resize(n * 3);
    for (size_t i = 0; i < n; ++i) {
        const int x = g_camo_points[i].x >> level;
        const int y = g_camo_points[i].y >> level;
        if (x < 0 || y < 0 || x >= w || y >= w) {
            return none;  // point outside this skin level
        }
        const BYTE* p = bgra + (static_cast<size_t>(y) * w + x) * 4;
        u[i * 3] = p[2];
        u[i * 3 + 1] = p[1];
        u[i * 3 + 2] = p[0];
    }
    auto diff = [&](size_t i, const BYTE* v) {
        return abs(u[i * 3] - v[0]) + abs(u[i * 3 + 1] - v[1]) + abs(u[i * 3 + 2] - v[2]);
    };
    const CamoPicture* base = nullptr;
    double base_e = 1e9, base_second = 1e9;
    for (const CamoPicture& b : g_camo_bases) {
        if (b.level != level || b.size != w || b.point_count != n || b.v.size() < n * 4) {
            continue;
        }
        // A pilot's skins can be uniformly darker or lighter (owner's pilot,
        // 2026-12-04: about 9 levels darker on every channel, same contrast):
        // the fit allows one offset per channel.
        long dsum[3] = {0, 0, 0};
        int dn = 0;
        for (size_t i = 0; i < n; ++i) {
            if (b.v[i * 4 + 3] >= 250) {
                for (int k = 0; k < 3; ++k) {
                    dsum[k] += u[i * 3 + k] - b.v[i * 4 + k];
                }
                ++dn;
            }
        }
        int off[3] = {0, 0, 0};
        for (int k = 0; k < 3 && dn; ++k) {
            const int o = static_cast<int>(dsum[k] / dn);
            off[k] = o < -24 ? -24 : (o > 24 ? 24 : o);
        }
        errs.clear();
        if (errs.capacity() < n) {
            errs.reserve(n);
        }
        for (size_t i = 0; i < n; ++i) {
            if (b.v[i * 4 + 3] >= 250) {
                errs.push_back(abs(u[i * 3] - b.v[i * 4] - off[0]) + abs(u[i * 3 + 1] - b.v[i * 4 + 1] - off[1]) +
                               abs(u[i * 3 + 2] - b.v[i * 4 + 2] - off[2]));
            }
        }
        const double e = errs.size() >= static_cast<size_t>(kMinPoints) ? Trimmed(errs) : 1e9;
        if (e < base_e) {
            base_second = base_e;
            base_e = e;
            base = &b;
        } else if (e < base_second) {
            base_second = e;
        }
    }
    // The base where it is opaque must fit closely and clearly better than any
    // other (with the trimmed mean, loose fits matched terrain tiles to a
    // Sunder skin, 2026-12-04).
    if (!base || base_e > 4.0 || base_second < base_e * 1.5) {
        return none;
    }
    // The camouflage whose mix with the base fits best at every point. (Not
    // only where the base is transparent: the Mad Cat's base is partly
    // transparent almost everywhere, 10 of the 1024 points are fully
    // transparent, and a camouflage fitted on those alone was refused.)
    const CamoPicture* camo = nullptr;
    double camo_e = 1e9;
    float camo_off[3] = {0, 0, 0};
    for (const CamoPicture& c : g_camo_skins) {
        if (c.level != level || c.size != w || c.point_count != n || c.v.size() < n * 3) {
            continue;
        }
        mixes.resize(n * 3);
        long dsum[3] = {0, 0, 0};
        for (size_t i = 0; i < n; ++i) {
            const int a = base->v[i * 4 + 3];
            for (int k = 0; k < 3; ++k) {
                mixes[i * 3 + k] = (c.v[i * 3 + k] * (255 - a) + base->v[i * 4 + k] * a + 127) / 255;
                dsum[k] += u[i * 3 + k] - mixes[i * 3 + k];
            }
        }
        int off[3];
        for (int k = 0; k < 3; ++k) {
            const int o = static_cast<int>(dsum[k] / static_cast<long>(n));
            off[k] = o < -24 ? -24 : (o > 24 ? 24 : o);
        }
        errs.resize(n);
        for (size_t i = 0; i < n; ++i) {
            errs[i] = abs(u[i * 3] - mixes[i * 3] - off[0]) + abs(u[i * 3 + 1] - mixes[i * 3 + 1] - off[1]) +
                      abs(u[i * 3 + 2] - mixes[i * 3 + 2] - off[2]);
        }
        const double e = Trimmed(errs);
        if (e < camo_e) {
            camo_e = e;
            camo = &c;
            for (int k = 0; k < 3; ++k) {
                camo_off[k] = static_cast<float>(off[k]);
            }
        }
    }
    if (!camo || camo_e > kLimit) {
        return none;
    }
    PaintedSkin found{base, camo, camo_e};
    memcpy(found.offset, camo_off, sizeof(camo_off));
    return found;
}

UINT ViewWidth(ID3D11ShaderResourceView* v) {
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    UINT w = 0;
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t)))) {
        D3D11_TEXTURE2D_DESC d;
        t->GetDesc(&d);
        w = d.Width;
        t->Release();
    }
    if (r) {
        r->Release();
    }
    return w;
}

// The painted skin again, from the upscaled base and camouflage.
ID3D11ShaderResourceView* Paint(const PaintedSkin& skin, ID3D11ShaderResourceView* game, UINT game_size,
                                uint64_t* bytes) {
    uint64_t unused = 0;
    ID3D11ShaderResourceView* base = LoadDds(g_dir + skin.base->dds, &unused);
    ID3D11ShaderResourceView* camo = LoadDds(g_dir + skin.camo->dds, &unused);
    ID3D11ShaderResourceView* out = nullptr;
    if (base && camo) {
        const UINT wb = ViewWidth(base), wc = ViewWidth(camo);
        out = ComposeCamo(camo, base, wb > wc ? wb : wc, game, game_size, skin.offset, bytes);
    }
    if (base) {
        base->Release();
    }
    if (camo) {
        camo->Release();
    }
    return out;
}

struct TerrainTile {
    CompostMap* map = nullptr;
    int tx = 0, ty = 0;
    float gain[3] = {1, 1, 1};  // the game's tile against its baked page block
    double error = 0;
    explicit operator bool() const { return map != nullptr; }
};

// Is the upload a terrain tile the game composited? Its 8 x 8 average colours
// against every tile's baked page block, a gain per channel allowed (the
// game's run-time light is a little darker than the bake). Taken only when
// one tile fits clearly best.
TerrainTile FindTerrain(const BYTE* bgra, int w, int h) {
    TerrainTile none;
    // Only the map being played: with no map known (none of its pages
    // replaced yet, or a map without compositing data) the ground stays the
    // game's own rather than matched against every map's tiles.
    if (g_compost.empty() || g_active_map < 0 || w != h || (w != 128 && w != 256)) {
        return none;
    }
    std::array<float, kSig> u{};
    float um[3] = {0, 0, 0};
    const int cell = w / 8;
    for (int y = 0; y < w; ++y) {
        const BYTE* row = bgra + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            const int i = ((y / cell) * 8 + x / cell) * 3;
            u[i] += row[x * 4 + 2];
            u[i + 1] += row[x * 4 + 1];
            u[i + 2] += row[x * 4];
        }
    }
    const float area = static_cast<float>(cell * cell);
    for (int i = 0; i < kSig; ++i) {
        u[i] /= area;
        um[i % 3] += u[i] / (kSig / 3);
    }
    // The map of the last tile found first: when it fits clearly the
    // other maps are not searched (each map is 1024 signatures; issue #81
    // brings every map into the pack).
    static CompostMap* last = nullptr;
    // The last tile recognised: look-alike tiles (a uniform arena floor,
    // gladiatorpit2terrain) are told apart by nearness to it, as the game
    // composites the tiles around the camera.
    static int last_tx = -1, last_ty = -1;
    struct Cand {
        CompostMap* map;
        int k;
        double e;
        float g[3];
    };
    std::vector<Cand> cands;
    TerrainTile best;
    double best_e = 1e9, second_e = 1e9;
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1) {
            if (best.map && best_e <= 6.0 && second_e >= best_e * 1.5) {
                break;
            }
            best = TerrainTile();
            best_e = second_e = 1e9;
            cands.clear();
        }
        for (CompostMap& m : g_compost) {
            if (g_active_map >= 0 && &m != &g_compost[g_active_map]) {
                continue;  // the map being played only
            }
            if (pass == 0 && &m != last) {
                continue;
            }
            for (size_t k = 0; k < m.sig.size(); ++k) {
                const auto& sg = m.sig[k];
                float g[3];
                for (int c = 0; c < 3; ++c) {
                    g[c] = m.sig_mean[k][c] > 1 ? um[c] / m.sig_mean[k][c] : 1;
                }
                double e = 0;
                for (int i = 0; i < kSig; ++i) {
                    e += fabs(u[i] - sg[i] * g[i % 3]);
                }
                e /= kSig;
                if (e <= 6.0) {
                    Cand c{&m, static_cast<int>(k), e, {g[0], g[1], g[2]}};
                    cands.push_back(c);
                }
                if (e < best_e) {
                    second_e = best_e;
                    best_e = e;
                    best.map = &m;
                    best.tx = static_cast<int>(k % m.tiles);
                    best.ty = static_cast<int>(k / m.tiles);
                    memcpy(best.gain, g, sizeof(g));
                } else if (e < second_e) {
                    second_e = e;
                }
            }
        }
    }
    if (!best.map || best_e > 6.0) {
        return none;
    }
    if (second_e < best_e * 1.5 && last_tx >= 0 && best.map == last) {
        // Ambiguous (look-alike tiles, their signatures within 1.5 / 255 of
        // the best): the one nearest the last tile recognised, within eight
        // tiles; else the best (look-alikes hold near the same picture).
        const Cand* pick = nullptr;
        int pick_d = 1 << 30;
        for (const Cand& c : cands) {
            if (c.map != best.map || c.e > best_e + 1.5) {
                continue;
            }
            const int dx = c.k % c.map->tiles - last_tx, dy = c.k / c.map->tiles - last_ty;
            const int d = dx * dx + dy * dy;
            if (d < pick_d) {
                pick_d = d;
                pick = &c;
            }
        }
        if (pick && pick_d <= 64) {
            best.tx = pick->k % pick->map->tiles;
            best.ty = pick->k / pick->map->tiles;
            memcpy(best.gain, pick->g, sizeof(best.gain));
            best_e = pick->e;
        }
    }
    last = best.map;
    last_tx = best.tx;
    last_ty = best.ty;
    best.error = best_e;
    return best;
}

ID3D11ShaderResourceView* MakeTerrain(const TerrainTile& tt, UINT size, uint64_t* bytes, const BYTE* game,
                                      int game_w) {
    CompostMap& m = *tt.map;
    for (CompostPic& p : m.pics) {
        if (!p.tried && !p.file.empty()) {
            p.tried = true;
            if (g_terrain_pic_bytes >= kMaxTerrainPicBytes || m.pics.size() > kMaxTerrainPics) {
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    Log("hdtex: terrain picture budget (%llu MB) reached; skipping further pictures\n",
                        static_cast<unsigned long long>(kMaxTerrainPicBytes >> 20));
                }
                continue;
            }
            uint64_t pic_bytes = 0;
            p.srv = LoadDds(p.file, &pic_bytes);
            if (p.srv) {
                p.bytes = pic_bytes;
                g_terrain_pic_bytes += pic_bytes;
            } else {
                Log("hdtex: cannot load %ls\n", p.file.c_str());
            }
        }
    }
    auto view = [&](int i) { return i >= 0 && static_cast<size_t>(i) < m.pics.size() ? m.pics[i].srv : nullptr; };
    std::vector<CompostDraw> draws;
    draws.reserve(m.steps.size());
    for (const CompostStep& st : m.steps) {
        CompostDraw d{};
        d.colour = view(st.colour);
        d.mask = view(st.mask);
        d.kind = st.kind;
        d.x0 = st.x0;
        d.y0 = st.y0;
        d.x1 = st.x1;
        d.y1 = st.y1;
        d.offset = st.offset;
        d.mx0 = st.mx0;
        d.my0 = st.my0;
        d.mx1 = st.mx1 > st.mx0 ? st.mx1 : st.mx0 + 1;
        d.my1 = st.my1 > st.my0 ? st.my1 : st.my0 + 1;
        d.cox = st.cox;
        d.coy = st.coy;
        d.cpx = st.cpx;
        d.cpy = st.cpy;
        d.flags = st.flags;
        for (int c = 0; c < 3; ++c) {
            d.tint[c] = m.tint[c] * tt.gain[c];
        }
        if (!d.colour || (st.kind == 1 && !d.mask)) {
            // A layer whose mask did not load is left out; pieces and
            // pictures have none (ComposeTerrain binds the white texture).
            continue;
        }
        draws.push_back(d);
    }
    if (m.offset[0] > 0 || m.offset[1] > 0 || m.offset[2] > 0) {
        // The bake's ambient term, scaled like the tint by the tile's gain.
        CompostDraw d{};
        d.colour = nullptr;  // ComposeTerrain binds its white texture
        d.kind = 6;
        d.x0 = d.y0 = 0;
        d.x1 = d.y1 = m.units;
        d.mx1 = d.my1 = m.units;
        for (int c = 0; c < 3; ++c) {
            d.tint[c] = m.offset[c] * tt.gain[c];
        }
        draws.push_back(d);
    }
    const float tu = m.units / m.tiles;
    unsigned long long b = 0;
    ID3D11ShaderResourceView* srv =
        ComposeTerrain(draws.data(), draws.size(), tt.tx * tu, tt.ty * tu, tu, size, &b,
                       m.match ? game : nullptr, game_w, 64 * m.match);
    *bytes = b;
    return srv;
}

struct SigMatch {
    const SigEntry* entry = nullptr;
    float gain = 1.0f, gamma = 1.0f;
    double error = 0;
};

// 255 * gain * (v / 255) ^ gamma for every 8-bit v.
void ToneTable(float gain, float gamma, float* out) {
    for (int v = 0; v < 256; ++v) {
        out[v] = static_cast<float>(255.0 * gain * pow(v / 255.0, gamma));
    }
}

// Mean absolute difference of the upload's cells and a picture's through a
// tone table, over the cells both have; -1 when they share too few.
double SigError(const SigEntry& e, const float* u, uint64_t m, const float* table) {
    double err = 0;
    int n = 0;
    for (int c = 0; c < kSigCells; ++c) {
        if (m >> c & 1) {
            for (int k = 0; k < 3; ++k) {
                err += fabs(u[c * 3 + k] - table[e.v[c * 3 + k]]);
            }
            n += 3;
        }
    }
    return n < 24 ? -1.0 : err / n;
}

// The upload's 8 x 8 signature against the pack's pictures of its size (and
// alpha key, alpha being uploaded unchanged): a gain and gamma fitted per
// candidate (the session's once known), taken only when one fits clearly.
// Tables keep it cheap: a few preset tones screen the candidates before the
// fit (about a millisecond for the largest size group).
SigMatch FindBySignature(const BYTE* bgra, int w, int h, uint64_t akey, bool flat) {
    SigMatch none;
    auto it = g_sigs_by_size.find((static_cast<uint64_t>(w) << 16) | static_cast<uint64_t>(h));
    if (it == g_sigs_by_size.end() || w < 32 || h < 32) {
        return none;
    }
    static float presets[5][256];
    static float lnv[256];
    static bool tables = false;
    if (!tables) {
        tables = true;
        const float gammas[5] = {0.85f, 0.95f, 1.05f, 1.15f, 1.25f};
        for (int i = 0; i < 5; ++i) {
            ToneTable(1.0f, gammas[i], presets[i]);
        }
        for (int v = 0; v < 256; ++v) {
            lnv[v] = v ? static_cast<float>(log(v / 255.0)) : -10.0f;
        }
    }
    static float session[256];
    static bool session_ready = false;
    if (g_tone.known && !session_ready) {
        ToneTable(g_tone.gain, g_tone.gamma, session);
        session_ready = true;
    }

    double sum[kSigCells * 3] = {};
    double cnt[kSigCells] = {};
    for (int y = 0; y < h; ++y) {
        const BYTE* row = bgra + static_cast<size_t>(y) * w * 4;
        const int cy = y * 8 / h;
        for (int x = 0; x < w; ++x) {
            const BYTE* p = row + x * 4;
            if (!flat && p[3] == 0) {
                continue;
            }
            const int c = cy * 8 + x * 8 / w;
            sum[c * 3] += p[2];
            sum[c * 3 + 1] += p[1];
            sum[c * 3 + 2] += p[0];
            cnt[c] += 1;
        }
    }
    float u[kSigCells * 3] = {};
    float lu[kSigCells * 3] = {};
    uint64_t umask = 0;
    for (int c = 0; c < kSigCells; ++c) {
        if (cnt[c] > 0) {
            umask |= 1ull << c;
            for (int k = 0; k < 3; ++k) {
                u[c * 3 + k] = static_cast<float>(sum[c * 3 + k] / cnt[c]);
                lu[c * 3 + k] = u[c * 3 + k] >= 6 ? static_cast<float>(log(u[c * 3 + k] / 255.0)) : 0.0f;
            }
        }
    }

    SigMatch best;
    double best_e = 1e9, second_e = 1e9;
    for (int idx : it->second) {
        const SigEntry& e = g_sigs[idx];
        if (flat ? e.has_akey : (!e.has_akey || e.akey != akey)) {
            continue;
        }
        const uint64_t m = umask & e.mask;
        double err;
        float gain = 1.0f, gamma = 1.0f;
        if (session_ready) {
            err = SigError(e, u, m, session);
            gain = g_tone.gain;
            gamma = g_tone.gamma;
        } else {
            double screen = 1e9;
            for (const float* t : presets) {
                const double pe = SigError(e, u, m, t);
                screen = pe >= 0 && pe < screen ? pe : screen;
            }
            if (screen > 16.0) {
                continue;
            }
            // ln y = ln gain + gamma ln x, least squares over the brighter cells
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            int n = 0;
            for (int c = 0; c < kSigCells; ++c) {
                if (!(m >> c & 1)) {
                    continue;
                }
                for (int k = 0; k < 3; ++k) {
                    const int x = e.v[c * 3 + k];
                    if (x < 12 || u[c * 3 + k] < 6) {
                        continue;
                    }
                    sx += lnv[x];
                    sy += lu[c * 3 + k];
                    sxx += static_cast<double>(lnv[x]) * lnv[x];
                    sxy += static_cast<double>(lnv[x]) * lu[c * 3 + k];
                    ++n;
                }
            }
            if (n >= 12) {
                const double var = sxx - sx * sx / n;
                double g = var > 0.05 ? (sxy - sx * sy / n) / var : 1.0;
                g = g < 0.75 ? 0.75 : (g > 1.35 ? 1.35 : g);
                double a = exp((sy - g * sx) / n);
                a = a < 0.75 ? 0.75 : (a > 1.3 ? 1.3 : a);
                gain = static_cast<float>(a);
                gamma = static_cast<float>(g);
            }
            float table[256];
            ToneTable(gain, gamma, table);
            err = SigError(e, u, m, table);
        }
        if (err < 0) {
            continue;
        }
        if (err < best_e) {
            second_e = best_e;
            best_e = err;
            best.entry = &e;
            best.gain = gain;
            best.gamma = gamma;
        } else if (err < second_e) {
            second_e = err;
        }
    }
    if (!best.entry) {
        return none;
    }
    // Alpha keys pick out the picture almost alone; colours alone need a
    // close fit and a clear margin.
    const bool ok = flat ? (best_e <= (g_tone.known ? 4.0 : 2.5) && second_e >= best_e * 2.0)
                         : (best_e <= 8.0 && second_e >= best_e * 1.5);
    if (!ok) {
        return none;
    }
    best.error = best_e;
    if (!g_tone.known && !flat && best_e <= 4.0) {
        g_tone.gains.push_back(best.gain);
        g_tone.gammas.push_back(best.gamma);
        if (g_tone.gains.size() >= 5) {
            std::vector<float> a = g_tone.gains, g = g_tone.gammas;
            std::nth_element(a.begin(), a.begin() + a.size() / 2, a.end());
            std::nth_element(g.begin(), g.begin() + g.size() / 2, g.end());
            g_tone.gain = a[a.size() / 2];
            g_tone.gamma = g[g.size() / 2];
            g_tone.known = true;
            Log("hdtex: the game's texture tone this session: gain %.3f, gamma %.3f\n", g_tone.gain, g_tone.gamma);
        }
    }
    return best;
}

}  // namespace

namespace {
void OnUploadImpl(GpuTexture* t, UINT level, const RECT& rect, const BYTE* bgra, int bpp);
}  // namespace

void OnUpload(GpuTexture* t, UINT level, const RECT& rect, const BYTE* bgra, int bpp) {
    LARGE_INTEGER a, b, f;
    QueryPerformanceCounter(&a);
    OnUploadImpl(t, level, rect, bgra, bpp);
    QueryPerformanceCounter(&b);
    QueryPerformanceFrequency(&f);
    const double ms = static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
    g_upload_ms += ms;
    if (ms > g_upload_max_ms) {
        g_upload_max_ms = ms;
    }
    static int slow = 0;
    if (ms > 8.0 && slow < 60) {
        ++slow;
        Log("hdtex: slow upload %.1f ms: %ldx%ld, %s%s\n", ms, rect.right - rect.left, rect.bottom - rect.top,
            g_upload_path, g_made ? ", copy made" : "");
    }
    g_upload_path = "";
    g_made = false;
}

namespace {
void OnUploadImpl(GpuTexture* t, UINT level, const RECT& rect, const BYTE* bgra, int bpp) {
    Init();
    if (!g_pack && !g_dump) {
        return;
    }
    const int w = rect.right - rect.left;
    const int h = rect.bottom - rect.top;
    if (Traced(t)) {
        // [debug] tex_dump: what replaces the 'Mech shadow mask's picture.
        static int n = 0;
        if (n < 6) {
            ++n;
            Log("trace: upload into the shadow mask: level %u, rect %ld,%ld %dx%d of %ux%u, %d bpp, key %016llx\n",
                level, rect.left, rect.top, w, h, t->width, t->height, bpp,
                static_cast<unsigned long long>(HdKey(bgra, w, h, w * 4)));
            WriteDump(0x5AD0000000000000ull | (static_cast<uint64_t>(level) << 8) | n, bgra, w, h, bpp);
        }
    }
    if (level != 0) {
        return;  // the copy has its own mips
    }
    if (rect.left != 0 || rect.top != 0 || w != static_cast<int>(t->width) ||
        h != static_cast<int>(t->height)) {
        if (g_dump) {
            static std::unordered_map<uint64_t, bool> seen;
            const uint64_t k = (static_cast<uint64_t>(w) << 48) | (static_cast<uint64_t>(h) << 32) |
                               (t->width << 16) | t->height;
            if (!seen.count(k)) {
                seen[k] = true;
                Log("hdtex: partial upload %dx%d into %ux%u\n", w, h, t->width, t->height);
            }
        }
        Unuse(t);  // part of the picture changed: it is no longer the file's
        return;
    }
    ++g_uploads;
    uint64_t key = 0, akey = 0;
    int amin = 255, amax = 0;
    ComputeUploadKeys(bgra, w, h, w * 4, &key, &akey, &amin, &amax);
    if (amax == 0) {
        // Wholly transparent (2026-12-09: a blank 32 x 32 cursor slot the
        // mission menu draws; black with alpha 0, its colour signature
        // matched an opaque black picture of the pack and drew a black box
        // round the cursor). Nothing to upscale: never replaced.
        Unuse(t);
        ++g_misses;
        return;
    }
    const IndexEntry* found = g_pack ? Find(key, akey, amax - amin <= 3) : nullptr;
    // A composited terrain tile is opaque and is no picture of the pack. The
    // pack's pictures (its terrain pages, trees) come here when their key
    // misses (a pilot's changed tone, 2026-12-08): the signature search runs
    // first and its answer is kept for the signature path below; without it
    // a 256 px page was taken for a tile (its 4 x 4 tiles drawn as one,
    // stretched) and trees for ground (opaque blocks).
    bool pack_picture = false;
    const bool opaque = amax - amin <= 3 && amax >= 250;
    if (!found && g_pack && opaque && !g_sigs.empty() && (w == 128 || w == 256) && w == h) {
        const uint64_t seen_key = key ^ (akey * 0x9E3779B97F4A7C15ull);
        auto seen = g_sig_seen.find(seen_key);
        if (seen == g_sig_seen.end()) {
            const SigMatch sm0 = FindBySignature(bgra, w, h, akey, true);
            if (g_sig_seen.size() < 200000) {
                g_sig_seen[seen_key] = sm0.entry ? static_cast<int>(sm0.entry - g_sigs.data()) : -1;
            }
            pack_picture = sm0.entry != nullptr;
        } else {
            pack_picture = seen->second >= 0;
        }
    }
    const TerrainTile tt = found || !g_pack || !opaque || pack_picture ? TerrainTile() : FindTerrain(bgra, w, h);
    // A surface the game keeps rewriting with pictures not in the pack (its
    // composited terrain tiles, labels) is not searched again while the
    // rewrites keep coming: the skin and signature searches cost about a
    // millisecond each (issue #69, hitches on Tharkad).
    const bool busy = t->sig_tries >= 8 && GetTickCount() - t->sig_last <= 2000;
    const PaintedSkin skin = found || tt || !g_pack || busy ? PaintedSkin() : FindPainted(bgra, w, h);
    g_upload_path = found ? "pack file" : skin.base ? "painted skin" : tt ? "terrain tile" : "searched";
    if (found) {
        const uint64_t file_key = NameKey(found->file);
        NoteMapPage(file_key);
        t->hd_portrait = found->has_akey && found->akey == kPilotAlphaKey;
        if (t->hd && t->hd_key == file_key) {
            return;
        }
        Unuse(t);
        if (!Attach(t, file_key, found->alpha,
                    [&](uint64_t* bytes) { return LoadDds(g_dir + found->file, bytes); },
                    found->file.c_str(), found->cutout,
                    found->has_akey && found->akey == kPilotAlphaKey)) {
            return;
        }
        t->hd_file = found->file.c_str();  // the index keeps the string
        t->hd_page = g_page_map.count(file_key) != 0;
        ++g_hits;
        if (g_dump && !g_dumped.count(key)) {
            g_dumped[key] = true;
            Log("hdtex: hit %016llx %dx%d %d bpp %ls\n", static_cast<unsigned long long>(key), w, h,
                bpp, found->file.c_str());
        }
    } else if (skin.base) {
        // Keyed by the upload too: the same base and camouflage carry
        // different insignia on different 'Mechs.
        wchar_t up[24];
        swprintf_s(up, L"+%016llx", static_cast<unsigned long long>(key));
        const std::wstring both = skin.base->dds + L"+" + skin.camo->dds + up;
        const uint64_t file_key = NameKey(both);
        if (t->hd && t->hd_key == file_key) {
            if (!t->hd_normal) {
                t->hd_normal = NormalFor(skin.base->name);
            }
            return;
        }
        Unuse(t);
        if (!Attach(t, file_key, false, [&](uint64_t* bytes) { return Paint(skin, t->srv, t->width, bytes); },
                    both.c_str())) {
            return;
        }
        t->hd_skin = true;
        t->hd_normal = NormalFor(skin.base->name);
        ++g_hits;
        if (!g_dumped.count(file_key)) {
            g_dumped[file_key] = true;
            Log("hdtex: painted skin %s + %s (%dx%d, error %.1f, offset %.0f %.0f %.0f)\n",
                skin.base->name.c_str(), skin.camo->name.c_str(), w, h, skin.error, skin.offset[0],
                skin.offset[1], skin.offset[2]);
        }
    } else if (tt) {
        wchar_t name[128];
        swprintf_s(name, L"compost|%hs|%d|%d|%d", tt.map->name.c_str(), tt.tx, tt.ty, w);
        const uint64_t file_key = NameKey(name);
        if (t->hd && t->hd_key == file_key) {
            return;
        }
        Unuse(t);
        const UINT size = static_cast<UINT>(w) * 4;
        if (!Attach(t, file_key, false, [&](uint64_t* bytes) { return MakeTerrain(tt, size, bytes, bgra, w); }, name)) {
            return;
        }
        t->hd_terrain = true;
        t->terrain_tile = 1 + tt.tx + tt.ty * tt.map->tiles;
        ++g_hits;
        // The first 40 tiles of each map (2026-12-10: per session, the first
        // map played used them all and the next showed none).
        static int logged = 0;
        static const CompostMap* logged_map = nullptr;
        if (tt.map != logged_map) {
            logged_map = tt.map;
            logged = 0;
        }
        if (logged < 40 || g_dump) {
            ++logged;
            Log("hdtex: terrain tile %s %d,%d (%dx%d -> %u, error %.1f)\n", tt.map->name.c_str(), tt.tx, tt.ty, w,
                h, size, tt.error);
        }
        if (g_dump) {
            // [debug] tex_dump: the game's own composited tile, to check the
            // rebuild against it (tools/hdtextures/compost_verify.py):
            // 7e<map index><tx><ty><size>.bmp, logged with its tile.
            const uint64_t dump_key = 0x7E00000000000000ull |
                                  (static_cast<uint64_t>(tt.map - g_compost.data()) << 40) |
                                  (static_cast<uint64_t>(tt.tx) << 28) | (static_cast<uint64_t>(tt.ty) << 16) |
                                  static_cast<uint64_t>(w);
            Log("hdtex: tile dump %016llx = %s %d,%d %dx%d gain %.3f %.3f %.3f\n",
                static_cast<unsigned long long>(dump_key), tt.map->name.c_str(), tt.tx, tt.ty, w, h, tt.gain[0],
                tt.gain[1], tt.gain[2]);
            WriteDump(dump_key, bgra, w, h, bpp);
        }
    } else if (!g_sigs.empty()) {
        // The exact key missed: by signature (the game changed the tone).
        const uint64_t seen_key = key ^ (akey * 0x9E3779B97F4A7C15ull);
        auto seen = g_sig_seen.find(seen_key);
        SigMatch sm;
        // A surface rewritten again and again with pictures not in the pack
        // (labels, the insignia) is skipped while the rewrites keep coming.
        const DWORD now = GetTickCount();
        if (now - t->sig_last > 2000) {
            t->sig_tries = 0;
        }
        if (seen == g_sig_seen.end() && t->sig_tries < 8) {
            sm = FindBySignature(bgra, w, h, akey, amax - amin <= 3);
            t->sig_tries = sm.entry ? 0 : t->sig_tries + 1;
            t->sig_last = now;
            if (g_sig_seen.size() < 200000) {
                g_sig_seen[seen_key] = sm.entry ? static_cast<int>(sm.entry - g_sigs.data()) : -1;
            }
            if (sm.entry) {
                static int logged = 0;
                if (logged < 60 || g_dump) {
                    ++logged;
                    Log("hdtex: by signature %ls (%dx%d, error %.1f, gain %.3f, gamma %.3f)\n", sm.entry->file.c_str(), w,
                        h, sm.error, sm.gain, sm.gamma);
                }
            }
        } else if (seen != g_sig_seen.end() && seen->second >= 0) {
            sm.entry = &g_sigs[seen->second];
            sm.gain = g_tone.known ? g_tone.gain : 1.0f;
            sm.gamma = g_tone.known ? g_tone.gamma : 1.0f;
        }
        if (sm.entry && g_map_by_name) {
            // Another map's baked page for this map's upload: a look-alike
            // (plain ground matches plain ground), not this map's picture.
            auto page = g_page_map.find(NameKey(sm.entry->file));
            if (page != g_page_map.end() && page->second != g_active_map) {
                static int refused = 0;
                if (refused++ < 20) {
                    Log("hdtex: %ls refused (a page of %s; playing %s)\n", sm.entry->file.c_str(),
                        g_compost[page->second].name.c_str(), g_map_name.c_str());
                }
                sm.entry = nullptr;
            }
        }
        if (sm.entry) {
            const uint64_t file_key = NameKey(sm.entry->file);
            NoteMapPage(file_key);
            t->hd_portrait = sm.entry->has_akey && sm.entry->akey == kPilotAlphaKey;
            if (!(t->hd && t->hd_key == file_key)) {
                Unuse(t);
                const std::wstring& file = sm.entry->file;
                if (Attach(t, file_key, sm.entry->kind != 'o', [&](uint64_t* bytes) { return LoadDds(g_dir + file, bytes); },
                           file.c_str(), sm.entry->kind == 'c',
                           sm.entry->has_akey && sm.entry->akey == kPilotAlphaKey)) {
                    t->hd_gain = sm.gain;
                    t->hd_page = g_page_map.count(file_key) != 0;
                    t->hd_gamma = sm.gamma;
                    ++g_hits;
                }
            }
            return;
        }
        Unuse(t);
        ++g_misses;
        if (g_dump && w >= 16 && h >= 16) {
            WriteDump(key, bgra, w, h, bpp);
        }
    } else {
        Unuse(t);
        ++g_misses;
        if (g_dump && w >= 16 && h >= 16) {
            WriteDump(key, bgra, w, h, bpp);
        }
    }
    if (g_uploads % 1000 == 0) {
        Stats();
    }
}
}  // namespace

void OnChanged(GpuTexture* t, UINT level) {
    Init();
    if (g_dump) {
        static std::unordered_map<uint64_t, unsigned> seen;
        const uint64_t k = (static_cast<uint64_t>(level) << 40) | (t->width << 16) | t->height;
        const unsigned n = ++seen[k];
        if (n == 1) {
            Log("hdtex: texture written directly (lock or fill), level %u of %ux%u\n", level, t->width,
                t->height);
        }
        // A few snapshots of the picture.
        if (level == 0 && (n == 1 || n == 30 || n == 300 || n == 3000)) {
            std::vector<BYTE> px(static_cast<size_t>(t->width) * t->height * 4);
            if (mw4d3d11::ReadBgra(t, px.data(), t->width * 4)) {
                // Named d1ec + width + height + count (hex) among the dumps.
                const uint64_t name = 0xD1EC000000000000ull | (static_cast<uint64_t>(t->width & 0xFFF) << 36) |
                                      (static_cast<uint64_t>(t->height & 0xFFF) << 24) | n;
                WriteDump(name, px.data(), t->width, t->height, 32);
            }
            Log("hdtex: direct write %u to %ux%u\n", n, t->width, t->height);
        }
    }
    if (Traced(t)) {
        Log("trace: shadow mask written directly, level %u\n", level);
    }
    if (level == 0 && t->hd) {
        Unuse(t);
    }
}

void OnRelease(GpuTexture* t) {
    if (Traced(t)) {
        Log("trace: shadow mask texture released\n");
    }
    Unuse(t);
}

bool Enhanced() { return g_pack && mw4fx::Remastered(); }

bool PackLoaded() {
    Init();
    return g_pack;
}

void LogSelection() {
    Log("hdtex: %s textures\n", mw4fx::Remastered() ? "upscaled" : "original");
    Stats();
}

void WantNormal(GpuTexture* t) {
    t->hd_normal_tried = true;
    if (!t->hd_file || g_normal_dir.empty()) {
        return;
    }
    std::wstring stem = t->hd_file;
    const size_t dot = stem.rfind(L'.');
    if (dot != std::wstring::npos) {
        stem.resize(dot);
    }
    const std::string key = "file:" + std::string(stem.begin(), stem.end());
    t->hd_normal = AcquireNormal(key, stem);
    if (!t->hd_normal) {
        Log("hdtex: lit without a normal map: %ls (%ux%u)\n", t->hd_file, t->width, t->height);
    }
}

bool Tracing() { return g_dump; }

float TerrainLodBias() { return g_terrain_bias; }

unsigned Antialias() { return mw4fx::Remastered() ? g_antialias : 0; }

bool LightFit() { return g_light_fit; }

void Snapshot(GpuTexture* t, unsigned tag) {
    std::vector<BYTE> px(static_cast<size_t>(t->width) * t->height * 4);
    if (mw4d3d11::ReadBgra(t, px.data(), t->width * 4)) {
        WriteDump(0x5BA9000000000000ull | tag, px.data(), t->width, t->height, 32);
    }
}

bool Traced(const GpuTexture* t) {
    static const uint64_t shadow = NameKey(L"feb9a9c1809b7a19.dds");  // textures\shadowmask.tga
    return g_dump && t->hd && t->hd_key == shadow;
}

ID3D11ShaderResourceView* Pick(const GpuTexture* t, bool* hd) {
    *hd = mw4fx::Remastered() && t->hd;
    return *hd ? t->hd : t->srv;
}

// The map being loaded, from the game's own files (the dinput proxy's
// archive member hook: textures\composttexture\<map>.index.tcf, <map>.fgd).
// A map without a compositing build keeps the game's own near ground.
void SetTerrainMap(const char* name) {
    std::string n = name ? name : "";
    for (char& c : n) {
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }
    if (n.empty() || (g_map_by_name && n == g_map_name)) {
        return;
    }
    int found = -1;
    for (size_t i = 0; i < g_compost.size(); ++i) {
        if (g_compost[i].name == n) {
            found = static_cast<int>(i);
        }
    }
    g_map_by_name = true;
    g_map_name = n;
    g_active_map = found;
    ReleaseCompostPicsExcept(found);
    Log("hdtex: map %s (from the game's map files)%s\n", n.c_str(),
        found < 0 ? ", no compositing build: the game's own near ground" : "");
}

}  // namespace mw4hdtex

extern "C" void WINAPI Mw4TerrainMap(const char* name) {
    mw4hdtex::SetTerrainMap(name);
}

