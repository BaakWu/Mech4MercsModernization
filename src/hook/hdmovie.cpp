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

#include <atomic>
#include <cstring>
#include <cwchar>
#include <memory>
#include <new>
#include <vector>

#include "d3d11_backend.h"

void DdrawLog(const char* fmt, ...);

namespace mw4movie {
namespace {

constexpr int kSlots = 4;    // decoded frames kept ahead
constexpr int kPlayers = 8;  // movies open at once
constexpr uint64_t kMaxFrameBytes = 64ull << 20;    // one decoded frame
constexpr uint64_t kMaxDecodeBytes = 320ull << 20;  // all players' buffers

std::atomic<uint64_t> g_decode_bytes{0};

// One decoded frame's pixels. The buffer is immutable once published to a
// Frame; the decoder writes into its own scratch buffer and swaps pointers
// under g_lock, so the render thread never blocks a whole-frame copy and can
// keep reading a buffer that is being replaced.
struct FrameBuffer {
    std::unique_ptr<unsigned char[]> data;
    size_t bytes = 0;
    ~FrameBuffer() {
        if (bytes) {
            g_decode_bytes.fetch_sub(bytes, std::memory_order_relaxed);
        }
    }
};

std::shared_ptr<FrameBuffer> MakeFrameBuffer(size_t bytes) {
    if (bytes == 0 || bytes > kMaxFrameBytes) {
        return nullptr;
    }
    uint64_t current = g_decode_bytes.load(std::memory_order_relaxed);
    for (;;) {
        if (current + bytes > kMaxDecodeBytes) {
            return nullptr;
        }
        if (g_decode_bytes.compare_exchange_weak(current, current + bytes,
                                                 std::memory_order_relaxed)) {
            break;
        }
    }
    std::shared_ptr<FrameBuffer> fb;
    try {
        fb = std::shared_ptr<FrameBuffer>(new FrameBuffer());
    } catch (...) {
        g_decode_bytes.fetch_sub(bytes, std::memory_order_relaxed);
        return nullptr;
    }
    fb->data.reset(new (std::nothrow) unsigned char[bytes]);
    if (!fb->data) {
        g_decode_bytes.fetch_sub(bytes, std::memory_order_relaxed);
        return nullptr;
    }
    fb->bytes = bytes;  // destructor releases the reservation
    return fb;
}

struct Frame {
    LONGLONG time = -1;  // 100 ns from the movie start
    unsigned serial = 0;
    std::shared_ptr<FrameBuffer> pixels;  // BGRX, top-down, width x height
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
    bool full_screen = false;  // covers the whole render target (GPU overlay)
    // Decoding.
    int want_w = 0, want_h = 0;  // decode size asked by the present
    int width = 0, height = 0;   // decode size of the frames
    Frame frames[kSlots];
    unsigned generation = 0;     // bumped on reopen (size change)
    LONGLONG seek = -1;          // reposition the reader to this time
    HANDLE thread = nullptr;
    bool failed = false;         // allocation/decoder failure: keep original
};

CRITICAL_SECTION g_lock;
CONDITION_VARIABLE g_wake;
bool g_lock_init = false;
bool g_mf_started = false;
Player g_players[kPlayers];
// Slot textures outlive a decoder restart. Only the render thread touches them.
mw4d3d11::MovieLayer g_layers[kPlayers];
bool g_layer_reap[kPlayers] = {};  // set on close, released on the render thread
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
    wchar_t* slash = (len > 0 && len < MAX_PATH) ? wcsrchr(out, L'\\') : nullptr;
    if (!slash) {
        return false;
    }
    if (swprintf_s(slash + 1, MAX_PATH - (slash + 1 - out), L"mw4patch-hd\\%s.mp4", name) <= 0) {
        return false;
    }
    return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
}

// Avoid the advanced RGB32 conversion path implicated in Wine msvproc
// crashes during menu playback. Ask only for decoder-native NV12. The
// original GameOS picture remains visible if this format is unavailable.
struct Nv12Layout {
    UINT32 width = 0, height = 0, stride = 0;

    bool Read(IMFSourceReader* reader) {
        IMFMediaType* type = nullptr;
        const auto stream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        if (FAILED(reader->GetCurrentMediaType(stream, &type)))
            return false;
        GUID subtype{};
        const bool ok = SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) &&
                        subtype == MFVideoFormat_NV12 &&
                        SUCCEEDED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &width, &height));
        if (FAILED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride))) stride = width;
        type->Release();
        return ok && width && height && !((width | height) & 1) && width <= 8192 &&
               height <= 8192 && stride >= width && stride <= 16384 &&
               static_cast<uint64_t>(stride) * height * 3 / 2 <= kMaxFrameBytes;
    }

    // The release MP4s use limited-range 4:2:0. Resize luma bilinearly,
    // taking chroma from the nearest 2x2 cell. Output is top-down BGRX at
    // exactly the dimensions expected by both existing compositors.
    bool Convert(const BYTE* src, size_t length, BYTE* dst, int w, int h) const {
        if (!src || !dst || !width || !height || w < 1 || h < 1 || w > 8192 || h > 8192)
            return false;
        const size_t rows = height + height / 2;
        const size_t pitch = length == width * rows ? width : stride;
        if (length != pitch * rows) return false;
        const BYTE* uv = src + pitch * height;
        auto limit = [](int c) -> BYTE {
            return static_cast<BYTE>(c < 0 ? 0 : c > 255 ? 255 : c);
        };
        // Pixel centres in 8-bit fixed point, clamped at both edges.
        auto coord = [](int i, int from, int to) {
            int p = static_cast<int>((2LL * i + 1) * from * 128 / to) - 128;
            const int last = (from - 1) * 256;
            return p < 0 ? 0 : p > last ? last : p;
        };
        int xmap[8192];
        for (int x = 0; x < w; ++x) xmap[x] = coord(x, width, w);
        for (int y = 0; y < h; ++y) {
            const int sy = coord(y, height, h);
            const BYTE* top = src + (sy >> 8) * pitch;
            const BYTE* bottom = (sy >> 8) + 1 < static_cast<int>(height) ? top + pitch : top;
            const BYTE* chroma = uv + ((sy + 128) >> 9) * pitch;
            const int fy = sy & 255;
            for (int x = 0; x < w; ++x) {
                const int sx = xmap[x], fx = sx & 255, left = sx >> 8;
                const int right = left + (fx != 0);
                const int a = top[left] * (256 - fx) + top[right] * fx;
                const int b = bottom[left] * (256 - fx) + bottom[right] * fx;
                const int luma = (a * (256 - fy) + b * fy + 32768) >> 16;
                const int pair = ((sx + 128) >> 9) * 2;
                const int u = chroma[pair] - 128, v = chroma[pair + 1] - 128;
                const int c = (luma - 16) * 298 + 128;
                *dst++ = limit((c + 516 * u) >> 8);
                *dst++ = limit((c - 100 * u - 208 * v) >> 8);
                *dst++ = limit((c + 409 * v) >> 8);
                *dst++ = 255;
            }
        }
        return true;
    }
};

IMFSourceReader* OpenReader(const wchar_t* file, int w, int h, Nv12Layout* nv12) {
    IMFAttributes* attrs = nullptr;
    IMFSourceReader* reader = nullptr;
    if (FAILED(MFCreateAttributes(&attrs, 2))) {
        return nullptr;
    }
    if (!nv12) attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    HRESULT hr = MFCreateSourceReaderFromURL(file, attrs, &reader);
    attrs->Release();
    if (FAILED(hr)) {
        DdrawLog("hd movie: open %S failed 0x%08lX\n", file, hr);
        return nullptr;
    }
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
    if (nv12) {
        IMFMediaType* type = nullptr;
        hr = MFCreateMediaType(&type);
        if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        if (SUCCEEDED(hr))
            hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                             nullptr, type);
        if (type) type->Release();
        if (FAILED(hr) || !nv12->Read(reader)) {
            DdrawLog("hd movie: native NV12 unavailable (0x%08lX), using original\n", hr);
            reader->Release();
            return nullptr;
        }
        DdrawLog("hd movie: native NV12 %ux%u -> %dx%d (no advanced video processing)\n",
                 nv12->width, nv12->height, w, h);
        return reader;
    }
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
    if (FAILED(MFCreateMediaType(&type))) {
        reader->Release();
        return nullptr;
    }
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
    const bool wine =
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
    Nv12Layout layout;
    bool at_end = false;
    int w = 0, h = 0;
    int decoded = 0;
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    double decode_ms = 0.0;
    std::shared_ptr<FrameBuffer> scratch;
    wchar_t file[MAX_PATH];
    EnterCriticalSection(&g_lock);
    wcscpy_s(file, p.file);
    for (;;) {
        // Wait until there is something to do.
        LONGLONG seek = -1;
        for (;;) {
            if (p.closing || p.failed) {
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
        if (p.closing || p.failed) {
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
            const uint64_t frame_bytes = static_cast<uint64_t>(w) * h * 4;
            if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || frame_bytes > kMaxFrameBytes) {
                p.failed = true;
                DdrawLog("hd movie: %S: decode size %dx%d is too large; using the original movie\n",
                         file, w, h);
                break;
            }
            const LONGLONG start = Clock(p);
            scratch.reset();  // old buffers belong to the previous generation
            LeaveCriticalSection(&g_lock);
            reader = OpenReader(file, w, h, wine ? &layout : nullptr);
            if (reader && start > 0) {
                Seek(reader, start);
            }
            // Allocate outside g_lock; a failed decode must never take the
            // game down (issue #208).
            std::shared_ptr<FrameBuffer> fresh[kSlots];
            std::shared_ptr<FrameBuffer> fresh_scratch;
            bool allocated = reader != nullptr;
            if (allocated) {
                for (int i = 0; i < kSlots && allocated; ++i) {
                    fresh[i] = MakeFrameBuffer(static_cast<size_t>(frame_bytes));
                    allocated = fresh[i] != nullptr;
                }
                if (allocated) {
                    fresh_scratch = MakeFrameBuffer(static_cast<size_t>(frame_bytes));
                    allocated = fresh_scratch != nullptr;
                }
            }
            EnterCriticalSection(&g_lock);
            at_end = false;
            if (generation == p.generation) {
                if (!allocated) {
                    p.failed = true;
                    p.width = 0;
                    p.height = 0;
                    for (Frame& f : p.frames) {
                        f.ready = false;
                        f.pixels.reset();
                    }
                    DdrawLog("hd movie: %S at %dx%d %s (using the original movie)\n", file, w,
                             h, reader ? "out of decode memory" : "failed");
                } else {
                    p.width = w;
                    p.height = h;
                    for (int i = 0; i < kSlots; ++i) {
                        p.frames[i].ready = false;
                        p.frames[i].time = -1;
                        p.frames[i].serial = 0;
                        p.frames[i].pixels = std::move(fresh[i]);
                    }
                    scratch = std::move(fresh_scratch);
                    DdrawLog("hd movie: %S at %dx%d ok\n", file, w, h);
                }
            }
            if (!allocated) {
                if (reader) {
                    LeaveCriticalSection(&g_lock);
                    reader->Release();
                    reader = nullptr;
                    EnterCriticalSection(&g_lock);
                }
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
        bool stored = false;
        bool bad_format = wine && (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR) ||
                                  ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) &&
                                   !layout.Read(reader)));
        const bool end_of_stream = FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM) || !sample;
        if (!bad_format && !end_of_stream) {
            decode_ms += 1000.0 * (t1.QuadPart - t0.QuadPart) / freq.QuadPart;
            ++decoded;
            IMFMediaBuffer* buffer = nullptr;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer))) {
                BYTE* data = nullptr;
                DWORD length = 0;
                if (SUCCEEDED(buffer->Lock(&data, nullptr, &length))) {
                    const size_t frame_bytes = static_cast<size_t>(w) * h * 4;
                    // Reuse the scratch buffer unless the render thread still
                    // holds a reference to it or the size changed.
                    if (!scratch || scratch->bytes != frame_bytes || scratch.use_count() > 1) {
                        scratch = MakeFrameBuffer(frame_bytes);
                    }
                    if (scratch && scratch->bytes == frame_bytes) {
                        if (wine) {
                            stored = layout.Convert(data, length, scratch->data.get(), w, h);
                        } else if (length >= frame_bytes) {
                            memcpy(scratch->data.get(), data, frame_bytes);
                            stored = true;
                        }
                    }
                    buffer->Unlock();
                }
                buffer->Release();
            }
        }
        if (wine && !stored && !(flags & (MF_SOURCE_READERF_ENDOFSTREAM |
                                         MF_SOURCE_READERF_STREAMTICK))) bad_format = true;
        if (sample) {
            sample->Release();
        }
        EnterCriticalSection(&g_lock);
        if (bad_format && generation == p.generation) {
            DdrawLog("hd movie: NV12 sample failed (0x%08lX), using original\n", hr);
            p.failed = true;
            break;
        }
        if (end_of_stream) {
            at_end = true;  // keep the last frames until a seek (a loop)
        }
        if (stored && scratch && generation == p.generation && !p.failed) {
            // Into the oldest slot; the pointer swap is all that runs under
            // the lock (the whole-frame copy happened outside it).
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
            std::swap(slot->pixels, scratch);
            slot->time = time;
            slot->serial = ++g_serial;
            slot->ready = true;
        }
        WakeAllConditionVariable(&g_wake);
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
    for (Frame& f : p.frames) {
        f.ready = false;
        f.pixels.reset();
    }
    g_layer_reap[&p - g_players] = true;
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
            auto load_system = [](const wchar_t* name) {
                wchar_t path[MAX_PATH] = {};
                const UINT n = GetSystemDirectoryW(path, MAX_PATH);
                if (n == 0 || n >= MAX_PATH - 32) {
                    return false;
                }
                if (wcscat_s(path, L"\\") != 0 || wcscat_s(path, name) != 0) {
                    return false;
                }
                return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) != nullptr;
            };
            present = load_system(L"mfplat.dll") && load_system(L"mfreadwrite.dll");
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
    g_layer_reap[&p - g_players] = true;
    WakeAllConditionVariable(&g_wake);
}

// The finished render frame (content-relative BGRX) for the mask.
struct Source {
    const unsigned char* pixels;
    int pitch;
    RECT content;
    float sx, sy;  // view pixels per render pixel
};

// Copies the frame for the movie into the view: the movie's box |box| (view
// pixels, may extend past the view), cropped to |crop|. With |src|, only
// where the finished frame still shows the movie as GameOS drew it.
void Blit(const unsigned char* pixels, int fw, int fh, const float crop[4],
          const RECT& snap_rect, const std::vector<DWORD>& snap, unsigned char* dst, int w,
          int h, const RECT& box, const Source* src) {
    // The frame is decoded at the size of the whole movie in the box.
    const int cx = static_cast<int>(crop[0] * fw + 0.5f);
    const int cy = static_cast<int>(crop[1] * fh + 0.5f);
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
        const unsigned char* in = &pixels[(static_cast<size_t>(sy) * fw + sx0) * 4];
        unsigned char* out = dst + (static_cast<size_t>(y) * w + x0) * 4;
        if (!src) {
            memcpy(out, in, static_cast<size_t>(x1 - x0) * 4);
            continue;
        }
        // The render row of this view row.
        const int ry = src->content.top + static_cast<int>((y + 0.5f) / src->sy);
        if (ry < snap_rect.top || ry >= snap_rect.bottom) {
            continue;
        }
        const DWORD* snap_row = &snap[static_cast<size_t>(ry - snap_rect.top) *
                                        (snap_rect.right - snap_rect.left)];
        const DWORD* frame_row = reinterpret_cast<const DWORD*>(
            src->pixels + static_cast<size_t>(ry - src->content.top) * src->pitch);
        for (int x = x0; x < x1; ++x, in += 4, out += 4) {
            const int rx = src->content.left + static_cast<int>((x + 0.5f) / src->sx);
            if (rx < snap_rect.left || rx >= snap_rect.right) {
                continue;
            }
            const DWORD a = snap_row[rx - snap_rect.left] & 0xFFFFFF;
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
            p->snap_ok = false;
            p->full_screen = false;
            std::vector<DWORD>().swap(p->snap);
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
    int slot = -1;
    EnterCriticalSection(&g_lock);
    if (Player* p = Find(stream)) {
        slot = static_cast<int>(p - g_players);
        p->has_rect = true;
        memcpy(p->rect, r, sizeof(p->rect));
        memcpy(p->crop, r + 4, sizeof(p->crop));
        p->rect_present = g_presents;
        p->snap_ok = false;
    }
    LeaveCriticalSection(&g_lock);
    if (slot < 0) {
        return;
    }
    RECT s = {static_cast<LONG>(r[0]), static_cast<LONG>(r[1]), static_cast<LONG>(r[2]),
              static_cast<LONG>(r[3])};
    DDSURFACEDESC2 desc{};
    desc.dwSize = sizeof(desc);
    bool whole = false;
    if (dest && SUCCEEDED(dest->GetSurfaceDesc(&desc)) && desc.dwWidth > 0 && desc.dwHeight > 0) {
        whole = s.left <= 0 && s.top <= 0 && s.right >= static_cast<LONG>(desc.dwWidth) &&
                s.bottom >= static_cast<LONG>(desc.dwHeight);
    }
    bool reap = false;
    EnterCriticalSection(&g_lock);
    if (g_layer_reap[slot]) {
        g_layer_reap[slot] = false;
        reap = true;
    }
    LeaveCriticalSection(&g_lock);
    if (reap) {
        mw4d3d11::ReleaseGpuTexture(&g_layers[slot].snapshot);
        mw4d3d11::ReleaseGpuTexture(&g_layers[slot].decoded);
        g_layers[slot].area = {};
        g_layers[slot].uploaded = 0;
    }
    // The GPU snapshot copies only the movie box; the CPU equivalent below
    // is skipped for full-screen movies, avoiding a full render-target
    // readback (issue #208).
    const bool gpu_snapshot = mw4d3d11::SnapshotMovie(dest, s, &g_layers[slot]);
    bool snap_ok = false;
    RECT snap_rect{};
    std::vector<DWORD> snap;
    const DWORD flags = DDLOCK_READONLY | DDLOCK_WAIT | DDLOCK_SURFACEMEMORYPTR;
    if (!gpu_snapshot && !whole && dest &&
        SUCCEEDED(dest->Lock(nullptr, &desc, flags, nullptr))) {
        const LONG sw_max = static_cast<LONG>(desc.dwWidth);
        const LONG sh_max = static_cast<LONG>(desc.dwHeight);
        s.left = s.left < 0 ? 0 : s.left;
        s.top = s.top < 0 ? 0 : s.top;
        s.right = s.right > sw_max ? sw_max : s.right;
        s.bottom = s.bottom > sh_max ? sh_max : s.bottom;
        if (desc.ddpfPixelFormat.dwRGBBitCount == 32 && desc.lpSurface && s.right > s.left &&
            s.bottom > s.top) {
            const LONG sw = s.right - s.left;
            const size_t pixels = static_cast<size_t>(sw) * (s.bottom - s.top);
            try {
                snap.resize(pixels);
                for (LONG y = s.top; y < s.bottom; ++y) {
                    memcpy(&snap[static_cast<size_t>(y - s.top) * sw],
                           static_cast<const unsigned char*>(desc.lpSurface) + y * desc.lPitch +
                               s.left * 4,
                           static_cast<size_t>(sw) * 4);
                }
                snap_rect = s;
                snap_ok = true;
            } catch (...) {
                snap.clear();
                snap_ok = false;
            }
        }
        dest->Unlock(nullptr);
    }
    EnterCriticalSection(&g_lock);
    if (Player* p = Find(stream)) {
        p->gpu_snapshot = gpu_snapshot;
        p->full_screen = whole;
        if (snap_ok) {
            p->snap.swap(snap);
            p->snap_rect = snap_rect;
            p->snap_ok = true;
        }
    } else {
        g_layer_reap[slot] = true;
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
            if (p.gpu_snapshot || p.full_screen) {
                if (drawn == MenuMovies::None) {
                    drawn = MenuMovies::Gpu;
                }
            } else {
                drawn = MenuMovies::Cpu;
                break;
            }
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
    bool covered = false;
    const float sx = static_cast<float>(w) / (content.right - content.left);
    const float sy = static_cast<float>(h) / (content.bottom - content.top);
    const Source source = {frame, frame_pitch, content, sx, sy};

    // Release GPU layer textures of closed players on the render thread.
    bool reap[kPlayers] = {};
    unsigned presents = 0;
    EnterCriticalSection(&g_lock);
    presents = g_presents;
    for (int i = 0; i < kPlayers; ++i) {
        if (g_layer_reap[i]) {
            g_layer_reap[i] = false;
            reap[i] = true;
        }
    }
    LeaveCriticalSection(&g_lock);
    for (int i = 0; i < kPlayers; ++i) {
        if (reap[i]) {
            mw4d3d11::ReleaseGpuTexture(&g_layers[i].snapshot);
            mw4d3d11::ReleaseGpuTexture(&g_layers[i].decoded);
            g_layers[i].area = {};
            g_layers[i].uploaded = 0;
        }
    }

    for (int idx = 0; idx < kPlayers; ++idx) {
        RECT box{};
        float crop[4] = {0, 0, 1, 1};
        int mw = 0, mh = 0, fw = 0, fh = 0;
        unsigned serial = 0;
        std::shared_ptr<FrameBuffer> pixels;
        bool gpu_snapshot = false;
        EnterCriticalSection(&g_lock);
        Player& p = g_players[idx];
        if (!p.used || p.closing || !p.has_rect || p.rect_present != presents) {
            LeaveCriticalSection(&g_lock);
            continue;
        }
        // A movie drawn over the whole picture is painted before the scale
        // (which it makes unnecessary), the others over the scaled picture.
        const bool whole = p.rect[0] <= content.left && p.rect[1] <= content.top &&
                           p.rect[2] >= content.right && p.rect[3] >= content.bottom;
        if (!menu && whole != full) {
            LeaveCriticalSection(&g_lock);
            continue;
        }
        memcpy(crop, p.crop, sizeof(crop));
        const float cw = crop[2] - crop[0], ch = crop[3] - crop[1];
        if (cw <= 0.0f || ch <= 0.0f) {
            LeaveCriticalSection(&g_lock);
            continue;
        }
        const float x0 = (p.rect[0] - content.left) * sx;
        const float y0 = (p.rect[1] - content.top) * sy;
        const float x1 = (p.rect[2] - content.left) * sx;
        const float y1 = (p.rect[3] - content.top) * sy;
        mw = static_cast<int>((x1 - x0) / cw + 0.5f);
        mh = static_cast<int>((y1 - y0) / ch + 0.5f);
        box = {static_cast<LONG>(x0 + 0.5f), static_cast<LONG>(y0 + 0.5f),
               static_cast<LONG>(x1 + 0.5f), static_cast<LONG>(y1 + 0.5f)};
        if (mw < 2 || mh < 2 || mw > 8192 || mh > 8192 ||
            static_cast<uint64_t>(mw) * mh * 4 > kMaxFrameBytes) {
            LeaveCriticalSection(&g_lock);
            continue;
        }
        if (p.want_w != mw || p.want_h != mh) {
            p.want_w = mw;
            p.want_h = mh;
            ++p.generation;  // reopen at the new size
            WakeAllConditionVariable(&g_wake);
            LeaveCriticalSection(&g_lock);
            continue;
        }
        if (p.failed || p.width != p.want_w || p.height != p.want_h) {
            LeaveCriticalSection(&g_lock);
            continue;
        }
        if (const Frame* f = FrameFor(p)) {
            if (f->pixels) {
                const size_t bytes = static_cast<size_t>(p.width) * p.height * 4;
                if (f->pixels->bytes >= bytes) {
                    pixels = f->pixels;
                    fw = p.width;
                    fh = p.height;
                    serial = f->serial;
                    gpu_snapshot = p.gpu_snapshot;
                }
            }
        }
        LeaveCriticalSection(&g_lock);
        if (!pixels) {
            continue;
        }

        auto& layer = g_layers[idx];
        if (menu) {
            const int cx = static_cast<int>(crop[0] * mw + 0.5f);
            const int cy = static_cast<int>(crop[1] * mh + 0.5f);
            if (whole) {
                // Full-screen movie: direct GPU overlay, no CPU readback.
                mw4d3d11::DrawMovieFull(&layer, view, box, pixels->data.get(), fw, fh, cx, cy,
                                        serial);
                covered = true;
            } else if (gpu_snapshot) {
                mw4d3d11::DrawMovieBox(&layer, menu, view, box, pixels->data.get(), fw, fh, cx,
                                       cy, serial);
            }
        } else if (dst) {
            // A crop, mixed movie types or a failed GPU scale can send a
            // frame to the CPU after the movie was captured on the GPU.
            if (gpu_snapshot && !whole) {
                try {
                    Player& current = g_players[idx];
                    current.snap_rect = layer.area;
                    const auto width = layer.snapshot.LogicalWidth();
                    current.snap.resize(static_cast<size_t>(width) * layer.snapshot.LogicalHeight());
                    auto* snap_pixels = reinterpret_cast<BYTE*>(current.snap.data());
                    if (!mw4d3d11::ReadLogicalBgra(&layer.snapshot, snap_pixels)) {
                        continue;  // keep the original movie visible
                    }
                    current.snap_ok = true;
                } catch (...) {
                    continue;
                }
            }
            const Player& current = g_players[idx];
            Blit(pixels->data.get(), fw, fh, crop, current.snap_rect, current.snap, dst, w, h, box,
                 !whole && current.snap_ok && frame ? &source : nullptr);
            covered = covered || whole;
        }
    }
    EnterCriticalSection(&g_lock);
    if (!full) {
        ++g_presents;
    }
    WakeAllConditionVariable(&g_wake);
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
