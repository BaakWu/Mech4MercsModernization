// Upscaled textures (issue #69) on the Direct3D 11 backend.
//
// [graphics] hd_textures=1 loads <game>\<hd_textures_dir>\index.txt (built by
// tools/hdtextures/build.py). When the game uploads a texture (the Blt from a
// system-memory texture into a video-memory one), level 0 is identified by
// HdKey and, when the pack has a copy, that copy (a BC7 .dds with its own mip
// chain) is loaded once and drawn instead. The game's own texture is still
// uploaded and kept, so the hotkey ([graphics] hd_textures_key, default
// Ctrl+F11) switches between the two at once: the game's texture
// coordinates are 0..1, so the larger copy draws in the same place.
//
// [debug] tex_dump=1 writes each uploaded texture the pack does not have to
// mw4hook-texdump\<key>.bmp (and logs its size and format), to check the
// lookup keys against the extracted textures.
#include <windows.h>

#include <cstdint>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "d3d11_backend.h"

namespace mw4hdtex {

using mw4ddraw::Log;
using namespace mw4d3d11;

namespace {

constexpr uint64_t kK = 0x9E3779B97F4A7C15ull;

struct IndexEntry {
    std::wstring file;
    bool alpha;
    bool has_akey;  // index lines "<key> <file> a <alpha key>"
    uint64_t akey;
};

// Painted 'Mech skins (camo.txt, tools/hdtextures/build.py write_camo).
struct CamoPicture {
    int level;  // 0: 512, 1: 256
    int size;
    std::wstring dds;  // the upscaled level-0 picture
    std::string name;
    std::vector<BYTE> v;  // per point: r g b a (base) or r g b (camouflage)
};
std::vector<POINT> g_camo_points;
std::vector<CamoPicture> g_camo_bases, g_camo_skins;

struct Loaded {
    ID3D11ShaderResourceView* srv = nullptr;
    int users = 0;
    uint64_t bytes = 0;
    bool alpha = false;
};

bool g_init = false;
bool g_pack = false;    // index loaded
bool g_shown = true;    // HD copies drawn (the hotkey flips it)
bool g_dump = false;
bool g_automation = false;
std::wstring g_dir;
std::unordered_map<uint64_t, std::vector<IndexEntry>> g_index;
std::unordered_map<uint64_t, Loaded> g_loaded;
std::unordered_map<uint64_t, bool> g_dumped;
UINT g_vk = VK_F11;
bool g_need_ctrl = true;
bool g_key_down = false;
DWORD g_badge_until = 0;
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
                const bool alpha = name_end + 1 < eol && name_end[1] == 'a';
                IndexEntry e{std::wstring(file.begin(), file.end()), alpha, false, 0};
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
            g_camo_points.clear();
            const char* q = line.c_str() + 7;
            while (*q) {
                char* after = nullptr;
                const long x = strtol(q, &after, 10);
                if (!after || *after != ',') {
                    break;
                }
                const long y = strtol(after + 1, &after, 10);
                g_camo_points.push_back({x, y});
                q = after;
                while (*q == ' ') {
                    ++q;
                }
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
        if (count != g_camo_points.size() * stride || (c.level != 0 && c.level != 1)) {
            continue;
        }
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

void Init() {
    if (g_init) {
        return;
    }
    g_init = true;
    const std::wstring dir = GameDir();
    const std::wstring ini = dir + L"mw4hook.ini";
    g_dump = GetPrivateProfileIntW(L"debug", L"tex_dump", 0, ini.c_str()) != 0;
    g_automation = GetPrivateProfileIntW(L"debug", L"automation", 0, ini.c_str()) != 0;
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
    wchar_t key[64] = {};
    GetPrivateProfileStringW(L"graphics", L"hd_textures_key", L"ctrl+f11", key, 64, ini.c_str());
    _wcslwr_s(key);
    g_need_ctrl = wcsstr(key, L"ctrl+") != nullptr;
    const wchar_t* f = wcsrchr(key, L'f');
    if (f && f[1] >= L'1' && f[1] <= L'9') {
        const int n = _wtoi(f + 1);
        if (n >= 1 && n <= 24) {
            g_vk = VK_F1 + n - 1;
        }
    }
    g_shown = GetPrivateProfileIntW(L"graphics", L"hd_textures_shown", 1, ini.c_str()) != 0;
    if (GetPrivateProfileIntW(L"graphics", L"hd_textures", 0, ini.c_str()) != 0) {
        LoadIndex();
        if (g_pack) {
            LoadCamo();
        }
    }
    Log("hdtex: %s, shown %d, key %ls%s\n", g_pack ? "pack loaded" : "no pack", g_shown ? 1 : 0, key,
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
    if (memcmp(&data[84], "DX10", 4) != 0 || width == 0 || height == 0 || levels > 16) {
        return nullptr;
    }
    const DXGI_FORMAT format = static_cast<DXGI_FORMAT>(u32(128));
    const UINT block = BlockBytes(format);
    if (!block && format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        return nullptr;
    }
    std::vector<D3D11_SUBRESOURCE_DATA> init(levels);
    size_t off = 148;
    UINT w = width, h = height;
    for (UINT i = 0; i < levels; ++i) {
        UINT pitch, rows;
        if (block) {
            pitch = ((w + 3) / 4) * block;
            rows = (h + 3) / 4;
        } else {
            pitch = w * 4;
            rows = h;
        }
        const size_t size = static_cast<size_t>(pitch) * rows;
        if (off + size > data.size()) {
            return nullptr;
        }
        init[i] = {&data[off], pitch, 0};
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
    *bytes = off - 148;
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
    t->hd_key = 0;
    t->hd_alpha = false;
}

void Stats() {
    Log("hdtex: %u uploads, %u replaced, %u without a copy, %u failed; %zu copies loaded, %llu MB\n",
        g_uploads, g_hits, g_misses, g_failed, g_loaded.size(),
        static_cast<unsigned long long>(g_bytes >> 20));
}

}  // namespace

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

// The top four bits of the alpha, hashed as HdKey (build.py alpha_key). The
// game uploads alpha as it is in the file; textures with the same colours
// and another alpha (masks, the 'Mech shadow) are told apart by it.
uint64_t AlphaKey(const BYTE* bgra, int width, int height, int pitch, int* amin, int* amax) {
    uint64_t sum = 0, power = 1;
    int lo = 255, hi = 0;
    for (int y = 0; y < height; ++y) {
        const BYTE* p = bgra + static_cast<size_t>(pitch) * y;
        for (int x = 0; x < width; ++x, p += 4) {
            lo = p[3] < lo ? p[3] : lo;
            hi = p[3] > hi ? p[3] : hi;
            sum += static_cast<uint64_t>(p[3] >> 4) * power;
            power *= kK;
        }
    }
    *amin = lo;
    *amax = hi;
    return Mix(sum ^ ((static_cast<uint64_t>(width) << 32) | static_cast<uint32_t>(height)) ^
               0xA1FA);
}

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

// Shares the cached copy |key| with |t|, making it with |make| first.
template <class Make>
bool Attach(GpuTexture* t, uint64_t key, bool alpha, Make make, const wchar_t* what) {
    auto it = g_loaded.find(key);
    if (it == g_loaded.end()) {
        Loaded l;
        l.srv = make(&l.bytes);
        if (!l.srv) {
            ++g_failed;
            if (g_failed <= 20) {
                Log("hdtex: cannot load %ls\n", what);
            }
            return false;
        }
        l.alpha = alpha;
        g_bytes += l.bytes;
        it = g_loaded.emplace(key, l).first;
    }
    ++it->second.users;
    t->hd = it->second.srv;
    t->hd_key = key;
    t->hd_alpha = it->second.alpha;
    return true;
}

struct PaintedSkin {
    const CamoPicture* base = nullptr;
    const CamoPicture* camo = nullptr;
    double error = 0.0;
};

// Is the upload a skin the game painted (camouflage where the base is
// transparent)? Its texels at the camo.txt points are compared with every
// base where the base is opaque, then with every camouflage where the best
// base is transparent, then the mix at all points. Errors are mean absolute
// differences per channel; the game's 16-bit skins are within about 3.
PaintedSkin FindPainted(const BYTE* bgra, int w, int h) {
    constexpr double kLimit = 8.0;
    constexpr int kMinPoints = 24;
    PaintedSkin none;
    const size_t n = g_camo_points.size();
    if (n == 0 || w != h || (w != 512 && w != 256)) {
        return none;
    }
    const int level = w == 512 ? 0 : 1;
    std::vector<int> u(n * 3);
    for (size_t i = 0; i < n; ++i) {
        const int x = g_camo_points[i].x >> level;
        const int y = g_camo_points[i].y >> level;
        const BYTE* p = bgra + (static_cast<size_t>(y) * w + x) * 4;
        u[i * 3] = p[2];
        u[i * 3 + 1] = p[1];
        u[i * 3 + 2] = p[0];
    }
    auto diff = [&](size_t i, const BYTE* v) {
        return abs(u[i * 3] - v[0]) + abs(u[i * 3 + 1] - v[1]) + abs(u[i * 3 + 2] - v[2]);
    };
    const CamoPicture* base = nullptr;
    double base_e = 1e9;
    for (const CamoPicture& b : g_camo_bases) {
        if (b.level != level || b.size != w) {
            continue;
        }
        long sum = 0;
        int count = 0;
        for (size_t i = 0; i < n; ++i) {
            if (b.v[i * 4 + 3] >= 250) {
                sum += diff(i, &b.v[i * 4]);
                ++count;
            }
        }
        const double e = count >= kMinPoints ? sum / (3.0 * count) : 1e9;
        if (e < base_e) {
            base_e = e;
            base = &b;
        }
    }
    if (!base || base_e > kLimit) {
        return none;
    }
    // The camouflage whose mix with the base fits best at every point. (Not
    // only where the base is transparent: the Mad Cat's base is partly
    // transparent almost everywhere, 10 of the 1024 points are fully
    // transparent, and a camouflage fitted on those alone was refused.)
    const CamoPicture* camo = nullptr;
    double camo_e = 1e9;
    for (const CamoPicture& c : g_camo_skins) {
        if (c.level != level || c.size != w) {
            continue;
        }
        long sum = 0;
        for (size_t i = 0; i < n; ++i) {
            const int a = base->v[i * 4 + 3];
            BYTE mix[3];
            for (int k = 0; k < 3; ++k) {
                mix[k] = static_cast<BYTE>((c.v[i * 3 + k] * (255 - a) + base->v[i * 4 + k] * a + 127) / 255);
            }
            sum += diff(i, mix);
        }
        const double e = sum / (3.0 * n);
        if (e < camo_e) {
            camo_e = e;
            camo = &c;
        }
    }
    if (!camo || camo_e > kLimit) {
        return none;
    }
    return {base, camo, camo_e};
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
ID3D11ShaderResourceView* Paint(const PaintedSkin& skin, uint64_t* bytes) {
    uint64_t unused = 0;
    ID3D11ShaderResourceView* base = LoadDds(g_dir + skin.base->dds, &unused);
    ID3D11ShaderResourceView* camo = LoadDds(g_dir + skin.camo->dds, &unused);
    ID3D11ShaderResourceView* out = nullptr;
    if (base && camo) {
        const UINT wb = ViewWidth(base), wc = ViewWidth(camo);
        out = ComposeCamo(camo, base, wb > wc ? wb : wc, bytes);
    }
    if (base) {
        base->Release();
    }
    if (camo) {
        camo->Release();
    }
    return out;
}

}  // namespace

void OnUpload(GpuTexture* t, UINT level, const RECT& rect, const BYTE* bgra, int bpp) {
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
    const uint64_t key = HdKey(bgra, w, h, w * 4);
    int amin = 255, amax = 0;
    const uint64_t akey = AlphaKey(bgra, w, h, w * 4, &amin, &amax);
    const IndexEntry* found = g_pack ? Find(key, akey, amax - amin <= 3) : nullptr;
    const PaintedSkin skin = found || !g_pack ? PaintedSkin() : FindPainted(bgra, w, h);
    if (found) {
        const uint64_t file_key = NameKey(found->file);
        if (t->hd && t->hd_key == file_key) {
            return;
        }
        Unuse(t);
        if (!Attach(t, file_key, found->alpha,
                    [&](uint64_t* bytes) { return LoadDds(g_dir + found->file, bytes); },
                    found->file.c_str())) {
            return;
        }
        ++g_hits;
        if (g_dump && !g_dumped.count(key)) {
            g_dumped[key] = true;
            Log("hdtex: hit %016llx %dx%d %d bpp %ls\n", static_cast<unsigned long long>(key), w, h,
                bpp, found->file.c_str());
        }
    } else if (skin.base) {
        const std::wstring both = skin.base->dds + L"+" + skin.camo->dds;
        const uint64_t file_key = NameKey(both);
        if (t->hd && t->hd_key == file_key) {
            return;
        }
        Unuse(t);
        if (!Attach(t, file_key, false, [&](uint64_t* bytes) { return Paint(skin, bytes); },
                    both.c_str())) {
            return;
        }
        ++g_hits;
        if (!g_dumped.count(file_key)) {
            g_dumped[file_key] = true;
            Log("hdtex: painted skin %s + %s (%dx%d, error %.1f)\n", skin.base->name.c_str(),
                skin.camo->name.c_str(), w, h, skin.error);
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

bool Enhanced() { return g_pack && g_shown; }

bool Tracing() { return g_dump; }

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
    *hd = g_shown && t->hd;
    return *hd ? t->hd : t->srv;
}

void OnPresent(GpuTexture* frame, const RECT& area) {
    Init();
    if (!g_pack) {
        return;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    const bool down = pid == GetCurrentProcessId() && (GetAsyncKeyState(g_vk) & 0x8000) &&
                      (!g_need_ctrl || (GetAsyncKeyState(VK_CONTROL) & 0x8000));
    // Test automation ([debug] automation=1) switches with a request file,
    // as it never sends real key presses.
    bool requested = false;
    if (g_automation) {
        const std::wstring req = GameDir() + L"mw4hook-hdtex.req";
        if (GetFileAttributesW(req.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(req.c_str());
            requested = true;
        }
    }
    if ((down && !g_key_down) || requested) {
        g_shown = !g_shown;
        g_badge_until = GetTickCount() + 2500;
        Log("hdtex: %s textures\n", g_shown ? "upscaled" : "original");
        Stats();
    }
    g_key_down = down;
    // A small square in the top-left corner for a moment after a switch:
    // green = upscaled, grey = original.
    if (static_cast<LONG>(g_badge_until - GetTickCount()) > 0) {
        const int s = (area.bottom - area.top) / 30 + 8;
        RECT r = {area.left + s / 2, area.top + s / 2, area.left + s / 2 + s, area.top + s / 2 + s};
        FillRects(frame, area, &r, 1, 2, 0x101010);
        FillRects(frame, area, &r, 1, 0, g_shown ? 0x40FF40 : 0x909090);
    }
}

}  // namespace mw4hdtex
