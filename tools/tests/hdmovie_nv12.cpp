// Standalone x86 Media Foundation probe. No game or install required.
// Build in the VS 2022 x86 developer prompt (one command):
// cl /MT /EHsc /Gy /O2 /utf-8 /DUNICODE /D_UNICODE <path>\hdmovie_nv12.cpp
//    /link /OPT:REF user32.lib gdi32.lib ole32.lib mfplat.lib mfreadwrite.lib mfuuid.lib dxguid.lib
// Pass individual MP4 paths to sample them, or --menu followed by
// clan_pack.mp4 IS_pack.mp4 MP3Loop.mp4 for the concurrent Wine case.
// Use --rgb with the same three paths in a new process for comparison.
#include <thread>
#include <cstdio>
#include <cstdarg>
#include "../../src/hook/hdmovie.cpp"

void DdrawLog(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
}

// This probe decodes only. It should never present a frame.
namespace mw4d3d11 {
bool SnapshotMovie(IDirectDrawSurface7*, const RECT&, MovieLayer*) { abort(); }
void DrawMovieBox(MovieLayer*, GpuTexture*, const RECT&, const RECT&, const BYTE*, int, int,
                  int, int, unsigned) { abort(); }
void DrawMovieFull(MovieLayer*, const RECT&, const RECT&, const BYTE*, int, int,
                   int, int, unsigned) { abort(); }
void ReleaseGpuTexture(GpuTexture*) { abort(); }
bool ReadLogicalBgra(GpuTexture*, BYTE*) { abort(); }
}

namespace mw4movie {

bool CheckConversion() {
    // Padded rows, black/white endpoints, solid red, odd-sized output.
    const Nv12Layout layout{2, 2, 4};
    const BYTE grey[] = {16, 235, 0, 0, 235, 16, 0, 0, 128, 128, 0, 0};
    const BYTE red[] = {81, 81, 81, 81, 90, 240};
    BYTE out[40] = {};
    if (layout.Convert(grey, 11, out, 3, 3) ||
        !layout.Convert(grey, sizeof(grey), out, 3, 3) ||
        out[0] || out[8] != 255 || out[24] != 255 || out[32] ||
        out[16] < 127 || out[16] > 129 || out[36]) return false;
    return layout.Convert(red, sizeof(red), out, 3, 3) &&
           out[0] < 2 && out[1] < 2 && out[2] >= 254 && !out[36];
}

bool CheckMovie(const wchar_t* file, bool native, int w = 383, int h = 496, int frames = 8) {
    Nv12Layout layout;
    IMFSourceReader* reader = OpenReader(file, w, h, native ? &layout : nullptr);
    if (!reader) return false;
    std::vector<BYTE> out(w * h * 4 + 1);
    bool ok = false;
    for (int i = 0; i < frames; ++i) {
        IMFSample* sample = nullptr;
        DWORD flags = 0;
        HRESULT hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
                                        nullptr, &flags, nullptr, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) ok = false;
        if (!sample) break;
        IMFMediaBuffer* buffer = nullptr;
        if (SUCCEEDED(hr) && !(flags & MF_SOURCE_READERF_ERROR) &&
            (!native || !(flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) || layout.Read(reader)) &&
            SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer))) {
            BYTE* data = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buffer->Lock(&data, nullptr, &len))) {
                ok = native ? layout.Convert(data, len, out.data(), w, h) && !out.back()
                            : len >= static_cast<DWORD>(w * h * 4);
                buffer->Unlock();
            }
            buffer->Release();
        }
        sample->Release();
        if (!ok) break;
    }
    reader->Release();
    return ok;
}
}

int wmain(int argc, wchar_t** argv) {
    if (!mw4movie::CheckConversion()) return 2;
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) ||
        FAILED(MFStartup(MF_VERSION))) return 3;
    int failed = 0;
    const bool menu = argc == 5 && (!wcscmp(argv[1], L"--menu") || !wcscmp(argv[1], L"--rgb"));
    if (menu) {
        // clan_pack, IS_pack and MP3Loop at the sizes from the Wine report.
        const bool native = !wcscmp(argv[1], L"--menu");
        std::thread streams[3];
        bool results[3] = {};
        for (int i = 0; i < 3; ++i) {
            streams[i] = std::thread([&, i] {
                if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
                results[i] = mw4movie::CheckMovie(argv[i + 2], native, i == 2 ? 1226 : 512,
                                                  i == 2 ? 1587 : 682, 60);
                CoUninitialize();
            });
        }
        for (auto& t : streams) t.join();
        for (bool pass : results) if (!pass) ++failed;
    } else {
        for (int i = 1; i < argc; ++i) {
            if (!mw4movie::CheckMovie(argv[i], true)) {
                fprintf(stderr, "Failed: %S\n", argv[i]);
                ++failed;
            }
        }
    }
    printf("NV12 conversion OK. Movies tested: %d, failures: %d. msvproc loaded: %s\n",
           menu ? 3 : argc - 1, failed, GetModuleHandleW(L"msvproc.dll") ? "yes" : "no");
    MFShutdown();
    CoUninitialize();
    return failed ? 1 : 0;
}
