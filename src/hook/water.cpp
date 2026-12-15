// Water recognition and planar water reflections (Direct3D 11 backend).
//
// Recognise the game's water textures on upload (the key tables in
// water_keys.h and the HD pack names in water_pack.h) and track the water
// plane that is visible now, frame by frame, with development diagnostics
// ([debug] water_log, water_tint).
#include "d3d11_backend.h"
#include "water_keys.h"
#include "water_pack.h"

#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace mw4water {
namespace {

bool g_init = false;
bool g_log = false;
bool g_tint = false;
bool g_profile = false;
bool g_enabled = true;
float g_strength = 1.0f;
float g_level = 0.0f;
bool g_level_known = false;

struct LevelCandidate {
    float y;
    double weight;
};
// Recently visible water, decayed once a frame. g_pending is the water
// drawn in the frame in progress; it is folded into g_levels in EndFrame().
LevelCandidate g_levels[16];
int g_level_count = 0;
LevelCandidate g_pending[16];
int g_pending_count = 0;
constexpr double kLevelDecay = 0.80;

void Init() {
    if (g_init) {
        return;
    }
    g_init = true;
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
    wchar_t* slash = len ? wcsrchr(path, L'\\') : nullptr;
    if (slash) {
        slash[1] = L'\0';
    } else {
        path[0] = L'\0';
    }
    wchar_t ini[MAX_PATH + 32];
    _snwprintf_s(ini, _TRUNCATE, L"%smw4hook.ini", path);
    g_log = GetPrivateProfileIntW(L"debug", L"water_log", 0, ini) != 0;
    g_tint = GetPrivateProfileIntW(L"debug", L"water_tint", 0, ini) != 0;
    g_profile = GetPrivateProfileIntW(L"debug", L"water_profile", 0, ini) != 0;
    g_enabled = GetPrivateProfileIntW(L"graphics", L"reflections", 1, ini) != 0;
    {
        wchar_t text[32] = {};
        GetPrivateProfileStringW(L"graphics", L"reflections_strength", L"1.0", text, 32, ini);
        const float v = static_cast<float>(_wtof(text));
        g_strength = v < 0.0f ? 0.0f : v > 2.0f ? 2.0f : v;
    }
    if (g_log || g_tint || !g_enabled) {
        mw4ddraw::Log("water: reflections %d (strength %.2f), diagnostics: log %d, tint %d\n", g_enabled ? 1 : 0,
                      g_strength, g_log ? 1 : 0, g_tint ? 1 : 0);
    }
}

int FindSlot(LevelCandidate* list, int count, float y) {
    for (int i = 0; i < count; ++i) {
        if (fabsf(list[i].y - y) < 0.1f) {
            return i;
        }
    }
    return -1;
}

}  // namespace

unsigned char FindKey(unsigned long long key) {
    int lo = 0, hi = kWaterKeyCount - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) >> 1;
        const WaterKey& e = kWaterKeys[mid];
        if (e.key < key) {
            lo = mid + 1;
        } else if (e.key > key) {
            hi = mid - 1;
        } else {
            return static_cast<unsigned char>(e.kind + 1);  // 1..4; 0 = not water
        }
    }
    return 0;
}

void NoteUpload(mw4d3d11::GpuTexture* t, unsigned long long key) {
    if (!t) {
        return;
    }
    // A full upload replaces the picture: always assign the new state, not
    // only when the previous picture was not water. Otherwise a texture
    // overwritten with unrelated art keeps an old water kind.
    t->upload_key = key;
    t->water_kind = FindKey(key);
}

void ClearTexture(mw4d3d11::GpuTexture* t) {
    if (t) {
        t->water_kind = 0;
    }
}

// The HD pack's 16-hex-digit DDS file name (e.g. "c7bdf623ed6db6a8.dds").
unsigned char FindPackFile(const wchar_t* name) {
    if (!name || wcslen(name) < 16) {
        return 0;
    }
    uint64_t file = 0;
    for (int i = 0; i < 16; ++i) {
        const wchar_t c = name[i];
        const int v = c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10
                      : c >= L'A' && c <= L'F' ? c - L'A' + 10 : -1;
        if (v < 0) {
            return 0;
        }
        file = (file << 4) | static_cast<uint64_t>(v);
    }
    int lo = 0, hi = kWaterPackFileCount - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) >> 1;
        const WaterPackFile& e = kWaterPackFiles[mid];
        if (e.file < file) {
            lo = mid + 1;
        } else if (e.file > file) {
            hi = mid - 1;
        } else {
            return static_cast<unsigned char>(e.kind + 1);
        }
    }
    return 0;
}

void Start() { Init(); }

bool Enabled() {
    Init();
    return g_enabled;
}

float Strength() {
    Init();
    return g_strength;
}

bool Logging() {
    Init();
    return g_log;
}

bool Tint() {
    Init();
    return g_tint;
}

bool Profile() {
    Init();
    return g_profile;
}

// Accumulate the water drawn in this frame by its plane height. The plane
// of the next frame is chosen in EndFrame() from what was actually visible,
// rather than from a total that keeps growing for the whole mission.
void NoteWaterTile(float y, float weight) {
    if (!(y == y) || y <= -1e6f || y >= 1e6f || !(weight > 0.0f)) {
        return;
    }
    int slot = FindSlot(g_pending, g_pending_count, y);
    if (slot < 0) {
        if (g_pending_count >= static_cast<int>(_countof(g_pending))) {
            return;
        }
        slot = g_pending_count++;
        g_pending[slot] = {y, 0.0};
    }
    g_pending[slot].weight += weight;
}

void EndFrame() {
    // Forget old visibility gradually: a plane still visible keeps winning,
    // while a camera turn to another pool or lake takes over in a few frames.
    for (int i = 0; i < g_level_count; ++i) {
        g_levels[i].weight *= kLevelDecay;
    }
    for (int i = 0; i < g_pending_count; ++i) {
        const auto& p = g_pending[i];
        int slot = FindSlot(g_levels, g_level_count, p.y);
        if (slot < 0) {
            if (g_level_count >= static_cast<int>(_countof(g_levels))) {
                continue;
            }
            slot = g_level_count++;
            g_levels[slot] = {p.y, 0.0};
        }
        g_levels[slot].weight += p.weight;
    }
    g_pending_count = 0;
    // Drop candidates that have faded out.
    int live = 0;
    for (int i = 0; i < g_level_count; ++i) {
        if (g_levels[i].weight > 0.005) {
            g_levels[live++] = g_levels[i];
        }
    }
    g_level_count = live;
    int best = -1;
    for (int i = 0; i < g_level_count; ++i) {
        if (best < 0 || g_levels[i].weight > g_levels[best].weight) {
            best = i;
        }
    }
    if (best < 0) {
        if (g_level_known && g_log) {
            mw4ddraw::Log("water: no visible water plane\n");
        }
        g_level_known = false;
        g_level = 0.0f;
        return;
    }
    const float old = g_level;
    const bool old_known = g_level_known;
    g_level = g_levels[best].y;
    g_level_known = true;
    if (g_log && (!old_known || fabsf(old - g_level) > 0.05f)) {
        mw4ddraw::Log("water: dominant water plane %.3f (recent weight %.0f)\n", g_level, g_levels[best].weight);
    }
}

float WaterLevel() { return g_level; }
bool WaterLevelKnown() { return g_level_known; }

void ResetMission() {
    g_level_known = false;
    g_level = 0.0f;
    g_level_count = 0;
    g_pending_count = 0;
    memset(g_levels, 0, sizeof(g_levels));
    memset(g_pending, 0, sizeof(g_pending));
}

}  // namespace mw4water
