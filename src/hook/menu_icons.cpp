// The 3.1c shell recycles 256-square A4R4G4B4 sheets. A cursor, menu
// chrome and several lists can share one. Identify individual cells on
// upload and bind a separate 4x view only while drawing a matching quad.
#include "d3d11_backend.h"

#include <wrl/client.h>
#include <bitset>
#include <cstdio>
#include <string>
#include <unordered_map>

namespace mw4hdtex {
namespace {
using Microsoft::WRL::ComPtr;
struct Entry {  // tools/hdtextures/menu_pack.py, little endian
    UINT tag, w, h, offset;
    unsigned long long hashes[198];  // indexed by visible rows minus one
};
static_assert(sizeof(Entry) == 1600, "menu icon index");
std::wstring path;
std::vector<Entry> entries;
std::unordered_multimap<UINT, UINT> tags;
std::bitset<65536> possible;
std::vector<ComPtr<ID3D11ShaderResourceView>> views;

UINT Bucket(UINT tag) { return (tag ^ (tag >> 16)) & 65535; }

ID3D11ShaderResourceView* LoadView(ID3D11Device* device, UINT index) {
    auto& view = views[index];
    if (view) return view.Get();
    const Entry& e = entries[index];
    std::vector<DWORD> pixels(e.w * e.h * 16);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb")) return nullptr;
    const bool ok = !fseek(f, e.offset, SEEK_SET) &&
                    fread(pixels.data(), sizeof(DWORD), pixels.size(), f) == pixels.size();
    fclose(f);
    if (!ok) return nullptr;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = e.w * 4;
    d.Height = e.h * 4;
    d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{pixels.data(), d.Width * 4, 0};
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&d, &data, &texture)) ||
        FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &view))) return nullptr;
    mw4ddraw::Log("menu: 4x thumbnail %u (%ux%u)\n", index, e.w, e.h);
    return view.Get();
}
}  // namespace

void LoadMenuIcons(const wchar_t* file) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, file, L"rb")) return;
    UINT header[2]{};
    std::vector<Entry> table;
    if (fread(header, sizeof(header), 1, f) == 1 && !memcmp(header, "MIC2", 4) &&
        header[1] && header[1] <= 512) table.resize(header[1]);
    const bool ok = !table.empty() && fread(table.data(), sizeof(Entry), table.size(), f) == table.size()
                    && !fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fclose(f);
    if (!ok || size <= 0) return;
    for (const Entry& e : table) {
        if (e.w < 48 || e.w > 60 || e.h < 28 || e.h > 198 ||
            e.offset < sizeof(header) + table.size() * sizeof(Entry) ||
            e.offset + 64ull * e.w * e.h > static_cast<UINT>(size)) return;
    }
    path = file;
    entries.swap(table);
    views.resize(entries.size());
    for (UINT i = 0; i < entries.size(); ++i) {
        tags.emplace(entries[i].tag, i);
        possible.set(Bucket(entries[i].tag));
    }
    mw4ddraw::Log("menu: %zu thumbnail signatures loaded\n", entries.size());
}

bool MenuIconsLoaded() { return !entries.empty(); }

void FindMenuIcons(mw4d3d11::GpuTexture* t, const void* pixels, UINT pitch) {
    if (entries.empty() || pitch < 1024 || pitch % 4) return;
    const UINT stride = pitch / 4;
    for (UINT y = 0; y <= 256 - 28; ++y) {
        const DWORD* p = static_cast<const DWORD*>(pixels) + y * stride;
        for (UINT x = 0; x <= 256 - 48; ++x, ++p) {
            UINT tag = p[6*stride + 26];
            tag = tag * 16777619u ^ p[5*stride + 2];
            tag = tag * 16777619u ^ p[9*stride + 30];
            tag = tag * 16777619u ^ p[12];
            if (!possible[Bucket(tag)]) continue;
            auto range = tags.equal_range(tag);
            for (auto it = range.first; it != range.second; ++it) {
                const Entry& e = entries[it->second];
                if (x + e.w > 256 || y + e.h > 256) continue;
                unsigned long long hash = 14695981039346656037ull;
                for (UINT j = 0; j < e.h; ++j)
                    for (UINT i = 0; i < e.w; ++i)
                        hash = (hash ^ p[j*stride + i]) * 1099511628211ull;
                UINT rows = e.h;
                while (rows >= 10 && e.hashes[rows-1] != hash) --rows;
                if (rows < 10 || !hash) continue;
                t->menu_cells.push_back({{LONG(x), LONG(y), LONG(x+e.w), LONG(y+e.h)}, it->second, rows});
                break;
            }
        }
    }
}

ID3D11ShaderResourceView* MenuIcon(ID3D11Device* device, const mw4d3d11::GpuTexture& t, RECT* area, UINT* rows) {
    // A list can clip its last row. Keep that portion of the full image.
    for (const auto& cell : t.menu_cells) {
        const RECT& r = cell.rect;
        if (area->left >= r.left && area->right <= r.right &&
            area->top >= r.top && area->bottom <= r.bottom) {
            *area = r;
            *rows = cell.rows;
            return LoadView(device, cell.index);
        }
    }
    return nullptr;
}
}  // namespace mw4hdtex
