// The game's own imagehlp.dll (issue #35; AGENTS.md first-release item 9).
//
// GameOS loads <game>\assets\binaries\imagehlp.dll (2003) by full path with
// LoadLibraryA at startup (3.1c 0x00734ABE) and falls back to imagehlp.dll
// from a second folder (0x00734B24) when that fails. Once that old copy is in
// the process, every later load of "imagehlp.dll" binds to it. NVIDIA's
// display driver needs the system imagehlp.dll: with the old one, its
// DirectDraw/Direct3D hardware path does not come up, the game's device
// check fails with DDERR_NODIRECTDRAWHW and the game shows "Your current
// hardware or driver setup is not compatible" (RTX 3090 and RTX 5080; AMD is
// not affected). Renaming the file fixed it for a player; the patch changes
// no game file, so it refuses that one load instead and GameOS takes its
// fallback, Windows' imagehlp.dll, exactly as after the rename.
//
// The refusal is installed in the hook worker before GameOS loads its DLLs
// (never under the loader lock; issue #204). All the load entry points the
// game could use (LoadLibraryA/W and LoadLibraryExA/W) are covered and the
// path is matched with either slash and the 8.3 alias (issue #206).
#include "hook.h"

#include <cstring>
#include <cwchar>

namespace mw4hook {
namespace {

using LoadLibraryA_t = HMODULE(WINAPI*)(LPCSTR);
using LoadLibraryW_t = HMODULE(WINAPI*)(LPCWSTR);
using LoadLibraryExA_t = HMODULE(WINAPI*)(LPCSTR, HANDLE, DWORD);
using LoadLibraryExW_t = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
LoadLibraryA_t g_load_library_a = nullptr;
LoadLibraryW_t g_load_library_w = nullptr;
LoadLibraryExA_t g_load_library_ex_a = nullptr;
LoadLibraryExW_t g_load_library_ex_w = nullptr;

template <class Char, class Fold>
bool IsGameImagehlp(const Char* name, Fold fold, Char slash, Char backslash) {
    if (!name) {
        return false;
    }
    Char norm[1024] = {};
    size_t n = 0;
    bool terminated = false;
    __try {
        for (; n + 1 < sizeof(norm) / sizeof(norm[0]); ++n) {
            const Char c = name[n];
            if (c == 0) {
                terminated = true;
                break;
            }
            norm[n] = static_cast<Char>(c == slash ? backslash : fold(c));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (!terminated || n < 16) {
        return false;
    }
    const char kSuffixFull[] = "\\assets\\binaries\\imagehlp.dll";
    const char kSuffixShort[] = "\\assets\\binaries\\imagehl~1.dll";
    const char kRelativeFull[] = "assets\\binaries\\imagehlp.dll";
    const char kRelativeShort[] = "assets\\binaries\\imagehl~1.dll";
    auto ends = [&](const char* suffix) {
        const size_t m = strlen(suffix);
        if (m > n) {
            return false;
        }
        for (size_t i = 0; i < m; ++i) {
            const Char expected = fold(static_cast<Char>(suffix[i]));
            if (norm[n - m + i] != expected) {
                return false;
            }
        }
        return true;
    };
    auto equals = [&](const char* suffix) {
        const size_t m = strlen(suffix);
        if (m != n) {
            return false;
        }
        for (size_t i = 0; i < m; ++i) {
            if (norm[i] != fold(static_cast<Char>(suffix[i]))) {
                return false;
            }
        }
        return true;
    };
    return ends(kSuffixFull) || ends(kSuffixShort) || equals(kRelativeFull) ||
           equals(kRelativeShort);
}

bool IsGameImagehlpA(LPCSTR name) {
    return IsGameImagehlp(name, [](char c) {
        return static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }, '/', '\\');
}

bool IsGameImagehlpW(LPCWSTR name) {
    return IsGameImagehlp(name, [](wchar_t c) {
        return static_cast<wchar_t>(towlower(c));
    }, L'/', L'\\');
}

HMODULE Deny() {
    Log("imagehlp: not loading the game's own imagehlp.dll; Windows' is used instead\n");
    SetLastError(ERROR_MOD_NOT_FOUND);
    return nullptr;
}

HMODULE WINAPI Hook_LoadLibraryA(LPCSTR name) {
    if (IsGameImagehlpA(name)) {
        return Deny();
    }
    return g_load_library_a(name);
}

HMODULE WINAPI Hook_LoadLibraryW(LPCWSTR name) {
    if (IsGameImagehlpW(name)) {
        return Deny();
    }
    return g_load_library_w(name);
}

HMODULE WINAPI Hook_LoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags) {
    if (IsGameImagehlpA(name)) {
        return Deny();
    }
    return g_load_library_ex_a(name, file, flags);
}

HMODULE WINAPI Hook_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    if (IsGameImagehlpW(name)) {
        return Deny();
    }
    return g_load_library_ex_w(name, file, flags);
}

// kernel32!LoadLibrary* is a jmp [imp] stub into KernelBase on current
// Windows; follow it.
unsigned char* RealLoadLibrary(const char* export_name) {
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto* p = kernel32 ? reinterpret_cast<unsigned char*>(GetProcAddress(kernel32, export_name))
                       : nullptr;
    for (int hops = 0; p && hops < 3; ++hops) {
        if (p[0] == 0xFF && p[1] == 0x25) {  // jmp dword ptr [abs]
            p = **reinterpret_cast<unsigned char***>(p + 2);
        } else if (p[0] == 0x8B && p[1] == 0xFF && p[2] == 0xEB) {  // mov edi,edi; jmp short
            p = p + 4 + static_cast<signed char>(p[3]);
        } else if (p[0] == 0xE9) {  // jmp rel32
            p = p + 5 + *reinterpret_cast<int*>(p + 1);
        } else {
            break;
        }
    }
    return p;
}

}  // namespace

void InstallImagehlpRedirect() {
    unsigned char* target = RealLoadLibrary("LoadLibraryA");
    // mov edi,edi; push ebp; mov ebp,esp: 5 position-independent bytes.
    static const unsigned char kPrologue[] = {0x8B, 0xFF, 0x55, 0x8B, 0xEC};
    if (!target || memcmp(target, kPrologue, sizeof(kPrologue)) != 0) {
        Log("imagehlp: LoadLibraryA has an unexpected start (%p); the game's own imagehlp.dll "
            "may be used\n",
            target);
        return;
    }
    struct Site {
        const char* export_name;
        void* hook;
        void** trampoline;
        const char* label;
    };
    const Site sites[] = {
        {"LoadLibraryA", reinterpret_cast<void*>(&Hook_LoadLibraryA),
         reinterpret_cast<void**>(&g_load_library_a), "LoadLibraryA"},
        {"LoadLibraryW", reinterpret_cast<void*>(&Hook_LoadLibraryW),
         reinterpret_cast<void**>(&g_load_library_w), "LoadLibraryW"},
        {"LoadLibraryExA", reinterpret_cast<void*>(&Hook_LoadLibraryExA),
         reinterpret_cast<void**>(&g_load_library_ex_a), "LoadLibraryExA"},
        {"LoadLibraryExW", reinterpret_cast<void*>(&Hook_LoadLibraryExW),
         reinterpret_cast<void**>(&g_load_library_ex_w), "LoadLibraryExW"},
    };
    int installed = 0;
    for (const Site& site : sites) {
        unsigned char* fn = RealLoadLibrary(site.export_name);
        if (!fn || memcmp(fn, kPrologue, sizeof(kPrologue)) != 0) {
            Log("imagehlp: %s has an unexpected start (%p); not detoured\n", site.label, fn);
            continue;
        }
        if (InstallDetour(fn, sizeof(kPrologue), site.hook, site.trampoline)) {
            ++installed;
        } else {
            Log("imagehlp: %s detour FAILED\n", site.label);
        }
    }
    Log("imagehlp: %s (%d/4 load entry points)\n",
        installed ? "the game's own imagehlp.dll will not be loaded" : "detour FAILED",
        installed);
}

}  // namespace mw4hook
