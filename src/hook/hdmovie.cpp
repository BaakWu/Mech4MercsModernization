// High-resolution movies (issue #52).
//
// The game's movies are small MPEG-1/AVI files (160x213 to 640x480), played
// by GameOS through DirectShow into the 800x600 shell frame, which the proxy
// scales into the window. When an upscaled copy of a playing movie exists in
// <game>\mw4patch-hd\<name>.mp4 (the installer's optional Upscaled movies
// component, or the player's own), the menu present shows that instead, in
// the movie's place:
// decoded with Media Foundation on a worker thread per movie, resized to the
// movie's box on the screen, and kept in step with the game's own movie
// clock. The game still plays the original - its sound, timing, looping and
// click-to-skip are unchanged; only the picture comes from the HD file.
//
// The dinput proxy reports (Mw4MovieEvent) each movie's open, run/stop,
// sample times and close, and (Mw4MovieRect) every draw of a movie: where it
// went in render pixels and which part of the movie it shows. A movie is
// shown only in the frames GameOS drew it, in the place it drew it. In a box
// (the menus, which draw buttons, frames and pictures over their movies)
// the HD picture replaces only the pixels that still show the movie exactly
// as GameOS put it on the back buffer. Without an HD file nothing changes.
#include <windows.h>
#include <ddraw.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <cstring>
#include <cwchar>
#include <vector>

#include "d3d11_backend.h"

void DdrawLog(const char* fmt, ...);

namespace mw4movie {
namespace {

constexpr int kSlots = 4;    // decoded frames kept ahead
constexpr int kPlayers = 8;  // movies open at once

struct Frame {
    LONGLONG time = -1;  // 100 ns from the movie start
    unsigned serial = 0;
    std::vector<unsigned char> pixels;  // BGRX, top-down, width x height
    bool ready = false;
};

struct Player {
    bool used = false;
    bool closing = false;  // the thread is to release the reader and exit
    void* stream = nullptr;  // the game's IMultiMediaStream
    wchar_t file[MAX_PATH] = {};
    bool running = false;
    LONGLONG clock = -1;  // the game's latest sample time
    LARGE_INTEGER run_start{};
    // Where the game drew the movie (render pixels) and which part of it
    // (fractions of the movie), from the latest report.
    bool has_rect = false;
    float rect[4] = {};
    float crop[4] = {0, 0, 1, 1};
    unsigned rect_present = 0;  // g_presents when it was last reported
    // What GameOS' draw put on the back buffer (render pixels, BGRX): the HD
    // picture goes only where the finished frame still shows exactly this,
    // so whatever the menu drew over the movie stays on top.
    std::vector<DWORD> snap;
    RECT snap_rect{};
    bool snap_ok = false;
    bool gpu_snapshot = false;
    // Decoding.
    int want_w = 0, want_h = 0;  // decode size asked by the present
    int width = 0, height = 0;   // decode size of the frames
    Frame frames[kSlots];
    unsigned generation = 0;     // bumped on reopen (size change)
    LONGLONG seek = -1;          // reposition the reader to this time
    HANDLE thread = nullptr;
};

CRITICAL_SECTION g_lock;
CONDITION_VARIABLE g_wake;
bool g_lock_init = false;
bool g_mf_started = false;
Player g_players[kPlayers];
// Slot textures outlive a decoder restart. Only the render thread touches them.
mw4d3d11::MovieLayer g_layers[kPlayers];
unsigned g_serial = 0;  // unique even when a loop repeats the same timestamp
unsigned g_presents = 0;

LONGLONG Clock(const Player& p) {
    if (p.clock >= 0) {
        return p.clock;
    }
    if (!p.running || !p.run_start.QuadPart) {
        return 0;
    }
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return (now.QuadPart - p.run_start.QuadPart) * 10000000 / freq.QuadPart;
}

Player* Find(void* stream) {
    for (Player& p : g_players) {
        if (p.used && !p.closing && p.stream == stream) {
            return &p;
        }
    }
    return nullptr;
}

bool HdPathFor(const wchar_t* movie, wchar_t* out) {
    const wchar_t* base = wcsrchr(movie, L'\\');
    const wchar_t* base2 = wcsrchr(movie, L'/');
    base = base2 > base ? base2 : base;
    base = base ? base + 1 : movie;
    wchar_t name[MAX_PATH];
    wcsncpy_s(name, base, _TRUNCATE);
    wchar_t* dot = wcsrchr(name, L'.');
    if (dot) {
        *dot = 0;
    }
    DWORD len = GetModuleFileNameW(nullptr, out, MAX_PATH);
    wchar_t* slash = len ? wcsrchr(out, L'\\') : nullptr;
    if (!slash) {
        return false;
    }
    swprintf_s(slash + 1, MAX_PATH - (slash + 1 - out), L"mw4patch-hd\\%s.mp4", name);
    return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
}

// Opens the reader for |file| at |w| x |h| RGB32 (resized by Media
// Foundation's video processor).
IMFSourceReader* OpenReader(const wchar_t* file, int w, int h) {
    IMFAttributes* attrs = nullptr;
    IMFSourceReader* reader = nullptr;
    if (FAILED(MFCreateAttributes(&attrs, 2))) {
        return nullptr;
    }
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    HRESULT hr = MFCreateSourceReaderFromURL(file, attrs, &reader);
    attrs->Release();
    if (FAILED(hr)) {
        DdrawLog("hd movie: open %S failed 0x%08lX\n", file, hr);
        return nullptr;
    }
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
    // The video processor keeps the picture's shape: asked for a box of
    // another shape it shrinks the picture and fills the rest with black
    // bars (MP3Loop: 1280x1984 into the 383x496 box the game stretches its
    // 320x496 movie to came out 640 px wide between two bars, and the
    // masked paste mixed it with the game's stretched movie). Output pixels
    // shaped so the source fills w x h stretch it the way the game does.
    UINT64 par_num = 1, par_den = 1;
    IMFMediaType* native = nullptr;
    if (SUCCEEDED(reader->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
                                             &native))) {
        UINT32 nw = 0, nh = 0;
        UINT32 pn = 1, pd = 1;
        if (SUCCEEDED(MFGetAttributeSize(native, MF_MT_FRAME_SIZE, &nw, &nh)) && nw && nh) {
            if (FAILED(MFGetAttributeRatio(native, MF_MT_PIXEL_ASPECT_RATIO, &pn, &pd)) || !pn || !pd) {
                pn = pd = 1;
            }
            // Output PAR = (source width * PAR * h) : (source height * w).
            par_num = static_cast<UINT64>(nw) * pn * static_cast<UINT64>(h);
            par_den = static_cast<UINT64>(nh) * pd * static_cast<UINT64>(w);
            while (par_num > 0xFFFFFFFFull || par_den > 0xFFFFFFFFull) {
                par_num >>= 1;
                par_den >>= 1;
            }
            if (!par_num || !par_den) {
                par_num = par_den = 1;
            }
        }
        native->Release();
    }
    IMFMediaType* type = nullptr;
    MFCreateMediaType(&type);
    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    MFSetAttributeSize(type, MF_MT_FRAME_SIZE, static_cast<UINT32>(w), static_cast<UINT32>(h));
    MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, static_cast<UINT32>(par_num), static_cast<UINT32>(par_den));
    type->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(w * 4));
    hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                     nullptr, type);
    type->Release();
    if (FAILED(hr)) {
        DdrawLog("hd movie: RGB32 %dx%d output refused 0x%08lX\n", w, h, hr);
        reader->Release();
        return nullptr;
    }
    return reader;
}

void Seek(IMFSourceReader* reader, LONGLONG time) {
    PROPVARIANT pos;
    PropVariantInit(&pos);
    pos.vt = VT_I8;
    pos.hVal.QuadPart = time;
    reader->SetCurrentPosition(GUID_NULL, pos);
    PropVariantClear(&pos);
}

DWORD WINAPI DecodeThread(LPVOID param) {
    Player& p = *static_cast<Player*>(param);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    unsigned generation = ~0u;
    IMFSourceReader* reader = nullptr;
    bool at_end = false;
    int w = 0, h = 0;
    int decoded = 0;
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    double decode_ms = 0.0;
    wchar_t file[MAX_PATH];
    EnterCriticalSection(&g_lock);
    wcscpy_s(file, p.file);
    for (;;) {
        // Wait until there is something to do.
        LONGLONG seek = -1;
        for (;;) {
            if (p.closing) {
                break;
            }
            if (p.want_w > 0 && (generation != p.generation || !reader)) {
                break;  // (re)open, once the present has told the size
            }
            if (reader && p.seek >= 0) {
                seek = p.seek;
                p.seek = -1;
                break;
            }
            if (reader && !at_end) {
                // A free slot: an empty one, or one already passed.
                const LONGLONG now = Clock(p);
                int free_slots = 0;
                for (Frame& f : p.frames) {
                    if (!f.ready || f.time < now - 400000) {  // 40 ms behind
                        ++free_slots;
                    }
                }
                if (free_slots > 1) {
                    break;
                }
            }
            SleepConditionVariableCS(&g_wake, &g_lock, 20);
        }
        if (p.closing) {
            break;
        }
        if (generation != p.generation || !reader) {
            if (reader) {
                reader->Release();
                reader = nullptr;
            }
            generation = p.generation;
            w = p.want_w;
            h = p.want_h;
            const LONGLONG start = Clock(p);
            LeaveCriticalSection(&g_lock);
            reader = OpenReader(file, w, h);
            if (reader && start > 0) {
                Seek(reader, start);
            }
            EnterCriticalSection(&g_lock);
            at_end = false;
            if (generation == p.generation) {
                p.width = w;
                p.height = h;
                for (Frame& f : p.frames) {
                    f.ready = false;
                    f.pixels.resize(static_cast<size_t>(w) * h * 4);
                }
            }
            DdrawLog("hd movie: %S at %dx%d %s\n", file, w, h, reader ? "ok" : "failed");
            if (!reader) {
                break;  // the game's own picture stays
            }
            continue;
        }
        if (seek >= 0) {
            LeaveCriticalSection(&g_lock);
            Seek(reader, seek);
            EnterCriticalSection(&g_lock);
            for (Frame& f : p.frames) {
                f.ready = false;
            }
            at_end = false;
            continue;
        }
        LeaveCriticalSection(&g_lock);

        // Decode one frame (outside the lock).
        DWORD flags = 0;
        LONGLONG time = 0;
        IMFSample* sample = nullptr;
        QueryPerformanceCounter(&t0);
        HRESULT hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                        0, nullptr, &flags, &time, &sample);
        QueryPerformanceCounter(&t1);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM) || !sample) {
            if (sample) {
                sample->Release();
            }
            EnterCriticalSection(&g_lock);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                at_end = true;  // keep the last frames until a seek (a loop)
            }
            continue;
        }
        decode_ms += 1000.0 * (t1.QuadPart - t0.QuadPart) / freq.QuadPart;
        ++decoded;
        IMFMediaBuffer* buffer = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer))) {
            BYTE* data = nullptr;
            DWORD length = 0;
            if (SUCCEEDED(buffer->Lock(&data, nullptr, &length))) {
                EnterCriticalSection(&g_lock);
                if (generation == p.generation && length >= static_cast<DWORD>(w) * h * 4) {
                    // Into the oldest slot.
                    Frame* slot = &p.frames[0];
                    for (Frame& f : p.frames) {
                        if (!f.ready) {
                            slot = &f;
                            break;
                        }
                        if (f.time < slot->time) {
                            slot = &f;
                        }
                    }
                    memcpy(slot->pixels.data(), data, static_cast<size_t>(w) * h * 4);
                    slot->time = time;
                    slot->serial = ++g_serial;
                    slot->ready = true;
                }
                LeaveCriticalSection(&g_lock);
                buffer->Unlock();
            }
            buffer->Release();
        }
        sample->Release();
        EnterCriticalSection(&g_lock);
    }
    if (reader) {
        LeaveCriticalSection(&g_lock);
        reader->Release();
        EnterCriticalSection(&g_lock);
    }
    if (decoded) {
        DdrawLog("hd movie: %S: %d frames decoded, %.1f ms each\n", file, decoded,
                 decode_ms / decoded);
    }
    // The slot is free again; the thread handle is closed by whoever reuses it.
    p.closing = true;
    p.used = false;
    LeaveCriticalSection(&g_lock);
    CoUninitialize();
    return 0;
}

bool EnsureStarted() {
    if (!g_mf_started) {
        // Media Foundation is delay-loaded: Windows N editions may not have it.
        static bool checked = false, present = false;
        if (!checked) {
            checked = true;
            present = LoadLibraryW(L"mfplat.dll") && LoadLibraryW(L"mfreadwrite.dll");
            if (!present) {
                DdrawLog("hd movie: Media Foundation not available\n");
            }
        }
        if (!present) {
            return false;
        }
        g_mf_started = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_FULL));
        if (!g_mf_started) {
            DdrawLog("hd movie: MFStartup failed\n");
        }
    }
    return g_mf_started;
}

void InitLock() {
    if (!g_lock_init) {
        InitializeCriticalSection(&g_lock);
        InitializeConditionVariable(&g_wake);
        g_lock_init = true;
    }
}

void Close(Player& p) {  // g_lock held
    p.closing = true;
    WakeAllConditionVariable(&g_wake);
}

// The finished render frame (content-relative BGRX) for the mask.
struct Source {
    const unsigned char* pixels;
    int pitch;
    RECT content;
    float sx, sy;  // view pixels per render pixel
};

// Copies the frame for |p| into the view: the movie's box |box| (view
// pixels, may extend past the view), cropped to |crop|. With |src|, only
// where the finished frame still shows the movie as GameOS drew it.
void Blit(const Player& p, const Frame& f, unsigned char* dst, int w, int h, const RECT& box,
          const Source* src) {
    // The frame is decoded at the size of the whole movie in the box.
    const int fw = p.width, fh = p.height;
    const int cx = static_cast<int>(p.crop[0] * fw + 0.5f);
    const int cy = static_cast<int>(p.crop[1] * fh + 0.5f);
    for (int y = box.top; y < box.bottom; ++y) {
        if (y < 0 || y >= h) {
            continue;
        }
        const int sy = cy + (y - box.top);
        if (sy < 0 || sy >= fh) {
            continue;
        }
        int x0 = box.left < 0 ? 0 : box.left;
        int x1 = box.right > w ? w : box.right;
        int sx0 = cx + (x0 - box.left);
        if (sx0 < 0) {
            x0 -= sx0;
            sx0 = 0;
        }
        if (sx0 + (x1 - x0) > fw) {
            x1 = x0 + (fw - sx0);
        }
        if (x1 <= x0) {
            continue;
        }
        const unsigned char* in = &f.pixels[(static_cast<size_t>(sy) * fw + sx0) * 4];
        unsigned char* out = dst + (static_cast<size_t>(y) * w + x0) * 4;
        if (!src) {
            memcpy(out, in, static_cast<size_t>(x1 - x0) * 4);
            continue;
        }
        // The render row of this view row.
        const int ry = src->content.top + static_cast<int>((y + 0.5f) / src->sy);
        if (ry < p.snap_rect.top || ry >= p.snap_rect.bottom) {
            continue;
        }
        const DWORD* snap_row = &p.snap[static_cast<size_t>(ry - p.snap_rect.top) *
                                        (p.snap_rect.right - p.snap_rect.left)];
        const DWORD* frame_row = reinterpret_cast<const DWORD*>(
            src->pixels + static_cast<size_t>(ry - src->content.top) * src->pitch);
        for (int x = x0; x < x1; ++x, in += 4, out += 4) {
            const int rx = src->content.left + static_cast<int>((x + 0.5f) / src->sx);
            if (rx < p.snap_rect.left || rx >= p.snap_rect.right) {
                continue;
            }
            const DWORD a = snap_row[rx - p.snap_rect.left] & 0xFFFFFF;
            const DWORD b = frame_row[rx - src->content.left] & 0xFFFFFF;
            if (a == b) {
                out[0] = in[0];
                out[1] = in[1];
                out[2] = in[2];
            }
        }
    }
}

const Frame* FrameFor(Player& p) {
    const LONGLONG now = Clock(p);
    const Frame* best = nullptr;
    for (const Frame& f : p.frames) {
        if (f.ready && f.time <= now + 170000 && (!best || f.time > best->time)) {
            best = &f;
        }
    }
    if (!best) {  // nothing due yet: the earliest decoded frame
        for (const Frame& f : p.frames) {
            if (f.ready && (!best || f.time < best->time)) {
                best = &f;
            }
        }
    }
    return best;
}

}  // namespace

// Called from the dinput proxy's GameOS movie hooks. kind 0 = OpenFile(file),
// 1 = run, 2 = stop, 3 = sample time (100 ns), 5 = closed.
void Event(int kind, void* stream, const wchar_t* file, LONGLONG time) {
    InitLock();
    if (kind == 0) {
        wchar_t hd[MAX_PATH];
        const bool have = file && HdPathFor(file, hd);
        EnterCriticalSection(&g_lock);
        if (Player* old = Find(stream)) {
            Close(*old);
        }
        if (have && EnsureStarted()) {
            Player* p = nullptr;
            for (Player& c : g_players) {
                if (!c.used) {
                    p = &c;
                    break;
                }
            }
            if (p) {
                if (p->thread) {
                    CloseHandle(p->thread);
                }
                *p = Player{};
                p->used = true;
                p->stream = stream;
                wcscpy_s(p->file, hd);
                p->thread = CreateThread(nullptr, 0, DecodeThread, p, 0, nullptr);
                if (!p->thread) {
                    p->used = false;
                }
                DdrawLog("hd movie: %S -> %S\n", file, hd);
            } else {
                DdrawLog("hd movie: %S: too many movies open\n", file);
            }
        }
        LeaveCriticalSection(&g_lock);
        return;
    }
    EnterCriticalSection(&g_lock);
    if (Player* p = Find(stream)) {
        if (kind == 1) {
            if (!p->running) {
                p->running = true;
                QueryPerformanceCounter(&p->run_start);
            }
        } else if (kind == 2) {
            p->running = false;  // shown only while GameOS draws it
        } else if (kind == 3 && time >= 0) {
            // A clock that jumps back (a loop) or far ahead repositions the
            // HD file.
            const LONGLONG newest = [&] {
                LONGLONG t = -1;
                for (const Frame& f : p->frames) {
                    if (f.ready && f.time > t) {
                        t = f.time;
                    }
                }
                return t;
            }();
            if (p->clock >= 0 &&
                (time + 2000000 < p->clock || (newest >= 0 && time > newest + 10000000))) {
                p->seek = time;
            }
            p->clock = time;
        } else if (kind == 5) {
            Close(*p);
        }
        WakeAllConditionVariable(&g_wake);
    }
    LeaveCriticalSection(&g_lock);
}

// A draw of a movie's texture: r = x0, y0, x1, y1 (render pixels), then the
// shown part of the movie u0, v0, u1, v1 (fractions of the movie).
void Rect(void* stream, const float* r, IDirectDrawSurface7* dest) {
    if (!g_lock_init) {
        return;
    }
    EnterCriticalSection(&g_lock);
    if (Player* p = Find(stream)) {
        p->has_rect = true;
        memcpy(p->rect, r, sizeof(p->rect));
        memcpy(p->crop, r + 4, sizeof(p->crop));
        p->rect_present = g_presents;
        p->snap_ok = false;
        RECT s = {static_cast<LONG>(r[0]), static_cast<LONG>(r[1]), static_cast<LONG>(r[2]),
                  static_cast<LONG>(r[3])};
        p->gpu_snapshot = mw4d3d11::SnapshotMovie(dest, s, &g_layers[p - g_players]);
        DDSURFACEDESC2 desc{};
        desc.dwSize = sizeof(desc);
        const DWORD flags = DDLOCK_READONLY | DDLOCK_WAIT | DDLOCK_SURFACEMEMORYPTR;
        if (!p->gpu_snapshot && dest && SUCCEEDED(dest->Lock(nullptr, &desc, flags, nullptr))) {
            const LONG sw_max = static_cast<LONG>(desc.dwWidth);
            const LONG sh_max = static_cast<LONG>(desc.dwHeight);
            s.left = s.left < 0 ? 0 : s.left;
            s.top = s.top < 0 ? 0 : s.top;
            s.right = s.right > sw_max ? sw_max : s.right;
            s.bottom = s.bottom > sh_max ? sh_max : s.bottom;
            if (desc.ddpfPixelFormat.dwRGBBitCount == 32 && desc.lpSurface && s.right > s.left &&
                s.bottom > s.top) {
                const LONG sw = s.right - s.left;
                p->snap.resize(static_cast<size_t>(sw) * (s.bottom - s.top));
                for (LONG y = s.top; y < s.bottom; ++y) {
                    memcpy(&p->snap[static_cast<size_t>(y - s.top) * sw],
                           static_cast<const unsigned char*>(desc.lpSurface) + y * desc.lPitch +
                               s.left * 4,
                           static_cast<size_t>(sw) * 4);
                }
                p->snap_rect = s;
                p->snap_ok = true;
            }
            dest->Unlock(nullptr);
        }
    }
    LeaveCriticalSection(&g_lock);
}

// Ignore idle players and movies on other screens.
MenuMovies MoviesThisFrame() {
    if (!g_lock_init) {
        return MenuMovies::None;
    }
    EnterCriticalSection(&g_lock);
    MenuMovies drawn = MenuMovies::None;
    for (const Player& p : g_players) {
        if (p.used && !p.closing && p.has_rect && p.rect_present == g_presents) {
            drawn = p.gpu_snapshot ? MenuMovies::Gpu : MenuMovies::Cpu;
            if (!p.gpu_snapshot) break;
        }
    }
    LeaveCriticalSection(&g_lock);
    return drawn;
}

// Both paths pick the same decoded frame and crop. The CPU path first
// checks for a full-screen movie (which can replace scaling altogether).
// The final pass draws boxes on the scaled picture and advances g_presents.
static bool Composite(unsigned char* dst, int w, int h, const RECT& content,
                      const unsigned char* frame, int frame_pitch, bool full,
                      mw4d3d11::GpuTexture* menu, const RECT& view) {
    if (!g_lock_init) {
        return false;
    }
    EnterCriticalSection(&g_lock);
    bool covered = false;
    const float sx = static_cast<float>(w) / (content.right - content.left);
    const float sy = static_cast<float>(h) / (content.bottom - content.top);
    const Source source = {frame, frame_pitch, content, sx, sy};
    for (Player& p : g_players) {
        if (!p.used || p.closing) {
            continue;
        }
        if (!p.has_rect || p.rect_present != g_presents) {
            continue;  // not drawn this frame
        }
        // A movie drawn over the whole picture is painted before the scale
        // (which it makes unnecessary), the others over the scaled picture.
        const bool whole = p.rect[0] <= content.left && p.rect[1] <= content.top &&
                           p.rect[2] >= content.right && p.rect[3] >= content.bottom;
        if (whole != full) {
            continue;
        }
        // The whole movie's box, from the shown part's box and crop.
        const float cw = p.crop[2] - p.crop[0], ch = p.crop[3] - p.crop[1];
        if (cw <= 0.0f || ch <= 0.0f) {
            continue;
        }
        const float x0 = (p.rect[0] - content.left) * sx, y0 = (p.rect[1] - content.top) * sy;
        const float x1 = (p.rect[2] - content.left) * sx, y1 = (p.rect[3] - content.top) * sy;
        const int mw = static_cast<int>((x1 - x0) / cw + 0.5f);
        const int mh = static_cast<int>((y1 - y0) / ch + 0.5f);
        const RECT box = {static_cast<LONG>(x0 + 0.5f), static_cast<LONG>(y0 + 0.5f),
                          static_cast<LONG>(x1 + 0.5f), static_cast<LONG>(y1 + 0.5f)};
        if (mw < 2 || mh < 2 || mw > 8192 || mh > 8192) {
            continue;
        }
        if (p.want_w != mw || p.want_h != mh) {
            p.want_w = mw;
            p.want_h = mh;
            ++p.generation;  // reopen at the new size
            WakeAllConditionVariable(&g_wake);
            continue;
        }
        if (p.width != p.want_w || p.height != p.want_h) {
            continue;
        }
        if (const Frame* f = FrameFor(p)) {
            // Full-picture movies are copied as they are; in a box only
            // where the movie is still visible.
            auto& layer = g_layers[&p - g_players];
            if (menu && p.gpu_snapshot) {
                const int cx = static_cast<int>(p.crop[0] * mw + 0.5f);
                const int cy = static_cast<int>(p.crop[1] * mh + 0.5f);
                mw4d3d11::DrawMovieBox(&layer, menu, view, box, f->pixels.data(),
                                        mw, mh, cx, cy, f->serial);
            } else if (dst) {
                // A crop, mixed movie types or a failed GPU scale can send a
                // frame to the CPU after the movie was captured on the GPU.
                if (p.gpu_snapshot && !whole) {
                    p.snap_rect = layer.area;
                    const auto width = layer.snapshot.LogicalWidth();
                    p.snap.resize(static_cast<size_t>(width) * layer.snapshot.LogicalHeight());
                    auto* pixels = reinterpret_cast<BYTE*>(p.snap.data());
                    if (!mw4d3d11::ReadLogicalBgra(&layer.snapshot, pixels)) {
                        continue;  // keep the original movie visible
                    }
                    p.snap_ok = true;
                }
                Blit(p, *f, dst, w, h, box, !whole && p.snap_ok && frame ? &source : nullptr);
            }
            covered = covered || whole;
            WakeAllConditionVariable(&g_wake);
        }
    }
    if (!full) {
        ++g_presents;
    }
    LeaveCriticalSection(&g_lock);
    return covered;
}

bool Present(unsigned char* dst, int w, int h, const RECT& content, const unsigned char* frame,
             int frame_pitch, bool full) {
    return Composite(dst, w, h, content, frame, frame_pitch, full, nullptr, {});
}

void PresentBoxes(mw4d3d11::GpuTexture* menu, const RECT& view, const RECT& content) {
    Composite(nullptr, view.right - view.left, view.bottom - view.top, content, nullptr, 0,
              false, menu, view);
}

}  // namespace mw4movie

extern "C" void WINAPI Mw4MovieEvent(int kind, void* stream, const wchar_t* file,
                                     LONGLONG time) {
    mw4movie::Event(kind, stream, file, time);
}

extern "C" void WINAPI Mw4MovieRect(void* stream, const float* r, void* dest) {
    mw4movie::Rect(stream, r, static_cast<IDirectDrawSurface7*>(dest));
}
