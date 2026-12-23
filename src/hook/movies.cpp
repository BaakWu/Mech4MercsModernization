// GameOS movie events for the high-resolution movies (issue #52).
//
// GameOS plays movies through DirectShow's multimedia streams. Its wrappers
// and movie object are detoured (3.1c):
//   0x007508B0  OpenFile(IAMMultiMediaStream*, LPCWSTR file, flags)
//   0x00750700  SetState(IMultiMediaStream*, state)        0 stop, 1 run
//   0x00750B40  GetSampleTimes(IStreamSample*, start*, end*, current*)
//   0x00731FC0  movie object constructor (thiscall: name, mode); mode 0 is
//               a movie GameOS draws itself, mode 1 one handed to the shell
//               as a texture (gosVideo_CreateResourceAsTexture); the texture
//               handle is at +0xE8, the movie size at +0xB8/+0xBC
//   0x007324B0  movie object destructor
//   0x00731DFB  the call that draws a mode-0 movie: Blt(back buffer, dest
//               rect, movie surface (+0x28), source rect, DDBLT_WAIT, 0)
// and reported to the ddraw proxy (Mw4MovieEvent, Mw4MovieRect), which shows
// an upscaled copy of a movie when one exists (hdmovie.cpp). Every draw of a
// movie reports where it went (render pixels) and which part of the movie it
// shows, so the proxy can put the HD picture in the same place: the
// full-screen intro and campaign movies as well as the menus' small looping
// movies (all mode 0 in 3.1c; a mode-1 movie's texture draws are reported
// the same way).
#include "hook.h"

#include <cstring>

namespace mw4hook {
namespace {

using MovieEvent_t = void(WINAPI*)(int, void*, const wchar_t*, LONGLONG);
using MovieRect_t = void(WINAPI*)(void*, const float*, void*);
MovieEvent_t g_event = nullptr;
MovieRect_t g_rect = nullptr;

using OpenFile_t = HRESULT(__stdcall*)(void*, const wchar_t*, DWORD);
using SetState_t = HRESULT(__stdcall*)(void*, int);
using SampleTimes_t = HRESULT(__stdcall*)(void*, LONGLONG*, LONGLONG*, LONGLONG*);
using VideoCtor_t = void*(__thiscall*)(void*, const char*, int);
using VideoDtor_t = void(__thiscall*)(void*);
using Blt_t = HRESULT(__stdcall*)(void*, RECT*, void*, RECT*, DWORD, void*);
Blt_t g_movie_blt = nullptr;  // GameOS' Blt wrapper (0x733810)
void** g_back_buffer = nullptr;  // GameOS' back buffer (IDirectDrawSurface7*)
OpenFile_t g_open_file = nullptr;
SetState_t g_set_state = nullptr;
SampleTimes_t g_sample_times = nullptr;
VideoCtor_t g_video_ctor = nullptr;
VideoDtor_t g_video_dtor = nullptr;

void* g_last_stream = nullptr;  // IMultiMediaStream of the latest OpenFile

struct Video {
    void* obj = nullptr;
    void* stream = nullptr;
    DWORD texture = 0;
    int mode = 0;
    float logged[8];  // the last draw logged
};
constexpr int kMaxVideos = 16;
Video g_videos[kMaxVideos];
volatile LONG g_video_count = 0;  // live entries (a quick check for every draw)

struct SampleStream {
    void* sample;
    void* stream;
};
SampleStream g_samples[32];
int g_sample_next = 0;

CRITICAL_SECTION g_lock;

void Resolve() {
    if (g_event) {
        return;
    }
    wchar_t path[MAX_PATH];
    if (!GameFilePath(path, MAX_PATH, L"ddraw.dll")) {
        return;
    }
    HMODULE ddraw = GetModuleHandleW(path);
    if (ddraw) {
        g_rect = reinterpret_cast<MovieRect_t>(GetProcAddress(ddraw, "Mw4MovieRect"));
        g_event = reinterpret_cast<MovieEvent_t>(GetProcAddress(ddraw, "Mw4MovieEvent"));
    }
}

void Send(int kind, void* stream, const wchar_t* file, LONGLONG value) {
    Resolve();
    if (g_event) {
        g_event(kind, stream, file, value);
    }
}

HRESULT __stdcall Hook_OpenFile(void* stream, const wchar_t* file, DWORD flags) {
    const HRESULT hr = g_open_file(stream, file, flags);
    if (SUCCEEDED(hr)) {
        g_last_stream = stream;
        Log("movie: open %S\n", file ? file : L"(null)");
        Send(0, stream, file, 0);
    }
    return hr;
}

HRESULT __stdcall Hook_SetState(void* stream, int state) {
    const HRESULT hr = g_set_state(stream, state);
    if (SUCCEEDED(hr)) {
        Send(state == 1 ? 1 : 2, stream, nullptr, 0);
    }
    return hr;
}

// IStreamSample::GetMediaStream (slot 3) -> IMediaStream::GetMultiMediaStream
// (slot 3).
void* StreamOfSample(void* sample) {
    using GetMediaStream_t = HRESULT(__stdcall*)(void*, void**);
    using Release_t = ULONG(__stdcall*)(void*);
    void* media = nullptr;
    void** vt = *static_cast<void***>(sample);
    if (FAILED(reinterpret_cast<GetMediaStream_t>(vt[3])(sample, &media)) || !media) {
        return nullptr;
    }
    void* multi = nullptr;
    void** mvt = *static_cast<void***>(media);
    reinterpret_cast<GetMediaStream_t>(mvt[3])(media, &multi);
    reinterpret_cast<Release_t>(mvt[2])(media);
    if (multi) {
        reinterpret_cast<Release_t>((*static_cast<void***>(multi))[2])(multi);
    }
    return multi;
}

HRESULT __stdcall Hook_SampleTimes(void* sample, LONGLONG* start, LONGLONG* end,
                                   LONGLONG* current) {
    const HRESULT hr = g_sample_times(sample, start, end, current);
    if (SUCCEEDED(hr) && sample) {
        void* stream = nullptr;
        EnterCriticalSection(&g_lock);
        for (const SampleStream& s : g_samples) {
            if (s.sample == sample) {
                stream = s.stream;
                break;
            }
        }
        if (!stream) {
            stream = StreamOfSample(sample);
            g_samples[g_sample_next] = {sample, stream};
            g_sample_next = (g_sample_next + 1) % 32;
        }
        LeaveCriticalSection(&g_lock);
        if (stream) {
            const LONGLONG t = current ? *current : (start ? *start : -1);
            Send(3, stream, nullptr, t);
        }
    }
    return hr;
}

void* __fastcall Hook_VideoCtor(void* self, void*, const char* name, int mode) {
    g_last_stream = nullptr;
    void* result = g_video_ctor(self, name, mode);
    const unsigned char* obj = static_cast<const unsigned char*>(self);
    const DWORD texture = *reinterpret_cast<const DWORD*>(obj + 0xE8);
    Log("movie: object %p mode %d texture %lu size %dx%d stream %p (%s)\n", self, mode, texture,
        *reinterpret_cast<const int*>(obj + 0xB8), *reinterpret_cast<const int*>(obj + 0xBC),
        g_last_stream, name ? name : "?");
    if (g_last_stream) {
        EnterCriticalSection(&g_lock);
        for (Video& v : g_videos) {
            if (!v.obj) {
                v = {self, g_last_stream, texture, mode};
                InterlockedIncrement(&g_video_count);
                break;
            }
        }
        LeaveCriticalSection(&g_lock);
    }
    return result;
}

void __fastcall Hook_VideoDtor(void* self, void*) {
    void* stream = nullptr;
    EnterCriticalSection(&g_lock);
    for (Video& v : g_videos) {
        if (v.obj == self) {
            stream = v.stream;
            v = Video{};
            InterlockedDecrement(&g_video_count);
            break;
        }
    }
    if (stream) {
        for (SampleStream& s : g_samples) {
            if (s.stream == stream) {
                s = {nullptr, nullptr};
            }
        }
    }
    LeaveCriticalSection(&g_lock);
    g_video_dtor(self);
    if (stream) {
        Send(5, stream, nullptr, 0);  // closed
    }
}

// The mode-0 movie draw.
HRESULT __stdcall Hook_MovieBlt(void* dest, RECT* dest_rect, void* src, RECT* src_rect,
                                DWORD flags, void* fx) {
    const HRESULT hr = g_movie_blt(dest, dest_rect, src, src_rect, flags, fx);
    if (!src || !dest_rect || !g_video_count) {
        return hr;
    }
    void* stream = nullptr;
    float r[8] = {};
    bool changed = false;
    EnterCriticalSection(&g_lock);
    Video* video = nullptr;
    int w = 0, h = 0;
    for (Video& v : g_videos) {
        const unsigned char* obj = static_cast<const unsigned char*>(v.obj);
        if (obj && *reinterpret_cast<void* const*>(obj + 0x28) == src) {
            stream = v.stream;
            video = &v;
            w = *reinterpret_cast<const int*>(obj + 0xB8);
            h = *reinterpret_cast<const int*>(obj + 0xBC);
            break;
        }
    }
    if (stream && video && w > 0 && h > 0) {
        r[0] = static_cast<float>(dest_rect->left);
        r[1] = static_cast<float>(dest_rect->top);
        r[2] = static_cast<float>(dest_rect->right);
        r[3] = static_cast<float>(dest_rect->bottom);
        r[4] = 0.0f;
        r[5] = 0.0f;
        r[6] = 1.0f;
        r[7] = 1.0f;
        if (src_rect) {
            r[4] = static_cast<float>(src_rect->left) / w;
            r[5] = static_cast<float>(src_rect->top) / h;
            r[6] = static_cast<float>(src_rect->right) / w;
            r[7] = static_cast<float>(src_rect->bottom) / h;
        }
        changed = memcmp(video->logged, r, sizeof(r)) != 0;
        if (changed) {
            memcpy(video->logged, r, sizeof(r));
        }
    } else {
        stream = nullptr;
    }
    LeaveCriticalSection(&g_lock);
    if (!stream) {
        return hr;
    }
    if (changed) {
        Log("movie: blt %p at %.0f,%.0f-%.0f,%.0f part %.3f,%.3f-%.3f,%.3f\n", stream, r[0], r[1],
            r[2], r[3], r[4], r[5], r[6], r[7]);
    }
    Resolve();
    if (g_rect) {
        g_rect(stream, r, dest);  // dest: the proxy snapshots what was drawn
    }
    return hr;
}

struct GosVertex {
    float x, y, z, rhw;
    DWORD argb, frgb;
    float u, v;
};

}  // namespace

// From the GameOS draw detours (hudlayout.cpp), with GameOS' render states:
// the texture is state 1 in 3.1c (the shell draws a mode-1 movie through the
// text glyph quad). Reports where a movie's texture is drawn.
void MovieDraw(const void* vertices, int count, const DWORD* states) {
    if (!g_video_count || !vertices || count <= 0 || !states) {
        return;
    }
    DWORD texture = 0;
    void* stream = nullptr;
    float r[8] = {};
    bool changed = false;
    int state_index = -1;
    EnterCriticalSection(&g_lock);
    for (Video& v : g_videos) {
        if (v.obj && v.texture && (v.texture == states[0] || v.texture == states[1])) {
            texture = v.texture;
            stream = v.stream;
            state_index = v.texture == states[0] ? 0 : 1;
            const GosVertex* gv = static_cast<const GosVertex*>(vertices);
            r[0] = gv[0].x;
            r[1] = gv[0].y;
            r[2] = gv[0].x;
            r[3] = gv[0].y;
            r[4] = gv[0].u;
            r[5] = gv[0].v;
            r[6] = gv[0].u;
            r[7] = gv[0].v;
            for (int i = 1; i < count; ++i) {
                r[0] = gv[i].x < r[0] ? gv[i].x : r[0];
                r[1] = gv[i].y < r[1] ? gv[i].y : r[1];
                r[2] = gv[i].x > r[2] ? gv[i].x : r[2];
                r[3] = gv[i].y > r[3] ? gv[i].y : r[3];
                r[4] = gv[i].u < r[4] ? gv[i].u : r[4];
                r[5] = gv[i].v < r[5] ? gv[i].v : r[5];
                r[6] = gv[i].u > r[6] ? gv[i].u : r[6];
                r[7] = gv[i].v > r[7] ? gv[i].v : r[7];
            }
            // Texture coordinates -> fractions of the movie: the movie fills
            // the top left of a power-of-two texture (268x176 in 512x256).
            const unsigned char* obj = static_cast<const unsigned char*>(v.obj);
            const int mw = *reinterpret_cast<const int*>(obj + 0xB8);
            const int mh = *reinterpret_cast<const int*>(obj + 0xBC);
            if (mw <= 0 || mh <= 0) {
                stream = nullptr;
                break;
            }
            int tw = 1, th = 1;
            while (tw < mw) {
                tw <<= 1;
            }
            while (th < mh) {
                th <<= 1;
            }
            r[4] *= static_cast<float>(tw) / mw;
            r[6] *= static_cast<float>(tw) / mw;
            r[5] *= static_cast<float>(th) / mh;
            r[7] *= static_cast<float>(th) / mh;
            changed = memcmp(v.logged, r, sizeof(r)) != 0;
            if (changed) {
                memcpy(v.logged, r, sizeof(r));
            }
            break;
        }
    }
    LeaveCriticalSection(&g_lock);
    if (!stream) {
        return;
    }
    if (state_index >= 0) {
        static int logged_index = -1;
        if (state_index != logged_index) {
            Log("movie: texture state index %d\n", state_index);
            logged_index = state_index;
        }
    }
    if (changed) {
        Log("movie: draw %p tex %lu verts %d at %.1f,%.1f-%.1f,%.1f part %.3f,%.3f-%.3f,%.3f\n",
            stream, texture, count, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    }
    Resolve();
    if (g_rect) {
        g_rect(stream, r, g_back_buffer ? *g_back_buffer : nullptr);
    }
}

bool InstallMovieHooks() {
    unsigned char* open_file = FindUnique(
        "movie OpenFile", "55 8B EC 8B 4D 0C 53 8B 5D 10 56 57 8B 7D 08 53 51 8B 07 57 FF 50 40 8B "
                          "F0 85 F6 7D 26 8B 55 0C");
    if (!open_file) {
        return false;  // not unpacked yet (or not this build); retry
    }
    unsigned char* set_state = FindUnique(
        "movie SetState", "55 8B EC 53 8B 5D 0C 56 57 8B 7D 08 53 57 8B 07 FF 50 1C 8B F0 85 F6 7D "
                          "2A 85 DB");
    unsigned char* sample_times = FindUnique(
        "movie GetSampleTimes", "55 8B EC 8B 4D 14 8B 55 10 56 57 8B 7D 08 51 8B 4D 0C 52 8B 07 51 "
                                "57 FF 50 10");
    unsigned char* ctor = FindUnique(
        "movie object", "55 8B EC 81 EC 6C 01 00 00 53 8B D9 33 C0 B9 03 00 00 00 89 83 FC 00 00 00");
    unsigned char* dtor = FindUnique(
        "movie object destructor", "53 56 57 8B 3D ?? ?? ?? ?? 33 DB 8B F1 3B FB 74 6D 8B 47 0C 3B C6");
    // mov edx, [back buffer]; ...; call Blt wrapper.
    unsigned char* blt_call = FindUnique(
        "movie draw call", "8B 15 ?? ?? ?? ?? 8D 4C 24 28 50 51 52 E8 ?? ?? ?? ?? C6 05 ?? ?? ?? ?? 00 5E "
                           "5D 5B 83 C4 20 C2 04 00");
    if (!set_state || !sample_times || !ctor || !dtor || !blt_call) {
        Log("movie: hooks not installed (pattern missing)\n");
        return true;
    }
    InitializeCriticalSection(&g_lock);
    // Stolen bytes: whole instructions (push ebp; mov ebp, esp; ...).
    const bool ok =
        InstallDetour(open_file, 6, reinterpret_cast<void*>(&Hook_OpenFile),
                      reinterpret_cast<void**>(&g_open_file)) &&
        InstallDetour(set_state, 7, reinterpret_cast<void*>(&Hook_SetState),
                      reinterpret_cast<void**>(&g_set_state)) &&
        InstallDetour(sample_times, 6, reinterpret_cast<void*>(&Hook_SampleTimes),
                      reinterpret_cast<void**>(&g_sample_times)) &&
        InstallDetour(ctor, 9, reinterpret_cast<void*>(&Hook_VideoCtor),
                      reinterpret_cast<void**>(&g_video_ctor)) &&
        InstallDetour(dtor, 9, reinterpret_cast<void*>(&Hook_VideoDtor),
                      reinterpret_cast<void**>(&g_video_dtor));
    // The draw call: E8 rel32 -> Hook_MovieBlt.
    g_back_buffer = *reinterpret_cast<void***>(blt_call + 2);
    unsigned char* call = blt_call + 13;
    g_movie_blt = reinterpret_cast<Blt_t>(call + 5 + *reinterpret_cast<LONG*>(call + 1));
    unsigned char rel[5] = {0xE8};
    *reinterpret_cast<LONG*>(rel + 1) =
        static_cast<LONG>(reinterpret_cast<unsigned char*>(&Hook_MovieBlt) - (call + 5));
    const bool patched = ok && WriteCode(call, rel, 5);
    Log("movie: hooks %s\n", patched ? "installed" : "failed");
    return true;
}

}  // namespace mw4hook
