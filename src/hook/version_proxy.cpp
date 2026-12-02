// version.dll proxy: the Classic / Reforged graphics switch (issue #64).
//
// MW4Engine, the DirectX 11 renderer by DIMOSUS.X, is mw4hook.dll. Its own
// version.dll proxy loads it into every MW4Mercs.exe process. The packed
// 3.1c executable loads version.dll before our dinput.dll (measured
// 2026-12-01: version.dll and mw4hook.dll were both in the process when
// dinput.dll attached), so the choice has to be made here.
//
// This proxy replaces MW4Engine's. Every export jumps to Windows' own
// version.dll. In MW4Mercs.exe it loads mw4hook.dll only when mw4patch.ini
// says [graphics] renderer=reforged and the file is there; otherwise the game
// runs on its original DirectX 7 renderer (Classic), with our ddraw.dll
// proxy and display fixes. The setting is read once, at startup: switching
// takes a restart.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

extern "C" {

void* g_pfn_GetFileVersionInfoA = nullptr;
void* g_pfn_GetFileVersionInfoByHandle = nullptr;
void* g_pfn_GetFileVersionInfoExA = nullptr;
void* g_pfn_GetFileVersionInfoExW = nullptr;
void* g_pfn_GetFileVersionInfoSizeA = nullptr;
void* g_pfn_GetFileVersionInfoSizeExA = nullptr;
void* g_pfn_GetFileVersionInfoSizeExW = nullptr;
void* g_pfn_GetFileVersionInfoSizeW = nullptr;
void* g_pfn_GetFileVersionInfoW = nullptr;
void* g_pfn_VerFindFileA = nullptr;
void* g_pfn_VerFindFileW = nullptr;
void* g_pfn_VerInstallFileA = nullptr;
void* g_pfn_VerInstallFileW = nullptr;
void* g_pfn_VerLanguageNameA = nullptr;
void* g_pfn_VerLanguageNameW = nullptr;
void* g_pfn_VerQueryValueA = nullptr;
void* g_pfn_VerQueryValueW = nullptr;

#define MW4_VERSION_THUNK(name)               \
    __declspec(naked) void Proxy_##name() {   \
        __asm { jmp dword ptr[g_pfn_##name] } \
    }

MW4_VERSION_THUNK(GetFileVersionInfoA)
MW4_VERSION_THUNK(GetFileVersionInfoByHandle)
MW4_VERSION_THUNK(GetFileVersionInfoExA)
MW4_VERSION_THUNK(GetFileVersionInfoExW)
MW4_VERSION_THUNK(GetFileVersionInfoSizeA)
MW4_VERSION_THUNK(GetFileVersionInfoSizeExA)
MW4_VERSION_THUNK(GetFileVersionInfoSizeExW)
MW4_VERSION_THUNK(GetFileVersionInfoSizeW)
MW4_VERSION_THUNK(GetFileVersionInfoW)
MW4_VERSION_THUNK(VerFindFileA)
MW4_VERSION_THUNK(VerFindFileW)
MW4_VERSION_THUNK(VerInstallFileA)
MW4_VERSION_THUNK(VerInstallFileW)
MW4_VERSION_THUNK(VerLanguageNameA)
MW4_VERSION_THUNK(VerLanguageNameW)
MW4_VERSION_THUNK(VerQueryValueA)
MW4_VERSION_THUNK(VerQueryValueW)

}  // extern "C"

namespace {

#define MW4_VERSION_RESOLVE(name) \
    g_pfn_##name = reinterpret_cast<void*>(GetProcAddress(real, #name))

bool ResolveExports() {
    wchar_t path[MAX_PATH];
    const UINT len = GetSystemDirectoryW(path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH - 16) {
        return false;
    }
    wcscat_s(path, MAX_PATH, L"\\version.dll");
    HMODULE real = LoadLibraryW(path);
    if (!real) {
        return false;
    }
    MW4_VERSION_RESOLVE(GetFileVersionInfoA);
    MW4_VERSION_RESOLVE(GetFileVersionInfoByHandle);
    MW4_VERSION_RESOLVE(GetFileVersionInfoExA);
    MW4_VERSION_RESOLVE(GetFileVersionInfoExW);
    MW4_VERSION_RESOLVE(GetFileVersionInfoSizeA);
    MW4_VERSION_RESOLVE(GetFileVersionInfoSizeExA);
    MW4_VERSION_RESOLVE(GetFileVersionInfoSizeExW);
    MW4_VERSION_RESOLVE(GetFileVersionInfoSizeW);
    MW4_VERSION_RESOLVE(GetFileVersionInfoW);
    MW4_VERSION_RESOLVE(VerFindFileA);
    MW4_VERSION_RESOLVE(VerFindFileW);
    MW4_VERSION_RESOLVE(VerInstallFileA);
    MW4_VERSION_RESOLVE(VerInstallFileW);
    MW4_VERSION_RESOLVE(VerLanguageNameA);
    MW4_VERSION_RESOLVE(VerLanguageNameW);
    MW4_VERSION_RESOLVE(VerQueryValueA);
    MW4_VERSION_RESOLVE(VerQueryValueW);
    return true;
}

// Loads MW4Engine when this is the game and Reforged is chosen.
void LoadRenderer() {
    wchar_t path[MAX_PATH];
    const DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
    wchar_t* slash = (len && len < MAX_PATH) ? wcsrchr(path, L'\\') : nullptr;
    if (!slash || _wcsicmp(slash + 1, L"MW4Mercs.exe") != 0) {
        return;  // the editor, autoconfig, rundll32 (input probe)...
    }
    wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"mw4patch.ini");
    wchar_t renderer[32] = {};
    GetPrivateProfileStringW(L"graphics", L"renderer", L"classic", renderer, 32, path);
    if (_wcsicmp(renderer, L"reforged") != 0) {
        return;
    }
    wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"mw4hook.dll");
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        return;  // not installed: Classic
    }
    LoadLibraryW(path);
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        if (!ResolveExports()) {
            return FALSE;
        }
        LoadRenderer();
    }
    return TRUE;
}
