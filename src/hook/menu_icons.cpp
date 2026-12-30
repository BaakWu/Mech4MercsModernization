// The 3.1c shell recycles A4R4G4B4 and RGB565 sheets. A cursor, menu
// chrome and several lists can share one. Identify individual cells on
// upload and bind a separate 4x view only while drawing a matching quad.
#include "d3d11_backend.h"

#include <wrl/client.h>
#include <bitset>
#include <cstdio>
#include <new>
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
constexpr uint64_t kMaxMenuIconBytes = 96ull << 20;
constexpr size_t kMaxMenuIconViews = 512;
std::wstring path;
std::vector<Entry> entries;
// The deployment screen packs opaque frames from CM_Lancemates into
// RGB565 sheets. Resolve them by the corresponding complete MIC2 hash,
// independent of the installed pack's entry order. Both share a GPU view.
struct DeploymentAlias {
    UINT tag;
    uint64_t frame_hash, pack_hash;
};
constexpr DeploymentAlias kDeployment[] = {
#include "deployment_signatures.inc"
};
// 'Mechs also use 48x48 cells. Match the full original image, never the
// dimensions alone or the entry's position in the installed MIC2 pack.
bool PilotPortrait(const Entry& e) {
    if (e.w != 48 || e.h != 48) return false;
    for (const auto& alias : kDeployment) {
        if (e.hashes[47] == alias.pack_hash) return true;
    }
    // Spectre and Castle each have one A4R4G4B4 and two RGB565 signatures.
    constexpr uint64_t command[] = {
        0x26bb260a71f1779cull, 0xa2efc70dc8620f90ull, 0x3b75966b740a52ffull,
        0x5ef2ed3b90773aeaull, 0x5a53e1ddad681c6full, 0x50e582707f701bdcull,
    };
    for (uint64_t hash : command) {
        if (e.hashes[47] == hash) return true;
    }
    return false;
}
struct Candidate {
    UINT index;
    uint64_t frame_hash;  // zero for a normal MIC2 candidate
};
std::unordered_multimap<UINT, Candidate> tags;
std::bitset<65536> possible;
std::vector<ComPtr<ID3D11ShaderResourceView>> views;
std::vector<unsigned char> failed;
std::vector<uint64_t> view_bytes;
std::vector<unsigned> view_last;
uint64_t total_view_bytes = 0;
size_t loaded_views = 0;
unsigned use_tick = 0;

UINT Bucket(UINT tag) { return (tag ^ (tag >> 16)) & 65535; }

void EvictFor(uint64_t bytes) {
    static bool logged = false;
    while ((total_view_bytes + bytes > kMaxMenuIconBytes || loaded_views >= kMaxMenuIconViews) &&
           loaded_views > 0) {
        size_t victim = views.size();
        unsigned oldest = 0xFFFFFFFFu;
        for (size_t i = 0; i < views.size(); ++i) {
            if (views[i] && view_last[i] < oldest) {
                oldest = view_last[i];
                victim = i;
            }
        }
        if (victim >= views.size()) {
            break;
        }
        mw4d3d11::ForgetBound(views[victim].Get());
        views[victim].Reset();
        total_view_bytes -= view_bytes[victim];
        view_bytes[victim] = 0;
        failed[victim] = 0;  // may be loaded again if the menu returns to it
        --loaded_views;
        if (!logged) {
            logged = true;
            mw4ddraw::Log("menu: thumbnail cache budget reached; evicting least-recently-used views\n");
        }
    }
}

ID3D11ShaderResourceView* LoadView(ID3D11Device* device, UINT index) {
    auto& view = views[index];
    if (view) {
        view_last[index] = ++use_tick;
        return view.Get();
    }
    if (failed[index]) return nullptr;
    const Entry& e = entries[index];
    const uint64_t bytes = static_cast<uint64_t>(e.w) * e.h * 64;  // 4x * 4x * 4 bytes
    std::vector<DWORD> pixels;
    try {
        pixels.resize(static_cast<size_t>(e.w) * e.h * 16);
    } catch (...) {
        failed[index] = 1;
        return nullptr;
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb")) {
        failed[index] = 1;
        return nullptr;
    }
    const bool ok = !fseek(f, e.offset, SEEK_SET) &&
                    fread(pixels.data(), sizeof(DWORD), pixels.size(), f) == pixels.size();
    fclose(f);
    if (!ok) {
        failed[index] = 1;
        return nullptr;
    }
    EvictFor(bytes);
    if (total_view_bytes + bytes > kMaxMenuIconBytes || loaded_views >= kMaxMenuIconViews) {
        failed[index] = 1;
        return nullptr;
    }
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
        FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &view))) {
        view.Reset();
        failed[index] = 1;
        return nullptr;
    }
    view_bytes[index] = bytes;
    view_last[index] = ++use_tick;
    total_view_bytes += bytes;
    ++loaded_views;
    mw4ddraw::Log("menu: 4x thumbnail %u (%ux%u)\n", index, e.w, e.h);
    return view.Get();
}
}  // namespace

void LoadMenuIcons(const wchar_t* file, bool pilot_portraits) {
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
    views.clear();
    views.resize(entries.size());
    failed.assign(entries.size(), 0);
    view_bytes.assign(entries.size(), 0);
    view_last.assign(entries.size(), 0);
    total_view_bytes = 0;
    loaded_views = 0;
    use_tick = 0;
    tags.clear();
    possible.reset();
    for (UINT i = 0; i < entries.size(); ++i) {
        const Entry& e = entries[i];
        // Skip both list matches (including clipped rows) and deployment aliases.
        if (!pilot_portraits && PilotPortrait(e)) continue;
        if (e.w == 48 && e.h == 48) {
            for (const auto& alias : kDeployment) {
                if (e.hashes[47] != alias.pack_hash) continue;
                tags.emplace(alias.tag, Candidate{i, alias.frame_hash});
                possible.set(Bucket(alias.tag));
            }
        }
        tags.emplace(e.tag, Candidate{i, 0});
        possible.set(Bucket(entries[i].tag));
    }
    mw4ddraw::Log("menu: %zu thumbnail signatures loaded, pilot portraits %s\n",
                  entries.size(), pilot_portraits ? "on" : "off");
}

bool MenuIconsLoaded() { return !entries.empty(); }

void FindMenuIcons(mw4d3d11::GpuTexture* t, const void* pixels, UINT pitch, UINT width, UINT height,
                   LONG offset_x, LONG offset_y) {
    // Scan only shell sheets, including uploads of a subrectangle.
    if (entries.empty() || width < 48 || height < 28 || pitch % 4 || pitch < width * 4 ||
        static_cast<uint64_t>(width) * height > 512ull * 512ull) {
        return;
    }
    const UINT stride = pitch / 4;
    for (UINT y = 0; y <= height - 28; ++y) {
        const DWORD* row = static_cast<const DWORD*>(pixels) + y * stride;
        for (UINT x = 0; x <= width - 48; ++x) {
            const DWORD* p = row + x;
            UINT tag = p[6*stride + 26];
            tag = tag * 16777619u ^ p[5*stride + 2];
            tag = tag * 16777619u ^ p[9*stride + 30];
            tag = tag * 16777619u ^ p[12];
            if (!possible[Bucket(tag)]) continue;
            auto range = tags.equal_range(tag);
            for (auto it = range.first; it != range.second; ++it) {
                const Candidate& candidate = it->second;
                const Entry& e = entries[candidate.index];
                if (x + e.w > width || y + e.h > height) continue;
                uint64_t hash = 14695981039346656037ull;
                for (UINT j = 0; j < e.h; ++j)
                    for (UINT i = 0; i < e.w; ++i)
                        hash = (hash ^ p[j*stride + i]) * 1099511628211ull;
                UINT rows = e.h;
                if (candidate.frame_hash) {
                    if (hash != candidate.frame_hash) continue;
                } else {
                    // The full uploaded cell already includes the zero rows
                    // used to hash clipped MIC2 items. Reject ambiguous cuts.
                    while (rows >= 10 && e.hashes[rows - 1] != hash) --rows;
                    if (rows < 10 || !hash) continue;
                }
                t->menu_cells.push_back({{offset_x + static_cast<LONG>(x), offset_y + static_cast<LONG>(y),
                                          offset_x + static_cast<LONG>(x + e.w), offset_y + static_cast<LONG>(y + e.h)},
                                         candidate.index, rows});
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
