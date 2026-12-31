// mw4patch.exe - MechWarrior 4: Mercenaries 3.1c modern patch (development).
//
// A single self-contained executable that:
//   1. verifies the supported 3.1c build against the core manifest,
//   2. backs up options.ini and any conflicting hook files,
//   3. patches the display configuration,
//   4. extracts the embedded dinput.dll hook, ddraw.dll frontend scaler, and
//      mw4hook.ini,
//   5. creates a windowed shortcut,
//   6. writes an install record, and supports uninstall/rollback.
//
// No game files are redistributed. The embedded payload is our own hook.
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <wincrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <thread>
#include <cstdlib>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <map>
#include <iterator>
#include <string>
#include <vector>

#include "resource.h"

namespace {

constexpr const wchar_t* kToolVersion = L"3.4.1-beta.1";
constexpr const char* kExpectedExeSha256 =
    "72bbb1ba3e5e5e7dc7607ca403f3d9aca301d0b16814a6b577bda7ec5c922b41";
constexpr const wchar_t* kGameExe = L"MW4Mercs.exe";
constexpr const wchar_t* kRecordName = L"mw4patch-install.ini";
constexpr const wchar_t* kOptionsName = L"options.ini";
constexpr const wchar_t* kOptionsBackup = L"options.ini.mw4patch-backup";
constexpr const wchar_t* kHookName = L"dinput.dll";
constexpr const wchar_t* kHookBackup = L"dinput.dll.mw4patch-backup";
constexpr const wchar_t* kDdrawName = L"ddraw.dll";
constexpr const wchar_t* kDdrawBackup = L"ddraw.dll.mw4patch-backup";
constexpr const wchar_t* kIniName = L"mw4hook.ini";
constexpr const wchar_t* kIniBackup = L"mw4hook.ini.mw4patch-backup";
// The game's own imagehlp.dll (2003) stops NVIDIA's DirectDraw hardware path
// ("Hardware Error", #35). Windows finds it on the game's DLL search path, so
// it is set aside on install and put back on uninstall (owner decision
// 2026-11-19; the only game file the patch touches).
constexpr const wchar_t* kImagehlpName = L"Assets\\Binaries\\imagehlp.dll";
constexpr const wchar_t* kImagehlpAside = L"Assets\\Binaries\\imagehlp.dll.mw4patch-disabled";
constexpr const wchar_t* kShortcutName =
    L"MechWarrior 4 Mercenaries (Windowed).lnk";
constexpr const wchar_t* kExistingShortcutName =
    L"Shortcut to MW4Mercs.exe.lnk";
constexpr const wchar_t* kExistingShortcutBackup =
    L"Shortcut to MW4Mercs.exe.lnk.mw4patch-backup";
// Upscaled movies (issue #52), played by the ddraw proxy from this folder.
// Optional component. Since 2026-12-11 they ship as one pack file next to the
// Setup exe (like the texture bundles) or downloaded by the installer, no
// longer embedded in it (owner decision: a minor patch must not carry 270 MB
// of unchanged movies).
constexpr const wchar_t* kHdDirName = L"mw4patch-hd";
// Upscaled textures (issue #69) and the 'Mech skins' normal maps (#173),
// installed from the release's separate texture bundles (owner decision
// 2026-12-11). The hook reads them from these folders (its defaults).
constexpr const wchar_t* kTexDirName = L"mw4patch-hd-textures";
constexpr const wchar_t* kNormalDirName = L"mw4patch-hd-normals";
// The files the bundles installed, one per line (uninstall removes them).
constexpr const wchar_t* kTexListName = L"mw4patch-textures.txt";
// The expected SHA-256 of each listed file ("path|sha256"), kept separate so
// mw4patch-textures.txt stays the simple one-path-per-line file tests/tools
// already read.
constexpr const wchar_t* kTexHashesName = L"mw4patch-textures.sha256";
// The packs are named by their own content version, not the patch version:
// unchanged content keeps the same file name and URL, so it is uploaded once
// (owner decision 2026-12-11). The installer accepts any pack version next
// to it and checks every file by its SHA-256.
constexpr const wchar_t* kTexBundlePrefix = L"MW4Mercs-ModernizationPatch-Textures-";
constexpr const wchar_t* kMoviePackPrefix = L"MW4Mercs-ModernizationPatch-Movies-";
// A pack that is not next to the Setup exe is downloaded from the release
// host (owner decision 2026-12-11: a painless one-exe download). The
// manifest is a tiny key=value file that lists the current pack files and
// their hashes, so a content update needs no new installer.
constexpr const wchar_t* kDownloadHost = L"dl.baakwu.com";
constexpr const wchar_t* kManifestUrl = L"https://dl.baakwu.com/mw4patch-manifest.ini";
// Upper bounds for a single texture object/file. The current approved pack's
// largest object is ~18 MB and largest installed file ~50 MB; 256 MB leaves
// room for larger future art without letting a corrupt header allocate 2 GB.
constexpr uint64_t kMaxTexObjectBytes = 256ull << 20;
constexpr uint64_t kMaxTexInstalledBytes = 256ull << 20;

// One texture file of the manifest: its path relative to the game folder
// (only under the two texture folders, '/'), its SHA-256 — which is also its
// object name — and its installed size.
struct TexFile {
    std::string path;
    std::string sha256;
    uint64_t size = 0;
};

// ---------------------------------------------------------------------------
// Console and string helpers
// ---------------------------------------------------------------------------

// The GUI installer build (MW4PATCH_GUI) sends all output to its log box
// through this sink instead of the console.
void (*g_output_sink)(const wchar_t* text) = nullptr;

void PrintTo(FILE* stream, const wchar_t* fmt, va_list args) {
    if (g_output_sink) {
        wchar_t buffer[2048];
        _vsnwprintf_s(buffer, _TRUNCATE, fmt, args);
        g_output_sink(buffer);
        return;
    }
    vfwprintf(stream, fmt, args);
    fflush(stream);
}

void Print(const wchar_t* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    PrintTo(stdout, fmt, args);
    va_end(args);
}

void PrintError(const wchar_t* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    PrintTo(stderr, fmt, args);
    va_end(args);
}

std::wstring Join(const std::wstring& dir, const wchar_t* name) {
    std::wstring result = dir;
    if (!result.empty() && result.back() != L'\\' && result.back() != L'/') {
        result += L'\\';
    }
    result += name;
    return result;
}

std::wstring Join(const std::wstring& dir, const std::wstring& name) {
    return Join(dir, name.c_str());
}

bool FileExists(const std::wstring& path) {
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool DirectoryExists(const std::wstring& path) {
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::string TrimAscii(const std::string& input) {
    size_t begin = 0;
    while (begin < input.size() &&
           (input[begin] == ' ' || input[begin] == '\t' ||
            input[begin] == '\r' || input[begin] == '\n')) {
        ++begin;
    }
    size_t end = input.size();
    while (end > begin &&
           (input[end - 1] == ' ' || input[end - 1] == '\t' ||
            input[end - 1] == '\r' || input[end - 1] == '\n')) {
        --end;
    }
    return input.substr(begin, end - begin);
}

std::string ToLowerAscii(const std::string& input) {
    std::string result = input;
    for (char& c : result) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return result;
}

bool IsHexSha256(const std::string& value) {
    if (value.size() != 64) {
        return false;
    }
    for (char c : value) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

// One file name inside a patch-owned folder (no separators, no "."/"..").
bool SafeFileComponent(const std::string& name) {
    if (name.empty() || name.size() > 200 || name == "." || name == "..") {
        return false;
    }
    for (char c : name) {
        if (static_cast<unsigned char>(c) < 0x20 || c == '/' || c == '\\' || c == ':' ||
            c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    return name.back() != ' ' && name.back() != '.';
}

bool RunningUnderWine() {
    return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
}

bool IsProcessElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elevation{};
    DWORD size = sizeof(elevation);
    const bool ok = GetTokenInformation(token, TokenElevation, &elevation, size, &size) &&
                    elevation.TokenIsElevated != 0;
    CloseHandle(token);
    return ok;
}

// Starts |exe| with the token of the desktop shell (usually Explorer), so an
// installer that was restarted as administrator does not launch the game
// elevated. Sets __COMPAT_LAYER=RunAsInvoker only if the game executable's
// requireAdministrator manifest would otherwise reject the medium token.
bool StartAsShellUser(const std::wstring& exe, const std::wstring& arguments,
                      const std::wstring& dir, DWORD* error_out) {
    if (error_out) {
        *error_out = 0;
    }
    HWND shell = GetShellWindow();
    DWORD shell_pid = 0;
    if (shell) {
        GetWindowThreadProcessId(shell, &shell_pid);
    }
    if (!shell_pid) {
        if (error_out) *error_out = ERROR_NOT_FOUND;
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shell_pid);
    HANDLE token = nullptr;
    HANDLE primary = nullptr;
    bool ok = false;
    if (process &&
        OpenProcessToken(process, TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY, &token) &&
        DuplicateTokenEx(token, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary,
                         &primary)) {
        std::wstring command = L"\"" + exe + L"\"";
        if (!arguments.empty()) {
            command += L" " + arguments;
        }
        auto run = [&](bool compat_layer, DWORD* last_error) -> bool {
            wchar_t old_value[128] = {};
            const bool had_old = compat_layer &&
                                 GetEnvironmentVariableW(L"__COMPAT_LAYER", old_value, 128) != 0;
            if (compat_layer) {
                SetEnvironmentVariableW(L"__COMPAT_LAYER", L"RunAsInvoker");
            }
            std::vector<wchar_t> mutable_command(command.begin(), command.end());
            mutable_command.push_back(L'\0');
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            PROCESS_INFORMATION pi{};
            const BOOL started = CreateProcessWithTokenW(
                primary, 0, exe.c_str(), mutable_command.data(), 0, nullptr, dir.c_str(),
                &startup, &pi);
            const DWORD err = started ? 0 : GetLastError();
            if (compat_layer) {
                SetEnvironmentVariableW(L"__COMPAT_LAYER", had_old ? old_value : nullptr);
            }
            if (started) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                return true;
            }
            if (last_error) *last_error = err;
            return false;
        };
        DWORD err = 0;
        ok = run(false, &err);
        if (!ok && err == ERROR_ELEVATION_REQUIRED) {
            ok = run(true, &err);  // game exe asks for admin; start it medium
        }
        if (!ok && error_out) *error_out = err;
    } else if (error_out) {
        *error_out = GetLastError();
    }
    if (primary) CloseHandle(primary);
    if (token) CloseHandle(token);
    if (process) CloseHandle(process);
    return ok;
}

std::wstring Utf8ToWide(const std::string& input) {
    if (input.empty()) {
        return std::wstring();
    }
    int size = MultiByteToWideChar(CP_UTF8, 0, input.c_str(),
                                   static_cast<int>(input.size()), nullptr, 0);
    std::wstring result(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, input.c_str(),
                        static_cast<int>(input.size()), &result[0], size);
    return result;
}

std::string WideToUtf8(const std::wstring& input) {
    if (input.empty()) {
        return std::string();
    }
    int size = WideCharToMultiByte(CP_UTF8, 0, input.c_str(),
                                   static_cast<int>(input.size()), nullptr, 0,
                                   nullptr, nullptr);
    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, input.c_str(),
                        static_cast<int>(input.size()), &result[0], size,
                        nullptr, nullptr);
    return result;
}

std::string HexEncode(const BYTE* data, DWORD size) {
    static const char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(size * 2);
    for (DWORD i = 0; i < size; ++i) {
        result.push_back(digits[data[i] >> 4]);
        result.push_back(digits[data[i] & 0x0F]);
    }
    return result;
}

std::wstring IsoUtcNow() {
    SYSTEMTIME time;
    GetSystemTime(&time);
    wchar_t buffer[64];
    swprintf_s(buffer, L"%04u-%02u-%02uT%02u:%02u:%02uZ", time.wYear,
               time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
    return buffer;
}

// ---------------------------------------------------------------------------
// File helpers
// ---------------------------------------------------------------------------

bool ReadFileAll(const std::wstring& path, std::vector<BYTE>& out) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart > 0x7FFFFFFF) {
        CloseHandle(file);
        return false;
    }
    out.resize(static_cast<size_t>(size.QuadPart));
    size_t offset = 0;
    while (offset < out.size()) {
        DWORD read = 0;
        DWORD chunk = static_cast<DWORD>(
            std::min<size_t>(out.size() - offset, 1 << 20));
        if (!ReadFile(file, out.data() + offset, chunk, &read, nullptr) ||
            read == 0) {
            CloseHandle(file);
            return false;
        }
        offset += read;
    }
    CloseHandle(file);
    return true;
}

bool WriteFileAll(const std::wstring& path, const void* data, size_t size,
                  DWORD disposition = CREATE_ALWAYS) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    const BYTE* bytes = static_cast<const BYTE*>(data);
    size_t offset = 0;
    while (offset < size) {
        DWORD written = 0;
        DWORD chunk =
            static_cast<DWORD>(std::min<size_t>(size - offset, 1 << 20));
        if (!WriteFile(file, bytes + offset, chunk, &written, nullptr) ||
            written == 0) {
            CloseHandle(file);
            if (disposition == CREATE_NEW) {
                DeleteFileW(path.c_str());
            }
            return false;
        }
        offset += written;
    }
    const bool flushed = FlushFileBuffers(file) != FALSE;
    CloseHandle(file);
    if (!flushed && disposition == CREATE_NEW) DeleteFileW(path.c_str());
    return flushed;
}

bool CopyFileTo(const std::wstring& source, const std::wstring& target) {
    return CopyFileW(source.c_str(), target.c_str(), FALSE) != FALSE;
}

bool LoadResourceBytes(int id, std::vector<BYTE>& out) {
    HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (!resource) {
        return false;
    }
    DWORD size = SizeofResource(nullptr, resource);
    HGLOBAL handle = LoadResource(nullptr, resource);
    if (!handle) {
        return false;
    }
    const void* data = LockResource(handle);
    if (!data || size == 0) {
        return false;
    }
    out.assign(static_cast<const BYTE*>(data),
               static_cast<const BYTE*>(data) + size);
    return true;
}

// ---------------------------------------------------------------------------
// SHA-256
// ---------------------------------------------------------------------------

bool Sha256Bytes(const void* data, size_t size, std::string& hex) {
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    bool ok = false;
    if (CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES,
                             CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) {
            if (CryptHashData(hash, static_cast<const BYTE*>(data),
                              static_cast<DWORD>(size), 0)) {
                BYTE digest[32];
                DWORD length = sizeof(digest);
                if (CryptGetHashParam(hash, HP_HASHVAL, digest, &length, 0)) {
                    hex = HexEncode(digest, length);
                    ok = true;
                }
            }
            CryptDestroyHash(hash);
        }
        CryptReleaseContext(provider, 0);
    }
    return ok;
}

bool Sha256File(const std::wstring& path, std::string& hex) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    bool ok = false;
    if (CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES,
                             CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) {
            std::vector<BYTE> buffer(1 << 20);
            ok = true;
            for (;;) {
                DWORD read = 0;
                if (!ReadFile(file, buffer.data(),
                              static_cast<DWORD>(buffer.size()), &read,
                              nullptr)) {
                    if (GetLastError() == ERROR_HANDLE_EOF) {
                        break;
                    }
                    ok = false;
                    break;
                }
                if (read == 0) {
                    break;
                }
                if (!CryptHashData(hash, buffer.data(), read, 0)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                BYTE digest[32];
                DWORD length = sizeof(digest);
                if (CryptGetHashParam(hash, HP_HASHVAL, digest, &length, 0)) {
                    hex = HexEncode(digest, length);
                } else {
                    ok = false;
                }
            }
            CryptDestroyHash(hash);
        }
        CryptReleaseContext(provider, 0);
    }
    CloseHandle(file);
    return ok;
}

// ---------------------------------------------------------------------------
// Manifest verification
// ---------------------------------------------------------------------------

struct VerifyResult {
    int verified = 0;
    int missing = 0;
    int mismatch = 0;
    bool Ok() const { return missing == 0 && mismatch == 0; }
};

VerifyResult VerifyCoreFiles(const std::wstring& install, bool verbose) {
    VerifyResult result;
    std::vector<BYTE> manifest;
    if (!LoadResourceBytes(IDR_CORE_MANIFEST, manifest)) {
        PrintError(L"error: embedded core manifest is missing\n");
        result.mismatch = 1;
        return result;
    }

    std::string text(manifest.begin(), manifest.end());
    size_t line_start = 0;
    int entries = 0;
    while (line_start <= text.size()) {
        size_t line_end = text.find('\n', line_start);
        if (line_end == std::string::npos) {
            line_end = text.size();
        }
        std::string line = TrimAscii(text.substr(line_start, line_end - line_start));
        line_start = line_end + 1;
        if (line.empty() || line[0] == '#') {
            continue;
        }
        size_t space = line.find(' ');
        if (space == std::string::npos) {
            continue;
        }
        std::string expected = ToLowerAscii(line.substr(0, space));
        std::string relative = line.substr(space + 1);
        while (!relative.empty() &&
               (relative[0] == ' ' || relative[0] == '*')) {
            relative.erase(relative.begin());
        }
        std::replace(relative.begin(), relative.end(), '/', '\\');
        ++entries;

        std::wstring path = Join(install, Utf8ToWide(relative));
        if (!FileExists(path)) {
            ++result.missing;
            Print(L"  missing : %ls\n", path.c_str());
            continue;
        }
        std::string actual;
        if (!Sha256File(path, actual)) {
            ++result.mismatch;
            Print(L"  hash err: %ls\n", path.c_str());
            continue;
        }
        if (actual != expected) {
            ++result.mismatch;
            Print(L"  mismatch: %ls\n", path.c_str());
            Print(L"            expected %hs\n", expected.c_str());
            Print(L"            actual   %hs\n", actual.c_str());
        } else {
            ++result.verified;
            if (verbose) {
                Print(L"  ok      : %ls\n", relative.c_str());
            }
        }
    }

    Print(L"Core manifest: %d verified, %d missing, %d mismatch (%d entries)\n",
          result.verified, result.missing, result.mismatch, entries);
    return result;
}

// ---------------------------------------------------------------------------
// Key/value install record
// ---------------------------------------------------------------------------

bool ReadKeyValueFile(const std::wstring& path,
                      std::map<std::string, std::string>& values) {
    std::vector<BYTE> data;
    if (!ReadFileAll(path, data)) {
        return false;
    }
    std::string text(data.begin(), data.end());
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string line = TrimAscii(text.substr(start, end - start));
        start = end + 1;
        if (line.empty() || line[0] == '#' || line[0] == '[') {
            continue;
        }
        size_t equals = line.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        values[TrimAscii(line.substr(0, equals))] =
            TrimAscii(line.substr(equals + 1));
    }
    return true;
}

std::string RecordText(const std::map<std::string, std::string>& values) {
    std::string text;
    for (const auto& pair : values) {
        text += pair.first;
        text += '=';
        text += pair.second;
        text += "\r\n";
    }
    return text;
}

// ---------------------------------------------------------------------------
// options.ini display patch
// ---------------------------------------------------------------------------

bool IsSectionLine(const std::string& line, std::string& name) {
    std::string trimmed = TrimAscii(line);
    if (trimmed.size() < 2 || trimmed.front() != '[' ||
        trimmed.back() != ']') {
        return false;
    }
    name = ToLowerAscii(TrimAscii(trimmed.substr(1, trimmed.size() - 2)));
    return true;
}

void ReplaceAll(std::string& text, const std::string& from,
                const std::string& to) {
    size_t position = 0;
    while ((position = text.find(from, position)) != std::string::npos) {
        text.replace(position, from.size(), to);
        position += to.size();
    }
}

// The game shows "Your current hardware or driver setup is not compatible"
// when options.ini has unusable display values (videodriverindex=-1,
// screenwidth=0, bitdepth=65535 were seen). A first install writes the
// known-good keys below; an update (repairOnly) keeps the player's choices
// and only replaces keys that are missing or invalid. repaired counts them.
bool ValidDisplayValue(const std::string& key, const std::string& value) {
    if (key == "windowed") {
        return true;  // read by the hook; anything else means on
    }
    if (value.empty() || value.size() > 6) {
        return false;
    }
    for (char c : value) {
        if (c < '0' || c > '9') {
            return false;  // also rejects negative numbers
        }
    }
    const int number = std::atoi(value.c_str());
    if (key == "videodriverindex") {
        return number <= 15;
    }
    if (key == "screenwidth" || key == "screenheight") {
        return number >= 480 && number <= 16384;
    }
    if (key == "bitdepth") {
        return number == 16 || number == 32;
    }
    return true;
}

bool PatchOptionsIni(const std::wstring& install, std::wstring& error, bool repairOnly = false,
                     int* repaired = nullptr) {
    if (repaired) {
        *repaired = 0;
    }
    const std::wstring path = Join(install, kOptionsName);
    std::string text;
    if (FileExists(path)) {
        std::vector<BYTE> data;
        if (!ReadFileAll(path, data)) {
            error = L"could not read options.ini";
            return false;
        }
        text.assign(data.begin(), data.end());
    } else {
        std::vector<BYTE> templateData;
        if (!LoadResourceBytes(IDR_OPTIONS_TEMPLATE, templateData)) {
            error = L"embedded options.ini template is missing";
            return false;
        }
        text.assign(templateData.begin(), templateData.end());
        ReplaceAll(text, "{{VIDEODRIVERINDEX}}", "0");
        ReplaceAll(text, "{{WIDTH}}", "1024");
        ReplaceAll(text, "{{HEIGHT}}", "768");
        ReplaceAll(text, "{{BITDEPTH}}", "32");
        const std::wstring temp = path + L".mw4patch-new";
        if (!WriteFileAll(temp, text.data(), text.size()) ||
            !MoveFileExW(temp.c_str(), path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(temp.c_str());
            error = L"could not create options.ini";
            return false;
        }
        return true;
    }

    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
        if (end == text.size()) {
            break;
        }
        start = end + 1;
    }

    std::vector<std::pair<std::string, std::string>> wanted = {
        {"videodriverindex", "0"},
        {"screenwidth", "1024"},
        {"screenheight", "768"},
        {"bitdepth", "32"},
        // Options > Video > Windowed (read by the hook; default on).
        {"windowed", "true"}};
    if (!repairOnly) {
        // The game's own quality settings at their highest (owner,
        // 2026-12-08: every current PC runs the original at maximum). The
        // values of autoconfig_MERCS.exe's Ultra High (templates/options.ini)
        // with anti-aliasing on; an update keeps the player's own values.
        const std::pair<std::string, std::string> quality[] = {
            {"detailtexture", "true"}, {"multitexture", "true"},    {"lightmaps", "true"},
            {"culturals", "true"},     {"noblend", "false"},        {"antialias", "true"},
            {"vertexlighting", "true"}, {"simplelighting", "false"}, {"mipbias", "0"},
            {"shadowmode", "2"},       {"fancywater", "true"},      {"movietextures", "true"},
            {"maxlights", "8"},        {"compositing", "3"},        {"effectlod", "0.000000"},
            {"lod", "-25000.000000"},  {"loadradius", "4"},         {"useextendedvisibility", "1"}};
        wanted.insert(wanted.end(), std::begin(quality), std::end(quality));
    }
    std::vector<bool> done(wanted.size(), false);

    int sectionStart = -1;
    int sectionEnd = -1;
    for (size_t i = 0; i < lines.size(); ++i) {
        std::string name;
        if (IsSectionLine(lines[i], name) && name == "graphics options") {
            sectionStart = static_cast<int>(i);
            sectionEnd = static_cast<int>(lines.size());
            for (size_t j = i + 1; j < lines.size(); ++j) {
                if (IsSectionLine(lines[j], name)) {
                    sectionEnd = static_cast<int>(j);
                    break;
                }
            }
            break;
        }
    }

    if (sectionStart < 0) {
        if (!lines.empty() && !lines.back().empty()) {
            lines.push_back(std::string());
        }
        lines.push_back("[graphics options]");
        for (const auto& pair : wanted) {
            lines.push_back(pair.first + "=" + pair.second);
        }
        if (repaired) {
            *repaired = static_cast<int>(wanted.size()) - 1;
        }
    } else {
        for (int i = sectionStart + 1; i < sectionEnd; ++i) {
            std::string line = TrimAscii(lines[i]);
            size_t equals = line.find('=');
            if (equals == std::string::npos) {
                continue;
            }
            std::string key = ToLowerAscii(TrimAscii(line.substr(0, equals)));
            for (size_t w = 0; w < wanted.size(); ++w) {
                if (key == wanted[w].first) {
                    const std::string value = ToLowerAscii(TrimAscii(line.substr(equals + 1)));
                    if (!repairOnly || !ValidDisplayValue(key, value)) {
                        if (repairOnly && repaired) {
                            ++*repaired;
                        }
                        lines[i] = wanted[w].first + "=" + wanted[w].second;
                    }
                    done[w] = true;
                    break;
                }
            }
        }
        std::vector<std::string> missing;
        for (size_t w = 0; w < wanted.size(); ++w) {
            if (!done[w]) {
                missing.push_back(wanted[w].first + "=" + wanted[w].second);
                if (repairOnly && repaired && wanted[w].first != "windowed") {
                    ++*repaired;
                }
            }
        }
        if (!missing.empty()) {
            lines.insert(lines.begin() + sectionEnd, missing.begin(),
                         missing.end());
        }
    }

    if (repairOnly && repaired && *repaired == 0) {
        return true;  // nothing invalid: leave the file as it is
    }
    std::string output;
    for (const auto& line : lines) {
        output += line;
        output += "\r\n";
    }
    const std::wstring temp = path + L".mw4patch-new";
    if (!WriteFileAll(temp, output.data(), output.size()) ||
        !MoveFileExW(temp.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp.c_str());
        error = L"could not write options.ini";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Shortcut
// ---------------------------------------------------------------------------

bool CreateWindowedShortcut(const std::wstring& install,
                            const wchar_t* link_name, std::wstring& error) {
    const std::wstring exe = Join(install, kGameExe);
    const std::wstring linkPath = Join(install, link_name);

    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                  reinterpret_cast<void**>(&link));
    if (FAILED(hr) || !link) {
        error = L"could not create the shell link";
        return false;
    }

    link->SetPath(exe.c_str());
    link->SetArguments(L"-window");
    link->SetWorkingDirectory(install.c_str());
    link->SetIconLocation(exe.c_str(), 0);
    link->SetDescription(L"MechWarrior 4: Mercenaries (windowed)");

    IPersistFile* file = nullptr;
    hr = link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file));
    if (SUCCEEDED(hr) && file) {
        hr = file->Save(linkPath.c_str(), TRUE);
        file->Release();
    } else {
        hr = E_FAIL;
    }
    link->Release();

    if (FAILED(hr)) {
        error = L"could not save the windowed shortcut";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Process check
// ---------------------------------------------------------------------------

bool IsGameRunning() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool running = false;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, kGameExe) == 0) {
                running = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return running;
}

// ---------------------------------------------------------------------------
// Install / uninstall
// ---------------------------------------------------------------------------

// A short-lived undo copy belongs to this run, independently of the
// permanent backups which uninstall restores. Never replace an earlier
// recovery file. Allocate all path strings before the first filesystem edit.
struct FileChange {
    std::wstring target, backup;
    bool saved = false;
    bool installed = false;

    bool Save(const std::wstring& path, bool move) {
        target = path;
        backup = path + L".mw4patch-old";
        const DWORD attr = GetFileAttributesW(target.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            const DWORD error = GetLastError();
            return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
        }
        if (attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        saved = move ? MoveFileExW(target.c_str(), backup.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE
                     : CopyFileW(target.c_str(), backup.c_str(), TRUE) != FALSE;
        return saved;
    }

    bool Replace(const std::wstring& path, const std::wstring& temp) {
        if (!Save(path, true)) return false;
        installed = MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE;
        return installed;
    }

    bool Undo() const {
        if (saved) {
            if (!MoveFileExW(backup.c_str(), target.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                PrintError(L"error: could not restore %ls (Windows error %lu). "
                           L"Recovery copy: %ls\n", target.c_str(), GetLastError(), backup.c_str());
                return false;
            }
        } else if (installed && !DeleteFileW(target.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
            PrintError(L"error: could not remove %ls during rollback\n", target.c_str());
            return false;
        }
        return true;
    }

    void Commit() const {
        if (saved && !DeleteFileW(backup.c_str())) {
            PrintError(L"warning: could not remove recovery copy %ls\n", backup.c_str());
        }
    }
};

struct RollbackState {
    bool shortcutWritten = false;
    bool existingShortcutWritten = false;
    bool existingShortcutBackup = false;
    bool imagehlpSetAside = false;
    bool hdDirCreated = false;
    std::vector<FileChange> files;
    std::vector<FileChange> textures;

    bool Replace(const std::wstring& path, const std::wstring& temp) {
        files.emplace_back();
        return files.back().Replace(path, temp);
    }

    // Options and shell shortcuts are edited by APIs which write in place.
    bool BeforeEdit(const std::wstring& path) {
        files.emplace_back();
        if (!files.back().Save(path, false)) return false;
        files.back().installed = true;
        return true;
    }

    void Commit() const {
        for (const auto& change : files) change.Commit();
        for (const auto& change : textures) change.Commit();
    }
};

struct PendingFile {
    std::wstring temp;

    ~PendingFile() {
        if (!temp.empty()) DeleteFileW(temp.c_str());
    }

    bool Stage(const std::wstring& path, const std::string& text) {
        std::wstring name = path + L".mw4patch-new-" + std::to_wstring(GetCurrentProcessId());
        if (!WriteFileAll(name, text.data(), text.size(), CREATE_NEW)) return false;
        temp.swap(name);
        return true;
    }

    bool Install(RollbackState& state, const std::wstring& path) {
        if (!state.Replace(path, temp)) return false;
        temp.clear();
        return true;
    }
};

// Sets the game's imagehlp.dll aside (see kImagehlpName). Returns true when
// it is aside now (moved now, or by an earlier install).
bool SetAsideImagehlp(const std::wstring& install, bool* moved_now) {
    *moved_now = false;
    const std::wstring path = Join(install, kImagehlpName);
    const std::wstring aside = Join(install, kImagehlpAside);
    if (!FileExists(path)) {
        return FileExists(aside);
    }
    if (FileExists(aside)) {
        // Set aside before and restored since (e.g. by hand): keep the copy
        // already aside and remove this one only if it is identical.
        std::string a, b;
        if (Sha256File(path, a) && Sha256File(aside, b) && a == b &&
            DeleteFileW(path.c_str())) {
            *moved_now = true;
            return true;
        }
        return false;
    }
    if (!MoveFileExW(path.c_str(), aside.c_str(), MOVEFILE_WRITE_THROUGH)) {
        return false;
    }
    *moved_now = true;
    return true;
}

// Puts it back (uninstall, rollback).
bool RestoreImagehlp(const std::wstring& install) {
    const std::wstring path = Join(install, kImagehlpName);
    const std::wstring aside = Join(install, kImagehlpAside);
    if (!FileExists(aside) || FileExists(path)) {
        return false;
    }
    return MoveFileExW(aside.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool UndoTextures(const std::wstring& install, const std::vector<FileChange>& textures) {
    bool ok = true;
    if (!textures.empty()) {
        std::vector<std::wstring> dirs;
        for (const FileChange& change : textures) {
            if (!change.Undo()) ok = false;
            const size_t slash = change.target.find_last_of(L'\\');
            if (slash != std::wstring::npos) {
                dirs.push_back(change.target.substr(0, slash));
            }
        }
        std::sort(dirs.begin(), dirs.end());
        dirs.erase(std::unique(dirs.begin(), dirs.end()), dirs.end());
        std::sort(dirs.begin(), dirs.end(),
                  [](const std::wstring& a, const std::wstring& b) { return a.size() > b.size(); });
        for (const std::wstring& dir : dirs) {
            RemoveDirectoryW(dir.c_str());  // only when empty
        }
        for (const wchar_t* top : {kTexDirName, kNormalDirName}) {
            RemoveDirectoryW(Join(install, top).c_str());
        }
    }
    return ok;
}

void Rollback(const std::wstring& install, const RollbackState& state) {
    Print(L"Rolling back...\n");
    bool ok = true;
    for (auto it = state.files.rbegin(); it != state.files.rend(); ++it) {
        if (!it->Undo()) ok = false;
    }
    if (state.hdDirCreated) {
        RemoveDirectoryW(Join(install, kHdDirName).c_str());  // only when empty
    }
    if (!UndoTextures(install, state.textures)) ok = false;
    if (state.imagehlpSetAside && !RestoreImagehlp(install)) {
        PrintError(L"error: could not restore %ls from %ls\n", kImagehlpName, kImagehlpAside);
        ok = false;
    }
    Print(ok ? L"Rollback complete.\n" : L"Rollback incomplete. Check the errors above.\n");
}

bool PromptYesNo(const wchar_t* question) {
    Print(L"%ls [y/N] ", question);
    wchar_t buffer[32] = {};
    if (!fgetws(buffer, 32, stdin)) {
        return false;
    }
    return buffer[0] == L'y' || buffer[0] == L'Y';
}

// A value in an installed mw4hook.ini: its number, or -1 when there is no
// such file or key.
int InstalledIniInt(const std::wstring& install, const wchar_t* section, const wchar_t* key) {
    const std::wstring path = Join(install, kIniName);
    if (!FileExists(path)) {
        return -1;
    }
    return static_cast<int>(GetPrivateProfileIntW(section, key, -1, path.c_str()));
}

// [controls] mw5: MechWarrior 5-style controls.
int InstalledMw5(const std::wstring& install) {
    return InstalledIniInt(install, L"controls", L"mw5");
}

// [campaign] full_company: 7 lancemates in campaign missions (issue #21).
int InstalledFullCompany(const std::wstring& install) {
    return InstalledIniInt(install, L"campaign", L"full_company");
}

int InstalledSolaris(const std::wstring& install) {
    return InstalledIniInt(install, L"campaign", L"solaris_full_strength");
}

bool PilotPortraitsEnabled(const std::wstring& install) {
    // Older installs always used the portraits supplied with HD textures.
    return InstalledIniInt(install, L"graphics", L"pilot_portraits") != 0;
}

// The upscaled textures (issue #69): 1 / 0 from the install record, -1 when
// the patch is not installed or the record predates them.
int InstalledHdTextures(const std::wstring& install) {
    std::map<std::string, std::string> record;
    if (!ReadKeyValueFile(Join(install, kRecordName), record)) {
        return -1;
    }
    auto it = record.find("hd_textures");
    return it == record.end() ? -1 : (it->second == "1" ? 1 : 0);
}

// The upscaled movies component (issue #52): 1 / 0 from the install record,
// -1 when the patch is not installed or the record predates the option.
int InstalledHdMovies(const std::wstring& install) {
    std::map<std::string, std::string> record;
    if (!ReadKeyValueFile(Join(install, kRecordName), record)) {
        return -1;
    }
    auto it = record.find("hd_movies");
    return it == record.end() ? -1 : (it->second == "1" ? 1 : 0);
}

// Removes the movies a record lists as the patch's (when they still match),
// and the folder when the patch created it and it is empty now. The player's
// own files in mw4patch-hd are never touched.
void RemoveRecordedMovies(const std::wstring& install,
                          const std::map<std::string, std::string>& record) {
    const std::wstring dir = Join(install, kHdDirName);
    int removed = 0;
    for (const auto& pair : record) {
        if (pair.first.rfind("movie.", 0) != 0) {
            continue;
        }
        const std::string name = pair.first.substr(6);
        if (!SafeFileComponent(name) || !IsHexSha256(pair.second)) {
            PrintError(L"warning: ignoring invalid movie record entry\n");
            continue;
        }
        const std::wstring path = Join(dir, Utf8ToWide(name));
        std::string actual;
        if (FileExists(path) && Sha256File(path, actual) && actual == pair.second &&
            DeleteFileW(path.c_str())) {
            ++removed;
        }
    }
    auto created = record.find("hd_dir_created");
    if (created != record.end() && created->second == "1") {
        RemoveDirectoryW(dir.c_str());  // only when empty
    }
    if (removed) {
        Print(L"Removed %d upscaled movie(s)\n", removed);
    }
}

// Match whole INI lines, ignoring case and surrounding whitespace like
// GetPrivateProfileInt. Never match a section mentioned in a comment.
void SetIniValue(std::string& text, const std::string& section, const std::string& key,
                 const std::string& value, bool onlyMissing = false) {
    const std::string header = "[" + section + "]";
    const std::string setting = key + "=" + value;
    bool inside = false;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        const std::string line = TrimAscii(text.substr(pos, end - pos));
        if (!line.empty() && line[0] == '[') {
            if (inside) break;
            inside = ToLowerAscii(line) == header;
        } else if (inside) {
            const size_t equals = line.find('=');
            if (equals != std::string::npos &&
                ToLowerAscii(TrimAscii(line.substr(0, equals))) == key) {
                if (!onlyMissing) {
                    if (end > pos && text[end - 1] == '\r') --end;
                    text.replace(pos, end - pos, setting);
                }
                return;
            }
        }
        pos = end < text.size() ? end + 1 : end;
    }
    std::string addition;
    if (pos && text[pos - 1] != '\n') addition = "\r\n";
    if (!inside) addition += "\r\n" + header + "\r\n";
    text.insert(pos, addition + setting + "\r\n");
}

void ApplyGraphicsDefaults(std::string& text) {
    SetIniValue(text, "graphics", "backend", "d3d11");
    // The pre-3.0 INI had neither key. Keep explicit player choices.
    SetIniValue(text, "graphics", "lighting", "1", true);
    SetIniValue(text, "graphics", "antialias", "4", true);
}

// ---------------------------------------------------------------------------
// Upscaled texture bundles (issue #69; owner decision 2026-12-11)
// ---------------------------------------------------------------------------
// About 11 GB of textures and normal maps: too large for the installer exe
// and for one GitHub release file (2 GB at most). The release carries them as
//   MW4Mercs-ModernizationPatch-Textures-<version>-<k>of<n>.mw4tex
// next to the Setup exe. Each part holds whole files, each compressed on its
// own with Windows' LZMS (cabinet.dll, Windows 8 and later) and checked by its
// SHA-256 when installed:
//   header, 64 bytes: "MW4TEX01", u32 part (1-based), u32 parts,
//     u8 bundle id[16], u32 entries in this part, u32 entries in all parts,
//     u64 bytes installed by all parts, u64 size of this part file, u64 0
//   entry: u16 path length, u8 kind (0 stored, 1 LZMS, 2 a copy of the file
//     its data names), u8 0, u64 size, u64 data size, u8 sha256[32],
//     path (UTF-8, '/', relative to the game folder), data
// Built by `mw4patch.exe bundle` (tools/New-Mw4TextureBundles.ps1). The id
// is a hash of every path and its content, so an update with the same
// textures leaves the installed ones as they are.

constexpr char kTexMagic[8] = {'M', 'W', '4', 'T', 'E', 'X', '0', '1'};
constexpr size_t kTexHeaderSize = 64;
constexpr size_t kTexEntryFixed = 2 + 1 + 1 + 8 + 8 + 32;
constexpr uint64_t kTexPartLimit = 2000000000ull;  // GitHub: under 2 GiB a file
constexpr DWORD kLzms = 5;                         // COMPRESS_ALGORITHM_LZMS

// One texture file as its own object (3.0.3, owner decision 2026-12-12):
// the file's SHA-256 is its name, textures\<sha> in the mirror next to the
// installer and textures/<sha> on the host, so unchanged content keeps the
// same object and an update takes only the files that really changed:
//   header, 20 bytes: "MW4FIL01", u32 kind (0 stored, 1 LZMS), u64 size,
//   then the file whole, compressed on its own.
constexpr char kTexObjMagic[8] = {'M', 'W', '4', 'F', 'I', 'L', '0', '1'};
constexpr size_t kTexObjHeaderSize = 20;

// The Compression API, loaded at run time (the installer itself still starts
// on Windows 7; only the textures need it).
struct CabinetApi {
    BOOL(WINAPI* CreateCompressor)(DWORD, void*, void**) = nullptr;
    BOOL(WINAPI* Compress)(void*, const void*, SIZE_T, void*, SIZE_T, SIZE_T*) = nullptr;
    BOOL(WINAPI* CloseCompressor)(void*) = nullptr;
    BOOL(WINAPI* CreateDecompressor)(DWORD, void*, void**) = nullptr;
    BOOL(WINAPI* Decompress)(void*, const void*, SIZE_T, void*, SIZE_T, SIZE_T*) = nullptr;
    BOOL(WINAPI* CloseDecompressor)(void*) = nullptr;
    bool ok = false;
};

template <typename F>
void LoadProc(HMODULE module, const char* name, F* out) {
    *out = reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(module, name)));
}

const CabinetApi& Cabinet() {
    static const CabinetApi api = [] {
        CabinetApi a;
        wchar_t system[MAX_PATH] = {};
        GetSystemDirectoryW(system, MAX_PATH);
        HMODULE m = LoadLibraryW(Join(system, L"cabinet.dll").c_str());
        if (m) {
            LoadProc(m, "CreateCompressor", &a.CreateCompressor);
            LoadProc(m, "Compress", &a.Compress);
            LoadProc(m, "CloseCompressor", &a.CloseCompressor);
            LoadProc(m, "CreateDecompressor", &a.CreateDecompressor);
            LoadProc(m, "Decompress", &a.Decompress);
            LoadProc(m, "CloseDecompressor", &a.CloseDecompressor);
        }
        a.ok = a.CreateCompressor && a.Compress && a.CloseCompressor && a.CreateDecompressor &&
               a.Decompress && a.CloseDecompressor;
        return a;
    }();
    return api;
}

bool Sha256Digest(const void* data, size_t size, BYTE digest[32]) {
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    bool ok = false;
    if (CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) {
            DWORD length = 32;
            ok = CryptHashData(hash, static_cast<const BYTE*>(data), static_cast<DWORD>(size), 0) &&
                 CryptGetHashParam(hash, HP_HASHVAL, digest, &length, 0) && length == 32;
            CryptDestroyHash(hash);
        }
        CryptReleaseContext(provider, 0);
    }
    return ok;
}

template <typename T>
T GetLe(const BYTE* p) {
    T v;
    memcpy(&v, p, sizeof(T));
    return v;
}

template <typename T>
void PutLe(BYTE* p, T v) {
    memcpy(p, &v, sizeof(T));
}

bool ReadExact(HANDLE file, void* buffer, size_t size) {
    BYTE* p = static_cast<BYTE*>(buffer);
    while (size) {
        DWORD got = 0;
        if (!ReadFile(file, p, static_cast<DWORD>(std::min<size_t>(size, 1 << 24)), &got, nullptr) ||
            got == 0) {
            return false;
        }
        p += got;
        size -= got;
    }
    return true;
}

bool WriteExact(HANDLE file, const void* data, size_t size) {
    const BYTE* p = static_cast<const BYTE*>(data);
    while (size) {
        DWORD put = 0;
        if (!WriteFile(file, p, static_cast<DWORD>(std::min<size_t>(size, 1 << 24)), &put, nullptr) ||
            put == 0) {
            return false;
        }
        p += put;
        size -= put;
    }
    return true;
}

// Without WriteFileAll's flush: thousands of texture files.
bool WriteFileQuick(const std::wstring& path, const void* data, size_t size) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    const bool ok = WriteExact(file, data, size);
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(path.c_str());
    }
    return ok;
}

// A bundle path is installed only into the two texture folders.
bool SafeTexPath(const std::string& path) {
    if (path.empty() || path.size() > 200 || path.back() == '/') {
        return false;
    }
    if (path.rfind("mw4patch-hd-textures/", 0) != 0 && path.rfind("mw4patch-hd-normals/", 0) != 0) {
        return false;
    }
    if (path.find("..") != std::string::npos || path.find(':') != std::string::npos ||
        path.find('\\') != std::string::npos || path.find("//") != std::string::npos) {
        return false;
    }
    for (char c : path) {
        if (static_cast<unsigned char>(c) < 0x20) {
            return false;
        }
    }
    return true;
}

// "mw4patch-hd-textures/compost/x/c0.dds" -> L"mw4patch-hd-textures\\compost\\x\\c0.dds"
std::wstring TexRelative(const std::string& path) {
    std::wstring w = Utf8ToWide(path);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    return w;
}

// Creates the folders between the game folder and a file in it.
bool EnsureParentDirs(const std::wstring& install, const std::wstring& full) {
    size_t pos = install.size() + 1;
    for (;;) {
        const size_t slash = full.find(L'\\', pos);
        if (slash == std::wstring::npos) {
            return true;
        }
        const std::wstring dir = full.substr(0, slash);
        if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            return false;
        }
        pos = slash + 1;
    }
}

std::wstring FileNameOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

bool StageTextureList(const std::wstring& install, const std::string& id,
                      const std::vector<TexFile>& files, PendingFile& list, PendingFile& sidecar) {
    std::string text = "# MechWarrior 4 Mercenaries Modernization Patch: upscaled textures, set "
                       "digest " + id + "; uninstall removes these files\r\n";
    std::string hashes = "# SHA-256 of each installed upscaled texture file: path|sha256\r\n";
    for (const TexFile& f : files) {
        text += f.path + "\r\n";
        hashes += f.path + "|" + f.sha256 + "\r\n";
    }
    return sidecar.Stage(Join(install, kTexHashesName), hashes) &&
           list.Stage(Join(install, kTexListName), text);
}

// Removes the files mw4patch-textures.txt lists (except `keep`) and the
// folders they leave empty; the list too unless files are kept. Only paths
// in the two texture folders are touched.
void RemoveListedTextures(const std::wstring& install,
                          const std::set<std::wstring>* keep = nullptr, bool hadHashes = false) {
    // After a successful update, read the previous lists from the undo
    // copies. Never consult a leftover copy from a different run.
    const std::wstring list = Join(install, kTexListName) + (keep ? L".mw4patch-old" : L"");
    std::vector<BYTE> data;
    if (!ReadFileAll(list, data)) {
        return;
    }
    // Expected hashes from the sidecar written since 3.3.2; old installs have
    // no sidecar and keep the previous path-only removal behavior.
    std::map<std::wstring, std::string> expected_hashes;
    {
        const std::wstring hashFile = Join(install, kTexHashesName) + (keep ? L".mw4patch-old" : L"");
        std::vector<BYTE> hashData;
        if ((keep ? hadHashes : FileExists(hashFile)) && !ReadFileAll(hashFile, hashData)) {
            PrintError(L"warning: could not read %ls, keeping the textures\n", hashFile.c_str());
            return;
        }
        if (!hashData.empty()) {
            const std::string htext(hashData.begin(), hashData.end());
            size_t hpos = 0;
            while (hpos < htext.size()) {
                size_t heol = htext.find('\n', hpos);
                heol = heol == std::string::npos ? htext.size() : heol;
                std::string hline = TrimAscii(htext.substr(hpos, heol - hpos));
                hpos = heol + 1;
                if (hline.empty() || hline[0] == '#') {
                    continue;
                }
                const size_t bar = hline.find('|');
                if (bar == std::string::npos) {
                    continue;
                }
                std::string hpath = hline.substr(0, bar);
                const std::string hsha = ToLowerAscii(hline.substr(bar + 1));
                std::replace(hpath.begin(), hpath.end(), '\\', '/');
                if (SafeTexPath(hpath) && IsHexSha256(hsha)) {
                    expected_hashes[TexRelative(hpath)] = hsha;
                }
            }
        }
    }
    std::string text(data.begin(), data.end());
    std::vector<std::wstring> dirs;
    std::set<std::wstring> seen_dirs;
    int removed = 0;
    int modified_kept = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        eol = eol == std::string::npos ? text.size() : eol;
        std::string line = TrimAscii(text.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::replace(line.begin(), line.end(), '\\', '/');
        if (!SafeTexPath(line)) {
            continue;
        }
        const std::wstring rel = TexRelative(line);
        if (keep && keep->count(rel)) {
            continue;
        }
        const std::wstring target = Join(install, rel);
        const auto expected = expected_hashes.find(rel);
        if (expected != expected_hashes.end()) {
            if (!FileExists(target)) {
                continue;
            }
            std::string actual;
            if (!Sha256File(target, actual) || actual != expected->second) {
                ++modified_kept;  // the player changed this file: leave it alone
                continue;
            }
        }
        if (DeleteFileW(target.c_str())) {
            ++removed;
        }
        for (size_t s = rel.find_last_of(L'\\'); s != std::wstring::npos && s > 0;
             s = s ? rel.find_last_of(L'\\', s - 1) : std::wstring::npos) {
            const std::wstring dir = rel.substr(0, s);
            if (seen_dirs.insert(dir).second) {
                dirs.push_back(dir);
            }
        }
    }
    std::sort(dirs.begin(), dirs.end(),
              [](const std::wstring& a, const std::wstring& b) { return a.size() > b.size(); });
    for (const std::wstring& dir : dirs) {
        RemoveDirectoryW(Join(install, dir).c_str());  // only when empty
    }
    if (!keep) {
        DeleteFileW(list.c_str());
        DeleteFileW(Join(install, kTexHashesName).c_str());
    }
    if (removed) {
        Print(L"Removed %d upscaled texture file(s)\n", removed);
    }
    if (modified_kept) {
        Print(L"Kept %d modified upscaled texture file(s)\n", modified_kept);
    }
}

// The installed texture set's digest ("" when none is installed). An
// install from the bundle era (3.0.2 and earlier) recorded no digest, so
// every file is compared with the manifest instead of trusting the record.
std::string InstalledTextureDigest(const std::wstring& install) {
    std::map<std::string, std::string> record;
    if (!ReadKeyValueFile(Join(install, kRecordName), record) ||
        !FileExists(Join(install, kTexListName))) {
        return std::string();
    }
    auto it = record.find("hd_textures_digest");
    return it == record.end() ? std::string() : it->second;
}

// ---------------------------------------------------------------------------
// Downloads (WinHTTP). The HD packs are fetched from the release host when
// they are not next to the installer; every file is checked against the
// manifest's SHA-256, and an interrupted download resumes from its
// .mw4patch-part file with a Range request.
// ---------------------------------------------------------------------------

std::wstring ExeDir();

struct Url {
    bool secure = true;
    std::wstring host;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    std::wstring path;
};

bool ParseUrl(const std::wstring& url, Url* out) {
    size_t at = 0;
    if (_wcsnicmp(url.c_str(), L"https://", 8) == 0) {
        at = 8;
    } else if (_wcsnicmp(url.c_str(), L"http://", 7) == 0) {
        at = 7;
        out->secure = false;
        out->port = INTERNET_DEFAULT_HTTP_PORT;
    } else {
        return false;
    }
    const size_t slash = url.find(L'/', at);
    const size_t end = slash == std::wstring::npos ? url.size() : slash;
    const size_t colon = url.find(L':', at);
    if (colon != std::wstring::npos && colon < end) {
        out->host = url.substr(at, colon - at);
        out->port = static_cast<INTERNET_PORT>(
            std::wcstol(url.c_str() + colon + 1, nullptr, 10));
    } else {
        out->host = url.substr(at, end - at);
    }
    out->path = slash == std::wstring::npos ? L"/" : url.substr(slash);
    if (!out->secure) {
        // Plain HTTP is only for local test servers; releases require HTTPS.
        if (_wcsicmp(out->host.c_str(), L"localhost") != 0 &&
            _wcsicmp(out->host.c_str(), L"127.0.0.1") != 0 &&
            _wcsicmp(out->host.c_str(), L"[::1]") != 0) {
            return false;
        }
    }
    return !out->host.empty() && out->port != 0 && !out->path.empty();
}

// The folder before the manifest's own file name: the packs sit there.
std::wstring UrlBase(const std::wstring& url) {
    const size_t slash = url.find_last_of(L'/');
    return slash == std::wstring::npos ? url : url.substr(0, slash + 1);
}

// Only one install can run in the UI. The last worker and the Cancel
// button race for the same state, so an accepted cancel always takes effect.
enum class TexturePhase { Idle, Active, Cancelling };
std::atomic<TexturePhase> g_texturePhase{TexturePhase::Idle};
void (*g_textureNotify)(bool active) = nullptr;

bool CancelTextures() {
    auto active = TexturePhase::Active;
    return g_texturePhase.compare_exchange_strong(active, TexturePhase::Cancelling);
}

bool CancellingTextures() {
    return g_texturePhase.load() == TexturePhase::Cancelling;
}

// One GET, with a Range header when `from` is not 0. `status` is 206 when
// the server resumes at `from` and 200 when it sends the whole file again.
struct HttpGet {
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;
    DWORD status = 0;
    uint64_t length = 0;  // bytes this response sends
    bool too_large = false;
    std::wstring error;

    ~HttpGet() {
        if (request) {
            WinHttpCloseHandle(request);
        }
        if (connect) {
            WinHttpCloseHandle(connect);
        }
        if (session) {
            WinHttpCloseHandle(session);
        }
    }
};

bool HttpBegin(const Url& url, uint64_t from, HttpGet* out) {
    // The machine's WinHTTP proxy first (direct unless an administrator set
    // one), then the per-user desktop settings: 4 is
    // WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY (Windows 8.1+), which older
    // systems simply reject.
    const DWORD proxy_modes[] = {WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, 4};
    for (DWORD mode : proxy_modes) {
        if (CancellingTextures()) return false;
        out->session = WinHttpOpen(L"mw4patch", mode, WINHTTP_NO_PROXY_NAME,
                                   WINHTTP_NO_PROXY_BYPASS, 0);
        if (!out->session) {
            continue;
        }
        // Synchronous handles must be closed by their owner. Bound stalls
        // between cancel checks without imposing a whole-download deadline.
        if (g_texturePhase.load() != TexturePhase::Idle)
            WinHttpSetTimeouts(out->session, 5000, 5000, 8000, 8000);
        else
            WinHttpSetTimeouts(out->session, 10000, 10000, 30000, 60000);
        out->connect = WinHttpConnect(out->session, url.host.c_str(), url.port, 0);
        if (out->connect) {
            out->request = WinHttpOpenRequest(out->connect, L"GET", url.path.c_str(), nullptr,
                                              WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                              url.secure ? WINHTTP_FLAG_SECURE : 0);
        }
        if (out->request) {
            if (from) {
                const std::wstring range = L"Range: bytes=" + std::to_wstring(from) + L"-";
                WinHttpAddRequestHeaders(out->request, range.c_str(), static_cast<DWORD>(-1),
                                         WINHTTP_ADDREQ_FLAG_ADD);
            }
            if (WinHttpSendRequest(out->request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                !CancellingTextures() && WinHttpReceiveResponse(out->request, nullptr)) {
                DWORD status = 0;
                DWORD size = sizeof(status);
                if (!WinHttpQueryHeaders(out->request,
                                         WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                         WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                                         WINHTTP_NO_HEADER_INDEX)) {
                    out->error = L"no response from " + url.host;
                    return false;
                }
                out->status = status;
                uint64_t length = 0;
                size = sizeof(length);
                if (WinHttpQueryHeaders(out->request,
                                        WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER64,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &length, &size,
                                        WINHTTP_NO_HEADER_INDEX)) {
                    out->length = length;
                }
                return true;
            }
        }
        // This proxy mode did not reach the host: close and try the next.
        if (out->request) {
            WinHttpCloseHandle(out->request);
            out->request = nullptr;
        }
        if (out->connect) {
            WinHttpCloseHandle(out->connect);
            out->connect = nullptr;
        }
        WinHttpCloseHandle(out->session);
        out->session = nullptr;
    }
    if (!out->error.empty()) {
        return false;
    }
    out->error = L"could not download from " + url.host;
    return false;
}

// Streams the open response into `file`, already positioned where the
// response's first byte belongs. Returns the bytes written; `get->error`
// is set when the transfer failed part way. `report` prints the percentage
// as the bytes arrive: the caller turns it off for the thousands of small
// texture objects, whose progress the installer prints as a whole.
uint64_t HttpStreamToFile(HttpGet* get, HANDLE file, uint64_t total, uint64_t resume_from,
                         uint64_t max_bytes, const std::wstring& name, bool report) {
    std::vector<BYTE> buffer(1 << 20);
    uint64_t done = 0;
    DWORD shown = 100;  // the last percentage printed
    for (;;) {
        DWORD available = 0;
        if (CancellingTextures()) return done;
        if (!WinHttpQueryDataAvailable(get->request, &available)) {
            get->error = L"the download of " + name + L" was interrupted";
            break;
        }
        if (available == 0) {
            break;  // complete
        }
        while (available) {
            if (CancellingTextures()) return done;
            const DWORD want = available < buffer.size() ? available
                                                         : static_cast<DWORD>(buffer.size());
            DWORD read = 0;
            if (!WinHttpReadData(get->request, buffer.data(), want, &read) || read == 0) {
                get->error = L"the download of " + name + L" was interrupted";
                return done;
            }
            if (max_bytes && (resume_from + done + read > max_bytes)) {
                get->error = L"the download of " + name + L" is larger than allowed";
                get->too_large = true;
                return done;
            }
            DWORD written = 0;
            if (!WriteFile(file, buffer.data(), read, &written, nullptr) || written != read) {
                get->error = L"could not write the download of " + name;
                return done;
            }
            done += read;
            available -= read;
            if (report && total) {
                const DWORD percent = static_cast<DWORD>(
                    (resume_from + done) * 100 / total);
                if (percent != shown && percent % 5 == 0) {
                    shown = percent;
                    Print(L"  downloading %ls: %u%% (%llu of %llu MB)\n", name.c_str(), percent,
                          (resume_from + done) >> 20, total >> 20);
                }
            }
        }
    }
    return done;
}

// Downloads `url` into `dir` as `name`, resuming the .mw4patch-part file
// while one is there and checking the size and SHA-256 when they are known.
// `fetched_now` says the file was not already complete. The .part file is
// kept when the download fails, so a retry continues where it stopped.
// `report_progress` prints this file's percentage as it arrives (off for the
// texture objects, which report their progress as a whole). For texture
// objects the manifest describes the decompressed file, so the caller
// verifies that file before we publish the object to the cache.
bool HttpFetchFile(const Url& url, const std::wstring& dir, const std::wstring& name,
                   uint64_t expected_size, const std::string& expected_sha256,
                   std::wstring* error, bool* fetched_now = nullptr,
                   bool report_progress = true, uint64_t max_bytes = 0,
                   const std::function<bool(const std::wstring&)>& verify_object = {}) {
    if (fetched_now) {
        *fetched_now = false;
    }
    auto Verified = [&](const std::wstring& path) {
        if (verify_object) return verify_object(path);
        std::string sha;
        return !expected_sha256.empty() && Sha256File(path, sha) && sha == expected_sha256;
    };
    const std::wstring final_path = Join(dir, name);
    if (FileExists(final_path)) {
        if (Verified(final_path)) {
            return true;  // complete from an earlier run
        }
        DeleteFileW(final_path.c_str());  // not what the host serves: take it again
    }
    const std::wstring part = final_path + L".mw4patch-part";
    std::wstring fail;
    bool restarted = false;
    int attempts_left = 3;
    while (attempts_left-- > 0 && !CancellingTextures()) {
        HANDLE file = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            *error = L"could not create " + part;
            return false;
        }
        LARGE_INTEGER have{};
        if (!GetFileSizeEx(file, &have)) {
            CloseHandle(file);
            *error = L"could not check " + part;
            return false;
        }
        HttpGet get;
        if (!HttpBegin(url, have.QuadPart, &get)) {
            CloseHandle(file);
            fail = get.error.empty() ? L"the download could not start" : get.error;
            continue;
        }
        uint64_t resume_from = 0;
        if (get.status == 206) {
            resume_from = have.QuadPart;
            // OPEN_ALWAYS leaves the file position at zero. A 206 response
            // contains only the bytes after `have`, so append at the old
            // end instead of overwriting the beginning of the partial file.
            if (!SetFilePointerEx(file, have, nullptr, FILE_BEGIN)) {
                CloseHandle(file);
                fail = name + L": could not resume the partial download";
                continue;
            }
        } else if (get.status == 200) {
            LARGE_INTEGER zero{};
            if (!SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) || !SetEndOfFile(file)) {
                CloseHandle(file);
                *error = L"could not restart " + part;
                return false;
            }
        } else if (get.status == 416) {
            CloseHandle(file);
            if (Verified(part)) {
                if (!MoveFileExW(part.c_str(), final_path.c_str(),
                                 MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                    *error = L"could not finish " + final_path;
                    return false;
                }
                return true;  // the complete .part was already on disk
            }
            DeleteFileW(part.c_str());  // stale/oversized: start the next attempt clean
            fail = name + L": the host rejected the resume range; restarting";
            continue;
        } else {
            CloseHandle(file);
            if (get.status == 404) {
                *error = name + L" is not on the host (404)";
                return false;
            }
            fail = name + L": the host answered with status " + std::to_wstring(get.status);
            continue;
        }
        const uint64_t total = resume_from + get.length;
        if (expected_size && get.length && total != expected_size) {
            CloseHandle(file);
            if (resume_from) {
                DeleteFileW(part.c_str());  // stale: start the next attempt clean
            }
            fail = name + L" on the host is not as long as the manifest says";
            continue;
        }
        const uint64_t written = HttpStreamToFile(&get, file, expected_size ? expected_size : total,
                                                 resume_from, expected_size ? expected_size : max_bytes,
                                                 name, report_progress);
        LARGE_INTEGER actual{};
        const bool have_actual_size = GetFileSizeEx(file, &actual);
        CloseHandle(file);
        if (CancellingTextures()) return false;  // preserve the partial file
        if (get.too_large) {
            DeleteFileW(part.c_str());
            *error = get.error;
            return false;
        }
        const uint64_t actual_size = actual.QuadPart < 0 ? 0 : static_cast<uint64_t>(actual.QuadPart);
        if (!have_actual_size || actual_size != resume_from + written ||
            (get.length && written > get.length) || (expected_size && actual_size > expected_size)) {
            // Never resume from bytes whose length does not match the response.
            DeleteFileW(part.c_str());
            fail = name + L" came up short or had the wrong size from the host";
            continue;
        }
        // WinHTTP can signal EOF without an error on a short response.
        // Content-Length covers just this response, including on a 206.
        if (!get.error.empty() || (get.length && written < get.length) ||
            (expected_size && actual_size < expected_size)) {
            fail = get.error.empty() ? name + L" came up short from the host" : get.error;
            continue;  // keep the received prefix for the next Range request
        }
        if (!Verified(part)) {
            DeleteFileW(part.c_str());
            fail = name + L" downloaded from the host does not match the manifest";
            // Older installers could overwrite the prefix during a resume.
            // A fresh transfer can repair that, but do not repeat a bad full GET.
            if (resume_from && !restarted) {
                restarted = true;
                attempts_left = (std::max)(1, attempts_left);
                continue;
            }
            break;
        }
        if (!MoveFileExW(part.c_str(), final_path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            *error = L"could not finish " + final_path;
            return false;
        }
        if (fetched_now) {
            *fetched_now = true;
        }
        return true;
    }
    *error = fail.empty() ? L"the download failed" : fail;
    return false;
}

// Reads a small response body into memory (the manifest).
bool HttpFetchAll(const Url& url, std::string* out, std::wstring* error) {
    HttpGet get;
    if (!HttpBegin(url, 0, &get)) {
        *error = get.error;
        return false;
    }
    if (get.status != 200) {
        *error = L"the manifest could not be read (status " + std::to_wstring(get.status) + L")";
        return false;
    }
    std::vector<BYTE> all;
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(get.request, &available)) {
            *error = L"the manifest could not be read";
            return false;
        }
        if (available == 0) {
            break;
        }
        if (all.size() > (2u << 20) || available > (2u << 20) - all.size()) {
            *error = L"the manifest is implausibly large";
            return false;
        }
        const size_t was = all.size();
        all.resize(was + available);
        DWORD read = 0;
        if (!WinHttpReadData(get.request, all.data() + was, available, &read) || read == 0) {
            *error = L"the manifest could not be read";
            return false;
        }
        all.resize(was + read);
    }
    out->assign(all.begin(), all.end());
    return true;
}

// Where a download goes: next to the installer when that folder is writable,
// else a temp folder.
std::wstring DownloadDir() {
    const std::wstring exe_dir = ExeDir();
    if (!exe_dir.empty()) {
        const std::wstring probe = Join(exe_dir, L"mw4patch-write-test.tmp");
        HANDLE file = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
            return exe_dir;
        }
    }
    wchar_t temp[MAX_PATH] = {};
    const DWORD length = GetTempPathW(MAX_PATH, temp);
    if (length == 0 || length >= MAX_PATH) {
        return std::wstring();
    }
    const std::wstring dir = Join(std::wstring(temp), L"mw4patch-download");
    if (!DirectoryExists(dir) && !CreateDirectoryW(dir.c_str(), nullptr) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        return std::wstring();
    }
    return dir;
}

// Creates a directory and refuses to use it if it is a reparse point
// (junction/symlink). Prevents an attacker-precreated link from turning the
// cache cleanup into deletion/overwrite of another directory.
bool EnsurePlainDirectory(const std::wstring& dir) {
    if (!DirectoryExists(dir)) {
        if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            return false;
        }
    }
    const DWORD attr = GetFileAttributesW(dir.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) &&
           !(attr & FILE_ATTRIBUTE_REPARSE_POINT);
}

// When the installer is elevated, keep the texture cache in a directory that
// only SYSTEM and Administrators can write (no inherited user ACEs). A
// standard-user process cannot then plant or alter cache entries.
bool LockDirectoryToAdmins(const std::wstring& dir) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &sd, nullptr)) {
        return false;
    }
    PACL dacl = nullptr;
    BOOL present = FALSE, defaulted = FALSE;
    bool ok = GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present;
    if (ok) {
        ok = SetNamedSecurityInfoW(const_cast<LPWSTR>(dir.c_str()), SE_FILE_OBJECT,
                                   DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                   nullptr, nullptr, dacl, nullptr) == ERROR_SUCCESS;
    }
    LocalFree(sd);
    return ok;
}

// The per-file texture cache. It never lives in the user-writable Setup
// folder: non-elevated installs use LocalAppData; elevated installs use an
// administrator-only ProgramData directory.
std::wstring TextureCachePath() {
    // Wine prefixes can advertise elevation without Windows ACL semantics.
    // Never relax the administrator-only cache on native Windows.
    if (!RunningUnderWine() && IsProcessElevated()) {
        wchar_t base[MAX_PATH] = {};
        if (!GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH) || !base[0]) {
            if (FAILED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA | CSIDL_FLAG_CREATE, nullptr, 0,
                                        base))) {
                return std::wstring();
            }
        }
        const std::wstring app = Join(std::wstring(base), L"MW4MercsModernizationPatch");
        if (!EnsurePlainDirectory(app) || !LockDirectoryToAdmins(app)) {
            return std::wstring();
        }
        const std::wstring cache = Join(app, L"texcache");
        if (!EnsurePlainDirectory(cache) || !LockDirectoryToAdmins(cache)) {
            return std::wstring();
        }
        return cache;
    }
    auto userCache = [](const wchar_t* base) {
        const auto app = Join(std::wstring(base), L"MW4MercsModernizationPatch");
        const auto cache = Join(app, L"texcache");
        if (!EnsurePlainDirectory(app) || !EnsurePlainDirectory(cache)) {
            PrintError(L"Texture cache unavailable at %ls (error %lu)\n", cache.c_str(), GetLastError());
            return std::wstring();
        }
        return cache;
    };
    wchar_t local[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE,
                                   nullptr, 0, local)) && local[0]) {
        auto cache = userCache(local);
        if (!cache.empty()) return cache;
    }
    const DWORD len = GetTempPathW(MAX_PATH, local);
    return len && len < MAX_PATH ? userCache(local) : std::wstring();
}

// ---------------------------------------------------------------------------
// The download manifest (mw4patch-manifest.ini on the release host): the
// current HD pack files with their sizes and SHA-256, and the pack content
// ids the installer compares with the install record, so unchanged content
// is never downloaded or installed again.
// ---------------------------------------------------------------------------

// One texture file of the manifest: its path relative to the game folder
// (only under the two texture folders, '/'), its SHA-256 — which is also
// its object name — and its installed size.
struct Manifest {
    struct Movies {
        bool present = false;
        uint32_t count = 0;
        uint64_t size = 0;
        std::string file;
        std::string sha256;
        std::string id;
    } movies;
    struct Textures {
        bool present = false;
        uint32_t count = 0;   // files installed
        uint64_t bytes = 0;   // installed, as the manifest says
        uint64_t download = 0;  // the objects on the host
        std::string digest;     // of the whole file list
        std::vector<TexFile> files;
    } textures;
    bool ok = false;
    std::wstring error;
};

// A file name from the manifest: one folder level, no separators or drives.
// It is written into the download folder as it is.
bool SafeDownloadName(const std::string& name) {
    if (name.empty() || name.size() > 200) {
        return false;
    }
    for (char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

bool ParseManifest(const std::string& text, Manifest* out) {
    // The same key=value format as the install record (ReadKeyValueFile).
    std::map<std::string, std::string> values;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        end = end == std::string::npos ? text.size() : end;
        std::string line = TrimAscii(text.substr(start, end - start));
        start = end + 1;
        if (line.empty() || line[0] == '#' || line[0] == '[') {
            continue;
        }
        const size_t equals = line.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        values[TrimAscii(line.substr(0, equals))] = TrimAscii(line.substr(equals + 1));
    }
    auto number = [&](const char* key, uint64_t* at) {
        auto it = values.find(key);
        if (it == values.end() || it->second.empty() || it->second.size() > 20) {
            return false;
        }
        for (char c : it->second) {
            if (c < '0' || c > '9') {
                return false;
            }
        }
        *at = std::strtoull(it->second.c_str(), nullptr, 10);
        return true;
    };
    uint64_t schema = 0;
    if (!number("schema", &schema) || schema != 2) {
        out->error = L"the manifest has an unknown schema";
        return false;
    }
    uint64_t count = 0;
    auto movies = values.find("movies.file");
    if (movies != values.end()) {
        out->movies.present = true;
        out->movies.file = movies->second;
        const auto sha = values.find("movies.sha256");
        const std::string movie_sha = sha == values.end() ? std::string() : ToLowerAscii(sha->second);
        if (!SafeDownloadName(out->movies.file) || !IsHexSha256(movie_sha) ||
            !number("movies.size", &out->movies.size) ||
            !number("movies.count", &count)) {
            out->error = L"the manifest's movies entry is not valid";
            return false;
        }
        out->movies.count = static_cast<uint32_t>(count);
        out->movies.sha256 = movie_sha;
        auto id = values.find("movies.id");
        if (id != values.end()) {
            out->movies.id = id->second;
        }
    }
    auto tex_digest = values.find("textures.digest");
    if (tex_digest != values.end()) {
        out->textures.present = true;
        out->textures.digest = ToLowerAscii(tex_digest->second);
        if (!IsHexSha256(out->textures.digest) || !number("textures.count", &count) ||
            count == 0 || count > 200000) {
            out->error = L"the manifest's textures entry is not valid";
            return false;
        }
        out->textures.count = static_cast<uint32_t>(count);
        number("textures.bytes", &out->textures.bytes);      // informational
        number("textures.download", &out->textures.download);  // informational
        out->textures.files.resize(out->textures.count);
        for (uint32_t k = 0; k < out->textures.count; ++k) {
            auto row = values.find("tex." + std::to_string(k + 1));
            if (row == values.end()) {
                out->error = L"the manifest's textures entry is not valid";
                return false;
            }
            // <path>|<size>|<sha256>
            const std::string& value = row->second;
            const size_t a = value.find('|');
            const size_t b = a == std::string::npos ? a : value.find('|', a + 1);
            if (a == std::string::npos || b == std::string::npos) {
                out->error = L"the manifest's textures entry is not valid";
                return false;
            }
            TexFile& file = out->textures.files[k];
            file.path = value.substr(0, a);
            file.sha256 = ToLowerAscii(value.substr(b + 1));
            const std::string digits = value.substr(a + 1, b - a - 1);
            if (digits.empty() || digits.size() > 20) {
                out->error = L"the manifest's textures entry is not valid";
                return false;
            }
            for (char c : digits) {
                if (c < '0' || c > '9') {
                    out->error = L"the manifest's textures entry is not valid";
                    return false;
                }
            }
            file.size = std::strtoull(digits.c_str(), nullptr, 10);
            if (!SafeTexPath(file.path) || !IsHexSha256(file.sha256) ||
                file.size == 0 || file.size > kMaxTexInstalledBytes) {
                out->error = L"the manifest's textures entry is not valid";
                return false;
            }
        }
    }
    out->ok = true;
    return true;
}

Manifest FetchManifest(const std::wstring& url_text) {
    Manifest out;
    Url url;
    if (!ParseUrl(url_text, &url)) {
        out.error = L"the manifest URL is not valid";
        return out;
    }
    std::string text;
    std::wstring error;
    if (!HttpFetchAll(url, &text, &error)) {
        out.error = error;
        return out;
    }
    if (!ParseManifest(text, &out)) {
        return out;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Per-file textures (3.0.3, owner decision 2026-12-12). The manifest lists
// every file with its SHA-256, the hash is the object's name — textures\<sha>
// in the mirror next to the installer, textures/<sha> on the host — and only
// what is missing or changed is taken. The manifest next to the installer
// (the release puts a copy there) makes the whole path work offline.
// ---------------------------------------------------------------------------

constexpr const wchar_t* kTexMirrorDir = L"textures";           // objects next to the installer
constexpr const wchar_t* kTexCacheDir = L"mw4patch-texcache";    // fetched objects, removed after
                                                                // a successful install
constexpr const wchar_t* kManifestFileName = L"mw4patch-manifest.ini";

// The file count and byte total of a folder tree (the cheap check of the
// digest fast path: a real hash pass follows when these do not match).
void CountFilesBytes(const std::wstring& dir, uint32_t* files, uint64_t* bytes) {
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
                CountFilesBytes(Join(dir, fd.cFileName), files, bytes);
            }
        } else {
            ++*files;
            *bytes += static_cast<uint64_t>(fd.nFileSizeLow) |
                      (static_cast<uint64_t>(fd.nFileSizeHigh) << 32);
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

// The manifest next to the installer, parsed like the downloaded one.
Manifest LocalManifest(const std::wstring& exe_dir) {
    Manifest out;
    std::vector<BYTE> data;
    if (ReadFileAll(Join(exe_dir, kManifestFileName), data)) {
        const std::string text(data.begin(), data.end());
        ParseManifest(text, &out);
    }
    return out;
}

// What the manifest asks for that the game folder does not already have,
// and how many of those the mirror next to the installer can supply.
struct TexPlan {
    std::vector<uint32_t> fetch;  // indices into the manifest's files
    uint32_t mirror = 0;          // of those, in textures\<sha> next to us
    uint64_t mirror_bytes = 0;    // installed bytes those cover
    uint64_t bytes = 0;           // installed bytes to take
    uint32_t have = 0;            // files already in place (hash matched)
};

// Hashes the destination of every manifest entry in parallel and lists what
// is missing or changed. (Skipped entirely when the installed digest
// already matches the manifest's.)
TexPlan PlanTextureFiles(const std::wstring& install, const Manifest::Textures& tex,
                         const std::wstring& mirror) {
    TexPlan plan;
    const size_t n = tex.files.size();
    std::atomic<size_t> next{0};
    std::vector<uint8_t> state(n, 0);  // 1 there and current, 2 to take
    const unsigned count = (std::max)(1u, (std::min)(16u, std::thread::hardware_concurrency()));
    std::vector<std::thread> workers;
    for (unsigned w = 0; w < count; ++w) {
        workers.emplace_back([&]() {
            for (;;) {
                const size_t i = next++;
                if (i >= n) {
                    break;
                }
                const TexFile& f = tex.files[i];
                const std::wstring target = Join(install, TexRelative(f.path));
                std::string sha;
                if (FileExists(target) && Sha256File(target, sha) && sha == f.sha256) {
                    state[i] = 1;
                } else {
                    state[i] = 2;
                }
            }
        });
    }
    for (std::thread& t : workers) {
        t.join();
    }
    for (size_t i = 0; i < n; ++i) {
        if (state[i] == 1) {
            ++plan.have;
            continue;
        }
        plan.fetch.push_back(static_cast<uint32_t>(i));
        plan.bytes += tex.files[i].size;
        if (FileExists(Join(mirror, Utf8ToWide(tex.files[i].sha256)))) {
            ++plan.mirror;
            plan.mirror_bytes += tex.files[i].size;
        }
    }
    return plan;
}

extern "C" int mw4_lzms_block(void**, const void*, size_t, void*, size_t);
extern "C" void mw4_lzms_free(void*);

// Cabinet's buffer format wraps a sequence of raw LZMS blocks. Wine can
// export CreateDecompressor and report success without returning a handle.
class TextureDecoder {
    void* native = nullptr;
    void* portable = nullptr;

public:
    explicit TextureDecoder(bool useNative) {
        if (useNative && Cabinet().ok) {
            void* handle = nullptr;
            if (Cabinet().CreateDecompressor(kLzms, nullptr, &handle)) native = handle;
        }
    }
    TextureDecoder(const TextureDecoder&) = delete;
    TextureDecoder& operator=(const TextureDecoder&) = delete;
    ~TextureDecoder() {
        if (native) Cabinet().CloseDecompressor(native);
        mw4_lzms_free(portable);
    }

    bool Decode(const BYTE* src, size_t bytes, BYTE* dst, size_t size) {
        if (native) {
            SIZE_T got = 0;
            return Cabinet().Decompress(native, src, bytes, dst, size, &got) && got == size;
        }
        if (bytes < 24 || GetLe<uint32_t>(src) != 0xc0e5510a ||
            GetLe<uint16_t>(src + 4) != 24 || src[7] != kLzms ||
            GetLe<uint64_t>(src + 8) != size) return false;
        const uint64_t block = GetLe<uint64_t>(src + 16);
        if (!block || block > kMaxTexInstalledBytes) return false;
        size_t pos = 24;
        while (size) {
            if (bytes - pos < 4) return false;
            const size_t encoded = GetLe<uint32_t>(src + pos);
            pos += 4;
            const size_t decoded = (std::min)(size, static_cast<size_t>(block));
            if (!encoded || encoded > bytes - pos || encoded > decoded) return false;
            if (encoded == decoded) {
                memcpy(dst, src + pos, decoded);
            } else if (mw4_lzms_block(&portable, src + pos, encoded, dst, decoded) != 0) {
                return false;
            }
            pos += encoded;
            dst += decoded;
            size -= decoded;
        }
        return pos == bytes;
    }
};

bool ReadTexObject(const std::wstring& path, TextureDecoder& decoder, std::vector<BYTE>* content,
                   uint64_t expected) {
    WIN32_FILE_ATTRIBUTE_DATA attrs{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrs)) {
        return false;
    }
    const uint64_t file_size = (static_cast<uint64_t>(attrs.nFileSizeHigh) << 32) | attrs.nFileSizeLow;
    if (file_size < kTexObjHeaderSize || file_size > kMaxTexObjectBytes) {
        return false;
    }
    std::vector<BYTE> data;
    if (!ReadFileAll(path, data) || data.size() < kTexObjHeaderSize ||
        memcmp(data.data(), kTexObjMagic, sizeof(kTexObjMagic)) != 0) {
        return false;
    }
    const uint32_t kind = GetLe<uint32_t>(data.data() + 8);
    const uint64_t size = GetLe<uint64_t>(data.data() + 12);
    if (size != expected) return false;
    const BYTE* payload = data.data() + kTexObjHeaderSize;
    const size_t payload_size = data.size() - kTexObjHeaderSize;
    if (kind == 0) {
        if (size != payload_size || size > kMaxTexInstalledBytes) {
            return false;
        }
        content->assign(payload, payload + payload_size);
        return true;
    }
    if (kind != 1 || size == 0 || size > kMaxTexInstalledBytes) {
        return false;
    }
    content->resize(static_cast<size_t>(size));
    return decoder.Decode(payload, payload_size, content->data(), content->size());
}

// After a successful install the fetched objects are not needed any more:
// what they installed is in the game folder, hash-checked.
void RemoveTexCache(const std::wstring& cache) {
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(Join(cache, L"*").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                DeleteFileW(Join(cache, fd.cFileName).c_str());
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    RemoveDirectoryW(cache.c_str());
}

// Installs what the plan says to take: each object from the mirror next to
// the installer, the cache of a run that did not finish, or the host; each
// file is checked against the manifest's SHA-256 before it is written.
// Record every job before starting workers so a failed write can be undone
// even if its worker runs out of memory.
bool InstallTextureFiles(const std::wstring& install, const std::wstring& exe_dir,
                         const std::wstring& cache,
                         const Manifest::Textures& tex, const TexPlan& plan,
                         bool allow_download, const std::wstring& base,
                         std::set<std::wstring>* keep, std::vector<FileChange>* changes,
                         bool* cancelled = nullptr) {
    if (cancelled) *cancelled = false;
    const bool will_download = allow_download && !plan.fetch.empty() &&
                               plan.mirror < plan.fetch.size();
    if (will_download && cache.empty()) {
        PrintError(L"error: no writable folder for the texture download cache could be found\n");
        return false;
    }
    ULARGE_INTEGER free_bytes{};
    const uint64_t install_need = plan.bytes + (512ull << 20);
    if (GetDiskFreeSpaceExW(install.c_str(), &free_bytes, nullptr, nullptr) &&
        free_bytes.QuadPart < install_need) {
        PrintError(L"error: not enough free disk space for the textures: %llu MB needed, %llu MB "
                   L"free\n",
                   install_need >> 20, free_bytes.QuadPart >> 20);
        return false;
    }
    if (will_download) {
        Print(L"Texture cache: %ls\n", cache.c_str());
        // The compressed cache objects are at most as large as the files they
        // become; checking the installed byte total is a safe upper bound.
        const uint64_t cache_need =
            ((plan.bytes > plan.mirror_bytes) ? (plan.bytes - plan.mirror_bytes) : 0) +
            (64ull << 20);
        wchar_t install_vol[MAX_PATH] = {}, cache_vol[MAX_PATH] = {};
        const bool have_install_vol =
            GetVolumePathNameW(install.c_str(), install_vol, MAX_PATH) != FALSE;
        const bool have_cache_vol =
            GetVolumePathNameW(cache.c_str(), cache_vol, MAX_PATH) != FALSE;
        const bool same_volume = have_install_vol && have_cache_vol &&
                                 _wcsicmp(install_vol, cache_vol) == 0;
        ULARGE_INTEGER cache_free{};
        if (!GetDiskFreeSpaceExW(cache.c_str(), &cache_free, nullptr, nullptr)) {
            PrintError(L"error: could not check free disk space for the texture cache\n");
            return false;
        }
        const uint64_t required =
            same_volume && GetDiskFreeSpaceExW(install.c_str(), &free_bytes, nullptr, nullptr)
                ? install_need + cache_need
                : cache_need;
        if ((same_volume ? free_bytes.QuadPart : cache_free.QuadPart) < required) {
            PrintError(L"error: not enough free disk space for the texture download cache: "
                       L"%llu MB needed, %llu MB free\n",
                       required >> 20,
                       (same_volume ? free_bytes.QuadPart : cache_free.QuadPart) >> 20);
            return false;
        }
    }
    const bool useNative = !RunningUnderWine() && Cabinet().ok;
    if (!useNative) Print(L"Textures: using the built-in LZMS decoder (wimlib)\n");
    const std::wstring mirror = Join(exe_dir, kTexMirrorDir);
    if (will_download && !EnsurePlainDirectory(cache)) {
        PrintError(L"error: could not prepare the texture download cache\n");
        return false;
    }

    std::mutex lock;
    std::atomic<size_t> next{0};
    std::atomic<uint32_t> done_files{0};
    std::atomic<uint64_t> done_bytes{0};
    std::atomic<bool> failed{false};
    std::wstring error;
    // Identical files share an object: one worker fetches it, the others
    // wait for it instead of racing on the same cache path.
    enum class FetchState { kBusy, kDone };
    std::map<std::string, FetchState> fetch_state;
    std::condition_variable fetch_cv;
    try {
        changes->resize(plan.fetch.size());
        for (const auto& file : tex.files) keep->insert(TexRelative(file.path));
        error.reserve(128);
    } catch (const std::bad_alloc&) {
        PrintError(L"error: out of memory preparing the texture install\n");
        return false;
    }
    auto AbortFetch = [&](const wchar_t* why) {
        // Pair the predicate change with the waiter's mutex even if an
        // exception interrupted the owner of a kBusy entry.
        {
            std::lock_guard<std::mutex> guard(lock);
            if (!failed.exchange(true)) error = why;
        }
        fetch_cv.notify_all();
    };

    auto LoadObject = [&](const TexFile& f, TextureDecoder& decoder, std::vector<BYTE>* content) {
        const std::wstring name = Utf8ToWide(f.sha256);
        auto VerifyObject = [&](const std::wstring& path) {
            BYTE digest[32] = {};
            return ReadTexObject(path, decoder, content, f.size) && content->size() == f.size &&
                   Sha256Digest(content->data(), content->size(), digest) &&
                   HexEncode(digest, 32) == f.sha256;
        };
        auto ReadLocal = [&](const std::wstring& path) {
            if (VerifyObject(path)) return true;
            AbortFetch((L"could not verify the texture object for " + Utf8ToWide(f.path)).c_str());
            return false;
        };
        const std::wstring mirrored = Join(mirror, name);
        if (FileExists(mirrored)) return ReadLocal(mirrored);
        const std::wstring cached = Join(cache, name);
        if (!allow_download || cache.empty()) {
            if (!cache.empty() && FileExists(cached)) return ReadLocal(cached);
            AbortFetch((L"no local texture object for " + Utf8ToWide(f.path) +
                        (allow_download ? L" and no cache available" : L" and downloads are off")).c_str());
            return false;
        }

        // Claim the SHA before inspecting even an existing cache entry.
        // Only the owner may discard a bad object or publish its replacement.
        // Map iterators remain stable as workers insert other SHAs.
        {
            std::unique_lock<std::mutex> guard(lock);
            const auto entry = fetch_state.emplace(f.sha256, FetchState::kBusy);
            if (!entry.second) {
                fetch_cv.wait(guard, [&] {
                    return failed.load() || entry.first->second != FetchState::kBusy;
                });
                if (failed.load()) return false;
                guard.unlock();
                return ReadLocal(cached);
            }
        }

        Url url;
        std::wstring why;
        if (!ParseUrl(base + L"textures/" + name, &url)) {
            why = L"the manifest's texture object URL is not valid";
        } else if (HttpFetchFile(url, cache, name, 0, std::string(), &why, nullptr, false,
                                 kMaxTexObjectBytes, VerifyObject)) {
            {
                std::lock_guard<std::mutex> guard(lock);
                fetch_state.at(f.sha256) = FetchState::kDone;
            }
            fetch_cv.notify_all();
            return true;  // VerifyObject already filled this worker's buffer
        }
        AbortFetch((Utf8ToWide(f.path) + L": " + why).c_str());
        return false;
    };
    const unsigned workers_wanted =
        plan.fetch.empty() ? 1u : (std::min)(16u, std::thread::hardware_concurrency());
    const unsigned count = (std::max)(1u, workers_wanted);
    auto worker = [&]() {
        TextureDecoder decoder(useNative);
        std::vector<BYTE> content;
        try {
            for (;;) {
                const size_t i = next++;
                if (i >= plan.fetch.size() || failed.load() || CancellingTextures()) {
                    break;
                }
                const TexFile& f = tex.files[plan.fetch[i]];
                if (!LoadObject(f, decoder, &content) || CancellingTextures()) break;
                const std::wstring target = Join(install, TexRelative(f.path));
                const std::wstring temp = target + L".mw4patch-new";
                if (!EnsureParentDirs(install, target) ||
                    !WriteFileQuick(temp, content.data(), content.size()) ||
                    !(*changes)[i].Replace(target, temp)) {
                    DeleteFileW(temp.c_str());
                    AbortFetch((L"could not write or back up " + target).c_str());
                    break;
                }
                ++done_files;
                done_bytes += f.size;
            }
        } catch (const std::bad_alloc&) {
            AbortFetch(L"out of memory while installing the upscaled textures");
        } catch (...) {
            AbortFetch(L"unexpected error while installing the upscaled textures");
        }
    };
    const bool canCancel = cancelled && will_download;
    if (canCancel) {
        g_texturePhase.store(TexturePhase::Active);
        if (g_textureNotify) g_textureNotify(true);
    }
    std::vector<std::thread> workers;
    try {
        workers.reserve(count);
        for (unsigned w = 0; w < count; ++w) workers.emplace_back(worker);
    } catch (...) {
        // Join any workers already running before returning to rollback.
        AbortFetch(L"could not start all texture workers");
    }

    // Progress while the workers run: one line as soon as files start
    // landing, then one per percent of the files taken (at least one per
    // file for small counts). The per-file download lines are off for these
    // small objects: their sha names filled the log without saying how far
    // the install had come.
    const uint32_t total = static_cast<uint32_t>(plan.fetch.size());
    const uint32_t step = (std::max)(1u, total / 100);
    uint32_t shown = 0;
    while (done_files.load() < total && !failed.load()) {
        Sleep(100);
        if (CancellingTextures()) {
            AbortFetch(L"cancelled");
            break;
        }
        const uint32_t done = done_files.load();
        if (done > shown && (shown == 0 || done >= shown + step)) {
            shown = done;
            Print(L"  textures: %u of %u file(s) (%llu of %llu MB)\n", done, total,
                  done_bytes.load() >> 20, plan.bytes >> 20);
        }
    }
    for (std::thread& t : workers) {
        t.join();
    }
    if (canCancel) {
        *cancelled = g_texturePhase.exchange(TexturePhase::Idle) == TexturePhase::Cancelling;
        if (g_textureNotify) g_textureNotify(false);
        if (*cancelled) return false;
    }
    if (failed.load()) {
        PrintError(L"error: %ls\n", error.c_str());
        return false;
    }
    Print(L"Upscaled textures: %u file(s) written, %u already up to date\n", total, plan.have);
    return true;
}

// ---------------------------------------------------------------------------
// The movies pack (MW4MOV01, issue #52; owner decision 2026-12-11). One
// file next to the Setup exe or downloaded from the host; the installer
// writes each movie into mw4patch-hd\ and checks it by its SHA-256.
//   header, 64 bytes: "MW4MOV01", u32 movie count, u32 0, u8 id[16],
//     u64 movie bytes, u64 file size, u64 0
//   entry: u16 name length, u8 kind (0 stored), u8 0, u64 size,
//     u64 data size, u8 sha256[32], name (ASCII), data
// Built by `mw4patch.exe moviespack` (tools/New-Mw4MoviesPack.ps1). The id
// is a hash of every movie's name and content, like the texture bundle id.
// ---------------------------------------------------------------------------

constexpr char kMovMagic[8] = {'M', 'W', '4', 'M', 'O', 'V', '0', '1'};
constexpr size_t kMovHeaderSize = 64;
constexpr size_t kMovEntryFixed = 2 + 1 + 1 + 8 + 8 + 32;

struct MovPack {
    std::wstring path;
    std::string id;  // hex
    uint32_t movies = 0;
    uint64_t bytes = 0;  // the movies
    uint64_t size = 0;   // the pack file
    bool ok = false;     // the header is valid and the file is as long as it says
    std::wstring problem;
};

bool ReadMovHeader(const std::wstring& path, MovPack* out) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    BYTE h[kMovHeaderSize] = {};
    LARGE_INTEGER size{};
    const bool read = ReadExact(file, h, sizeof(h)) && GetFileSizeEx(file, &size);
    CloseHandle(file);
    if (!read || memcmp(h, kMovMagic, sizeof(kMovMagic)) != 0) {
        return false;
    }
    out->path = path;
    out->movies = GetLe<uint32_t>(h + 8);
    out->id = HexEncode(h + 16, 16);
    out->bytes = GetLe<uint64_t>(h + 32);
    out->size = GetLe<uint64_t>(h + 40);
    out->ok = static_cast<uint64_t>(size.QuadPart) == out->size;
    return out->movies > 0 && out->movies <= 1000;
}

// The movies pack in `dir`: the newest one by file name (pack names carry a
// date). `problem` says why a pack that is there cannot be used.
MovPack FindMoviesPack(const std::wstring& dir) {
    MovPack best;
    std::wstring broken;
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(
        Join(dir, std::wstring(kMoviePackPrefix) + L"*.mw4mov").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                continue;
            }
            MovPack p;
            if (!ReadMovHeader(Join(dir, fd.cFileName), &p) || !p.ok) {
                broken += (broken.empty() ? L"" : L", ") + std::wstring(fd.cFileName);
                continue;
            }
            if (best.path.empty() ||
                _wcsicmp(fd.cFileName, FileNameOf(best.path).c_str()) > 0) {
                best = p;
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    if (best.path.empty()) {
        if (!broken.empty()) {
            best.problem = L"the movies pack file is damaged: " + broken;
        } else {
            best.problem = L"no " + std::wstring(kMoviePackPrefix) +
                           L"*.mw4mov file was found next to the installer";
        }
    }
    return best;
}

struct HdMovie {
    std::string name;
    std::string sha256;  // hex
    uint64_t size = 0;
    uint64_t at = 0;  // where its data starts in the pack file
};

// The entries of a pack, with the file position of each movie's data.
// Empty when the pack does not hold everything its header lists.
std::vector<HdMovie> MoviesInPack(const MovPack& pack, std::wstring* error) {
    std::vector<HdMovie> out;
    if (error) {
        error->clear();
    }
    HANDLE file = CreateFileW(pack.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error) {
            *error = L"could not open " + pack.path;
        }
        return out;
    }
    BYTE header[kMovHeaderSize];
    bool ok = ReadExact(file, header, sizeof(header));
    for (uint32_t i = 0; ok && i < pack.movies; ++i) {
        BYTE fixed_[kMovEntryFixed];
        if (!ReadExact(file, fixed_, sizeof(fixed_))) {
            ok = false;
            break;
        }
        HdMovie m;
        const uint16_t length = GetLe<uint16_t>(fixed_);
        m.size = GetLe<uint64_t>(fixed_ + 4);
        const uint64_t data_size = GetLe<uint64_t>(fixed_ + 12);
        m.sha256 = HexEncode(fixed_ + 20, 32);
        if (length == 0 || length > 260 || fixed_[2] != 0 || data_size != m.size ||
            m.size > (1ull << 31)) {
            ok = false;
            break;
        }
        m.name.resize(length);
        if (!ReadExact(file, &m.name[0], length)) {
            ok = false;
            break;
        }
        for (char c : m.name) {
            if (static_cast<unsigned char>(c) < 0x20 || c == '\\' || c == '/' || c == ':') {
                ok = false;
                break;
            }
        }
        if (!ok) {
            break;
        }
        LARGE_INTEGER at{};
        SetFilePointerEx(file, {}, &at, FILE_CURRENT);
        m.at = at.QuadPart;
        LARGE_INTEGER skip{};
        skip.QuadPart = static_cast<LONGLONG>(m.size);
        if (!SetFilePointerEx(file, skip, nullptr, FILE_CURRENT)) {
            ok = false;
            break;
        }
        out.push_back(std::move(m));
    }
    CloseHandle(file);
    if (!ok) {
        if (error) {
            *error = L"the movies pack is damaged: " + pack.path;
        }
        return std::vector<HdMovie>();
    }
    return out;
}

// Writes movie `m` of the open `pack` to `target`, hashing while copying.
bool ExtractMovie(HANDLE pack, const HdMovie& m, const std::wstring& target) {
    LARGE_INTEGER at{};
    at.QuadPart = static_cast<LONGLONG>(m.at);
    if (!SetFilePointerEx(pack, at, nullptr, FILE_BEGIN)) {
        return false;
    }
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    bool ok = false;
    HANDLE out = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (out != INVALID_HANDLE_VALUE &&
        CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES,
                             CRYPT_VERIFYCONTEXT) &&
        CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) {
        std::vector<BYTE> buffer(1 << 20);
        uint64_t left = m.size;
        ok = true;
        while (left) {
            const DWORD want =
                static_cast<DWORD>(std::min<uint64_t>(left, buffer.size()));
            DWORD read = 0;
            if (!ReadFile(pack, buffer.data(), want, &read, nullptr) || read == 0) {
                ok = false;
                break;
            }
            DWORD written = 0;
            if (!WriteFile(out, buffer.data(), read, &written, nullptr) || written != read) {
                ok = false;
                break;
            }
            if (!CryptHashData(hash, buffer.data(), read, 0)) {
                ok = false;
                break;
            }
            left -= read;
        }
        if (ok) {
            BYTE digest[32];
            DWORD length = sizeof(digest);
            if (CryptGetHashParam(hash, HP_HASHVAL, digest, &length, 0) && length == 32) {
                ok = HexEncode(digest, length) == m.sha256;
            } else {
                ok = false;
            }
        }
        CryptDestroyHash(hash);
        CryptReleaseContext(provider, 0);
    }
    if (out != INVALID_HANDLE_VALUE) {
        CloseHandle(out);
    }
    if (!ok) {
        DeleteFileW(target.c_str());
    }
    return ok;
}

// One line of the texture list (tools/hdtextures/bundle_list.py):
//   F<TAB>source path on disk<TAB>path in the game folder
//   C<TAB>path in the game folder<TAB>identical file listed before
struct TexItem {
    bool copy = false;
    std::wstring source;
    std::string path;
    std::string from;
};

bool ReadTexList(const std::wstring& list_path, std::vector<TexItem>* items) {
    std::vector<BYTE> data;
    if (!ReadFileAll(list_path, data)) {
        PrintError(L"error: cannot read %ls\n", list_path.c_str());
        return false;
    }
    std::string text(data.begin(), data.end());
    std::set<std::string> paths;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        eol = eol == std::string::npos ? text.size() : eol;
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const size_t a = line.find('\t');
        const size_t b = a == std::string::npos ? a : line.find('\t', a + 1);
        if (b == std::string::npos || (line[0] != 'F' && line[0] != 'C')) {
            PrintError(L"error: bad list line: %hs\n", line.c_str());
            return false;
        }
        TexItem item;
        item.copy = line[0] == 'C';
        if (item.copy) {
            item.path = line.substr(a + 1, b - a - 1);
            item.from = line.substr(b + 1);
            if (!paths.count(item.from)) {
                PrintError(L"error: copy of a file not listed before: %hs\n", line.c_str());
                return false;
            }
        } else {
            item.source = Utf8ToWide(line.substr(a + 1, b - a - 1));
            item.path = line.substr(b + 1);
        }
        if (!SafeTexPath(item.path) || !paths.insert(item.path).second) {
            PrintError(L"error: bad or repeated path: %hs\n", item.path.c_str());
            return false;
        }
        items->push_back(item);
    }
    if (items->empty()) {
        PrintError(L"error: the list is empty\n");
        return false;
    }
    return true;
}

// mw4patch.exe bundle <list> <out-dir> [<pack version>] (deprecated in
// 3.0.3: the release now ships the textures as one object per file,
// `texfiles`; the bundle writer stays for the 3.0.2-era .mw4tex files
// already on the host).
int CommandBundle(const std::wstring& list_path, const std::wstring& out_dir,
                  const std::wstring& pack_version) {
    const CabinetApi& cab = Cabinet();
    if (!cab.ok) {
        PrintError(L"error: cabinet.dll compression is not available\n");
        return 1;
    }
    std::vector<TexItem> items;
    if (!ReadTexList(list_path, &items)) {
        return 1;
    }
    CreateDirectoryW(out_dir.c_str(), nullptr);
    const std::wstring stem = std::wstring(kTexBundlePrefix) + pack_version + L"-";
    {
        // This pack version's earlier bundles.
        WIN32_FIND_DATAW fd{};
        HANDLE find = FindFirstFileW(Join(out_dir, stem + L"*").c_str(), &fd);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                DeleteFileW(Join(out_dir, fd.cFileName).c_str());
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
    }

    struct Slot {
        bool ready = false;
        BYTE kind = 0;
        uint64_t size = 0;
        BYTE sha[32] = {};
        std::vector<BYTE> data;
        std::wstring error;
    };
    std::vector<Slot> slots(items.size());
    std::mutex lock;
    std::condition_variable cv;
    std::atomic<size_t> next{0};
    size_t written_up_to = 0;
    std::atomic<bool> failed{false};
    const unsigned count = (std::max)(1u, std::thread::hardware_concurrency());
    std::vector<std::thread> workers;
    for (unsigned w = 0; w < count; ++w) {
        workers.emplace_back([&]() {
            void* compressor = nullptr;
            if (!cab.CreateCompressor(kLzms, nullptr, &compressor)) {
                failed = true;
                cv.notify_all();
                return;
            }
            for (;;) {
                const size_t i = next++;
                if (i >= items.size()) {
                    break;
                }
                {
                    std::unique_lock<std::mutex> guard(lock);
                    cv.wait(guard, [&] { return i < written_up_to + 96 || failed.load(); });
                    if (failed) {
                        break;
                    }
                }
                Slot slot;
                const TexItem& item = items[i];
                if (item.copy) {
                    slot.kind = 2;
                    slot.data.assign(item.from.begin(), item.from.end());
                } else {
                    std::vector<BYTE> raw;
                    if (!ReadFileAll(item.source, raw) ||
                        !Sha256Digest(raw.data(), raw.size(), slot.sha)) {
                        slot.error = L"cannot read " + item.source;
                    } else {
                        slot.size = raw.size();
                        std::vector<BYTE> out(raw.size() + raw.size() / 2 + 65536);
                        SIZE_T got = 0;
                        if (!raw.empty() && cab.Compress(compressor, raw.data(), raw.size(), out.data(),
                                                         out.size(), &got) &&
                            got < raw.size()) {
                            out.resize(got);
                            slot.kind = 1;
                            slot.data = std::move(out);
                        } else {
                            slot.kind = 0;
                            slot.data = std::move(raw);
                        }
                    }
                }
                slot.ready = true;
                {
                    std::lock_guard<std::mutex> guard(lock);
                    slots[i] = std::move(slot);
                }
                cv.notify_all();
            }
            cab.CloseCompressor(compressor);
        });
    }

    struct PartInfo {
        std::wstring temp;
        uint32_t entries = 0;
        uint64_t size = 0;
    };
    std::vector<PartInfo> parts;
    HANDLE out = INVALID_HANDLE_VALUE;
    std::map<std::string, uint64_t> sizes;
    std::string id_text;
    uint64_t total_bytes = 0;
    uint64_t total_data = 0;
    std::wstring error;
    auto finish_part = [&]() {
        if (out != INVALID_HANDLE_VALUE) {
            CloseHandle(out);
            out = INVALID_HANDLE_VALUE;
        }
    };
    for (size_t i = 0; i < items.size() && error.empty(); ++i) {
        Slot slot;
        {
            std::unique_lock<std::mutex> guard(lock);
            cv.wait(guard, [&] { return slots[i].ready || failed.load(); });
            if (!slots[i].ready) {
                error = L"the compressor could not start";
                break;
            }
            slot = std::move(slots[i]);
        }
        if (!slot.error.empty()) {
            error = slot.error;
            break;
        }
        const TexItem& item = items[i];
        if (item.copy) {
            slot.size = sizes[item.from];
            id_text += item.path + " =" + item.from + "\n";
        } else {
            id_text += item.path + " " + HexEncode(slot.sha, 32) + "\n";
        }
        sizes[item.path] = slot.size;
        total_bytes += slot.size;
        const uint64_t entry = kTexEntryFixed + item.path.size() + slot.data.size();
        if (out != INVALID_HANDLE_VALUE && parts.back().size + entry > kTexPartLimit) {
            finish_part();
        }
        if (out == INVALID_HANDLE_VALUE) {
            PartInfo p;
            p.temp = Join(out_dir, stem + L"part" + std::to_wstring(parts.size() + 1) + L".tmp");
            out = CreateFileW(p.temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
            BYTE zero[kTexHeaderSize] = {};
            if (out == INVALID_HANDLE_VALUE || !WriteExact(out, zero, sizeof(zero))) {
                error = L"cannot write " + p.temp;
                break;
            }
            p.size = kTexHeaderSize;
            parts.push_back(p);
        }
        BYTE fixed[kTexEntryFixed] = {};
        PutLe<uint16_t>(fixed, static_cast<uint16_t>(item.path.size()));
        fixed[2] = slot.kind;
        PutLe<uint64_t>(fixed + 4, slot.size);
        PutLe<uint64_t>(fixed + 12, static_cast<uint64_t>(slot.data.size()));
        memcpy(fixed + 20, slot.sha, 32);
        if (!WriteExact(out, fixed, sizeof(fixed)) ||
            !WriteExact(out, item.path.data(), item.path.size()) ||
            (!slot.data.empty() && !WriteExact(out, slot.data.data(), slot.data.size()))) {
            error = L"cannot write " + parts.back().temp;
            break;
        }
        parts.back().entries++;
        parts.back().size += entry;
        total_data += slot.data.size();
        {
            std::lock_guard<std::mutex> guard(lock);
            written_up_to = i + 1;
        }
        cv.notify_all();
        if ((i + 1) % 1000 == 0) {
            Print(L"bundle: %zu of %zu files, %llu MB -> %llu MB, part %zu\n", i + 1, items.size(),
                  total_bytes >> 20, total_data >> 20, parts.size());
        }
    }
    finish_part();
    if (!error.empty()) {
        failed = true;
    }
    cv.notify_all();
    for (std::thread& t : workers) {
        t.join();
    }
    if (!error.empty()) {
        PrintError(L"error: %ls\n", error.c_str());
        for (const PartInfo& p : parts) {
            DeleteFileW(p.temp.c_str());
        }
        return 1;
    }

    BYTE id[32] = {};
    Sha256Digest(id_text.data(), id_text.size(), id);
    const uint32_t n = static_cast<uint32_t>(parts.size());
    for (uint32_t k = 0; k < n; ++k) {
        BYTE header[kTexHeaderSize] = {};
        memcpy(header, kTexMagic, sizeof(kTexMagic));
        PutLe<uint32_t>(header + 8, k + 1);
        PutLe<uint32_t>(header + 12, n);
        memcpy(header + 16, id, 16);
        PutLe<uint32_t>(header + 32, parts[k].entries);
        PutLe<uint32_t>(header + 36, static_cast<uint32_t>(items.size()));
        PutLe<uint64_t>(header + 40, total_bytes);
        PutLe<uint64_t>(header + 48, parts[k].size);
        HANDLE f = CreateFileW(parts[k].temp.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        const bool ok = f != INVALID_HANDLE_VALUE && WriteExact(f, header, sizeof(header));
        if (f != INVALID_HANDLE_VALUE) {
            CloseHandle(f);
        }
        const std::wstring final_name = Join(out_dir, stem + std::to_wstring(k + 1) + L"of" +
                                                          std::to_wstring(n) + L".mw4tex");
        if (!ok || !MoveFileExW(parts[k].temp.c_str(), final_name.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            PrintError(L"error: cannot finish %ls\n", final_name.c_str());
            return 1;
        }
        Print(L"%ls  %llu MB, %u files\n", final_name.c_str(), parts[k].size >> 20, parts[k].entries);
    }
    Print(L"Bundle %hs: %zu files, %llu MB installed, %llu MB in %u part(s)\n",
          HexEncode(id, 16).c_str(), items.size(), total_bytes >> 20, total_data >> 20, n);
    return 0;
}

// mw4patch.exe texfiles <list> <out-dir>: stages every file of the list as
// its own object, <out-dir>\textures\<sha256> (the MW4FIL01 container), and
// writes <out-dir>\manifest-textures.ini, the fragment with the tex.N rows
// and the digest that tools\New-Mw4Release.ps1 merges into the download
// manifest. Objects that already exist are left as they are — unchanged
// content keeps its object — so re-staging after a small texture change
// compresses only what changed, and identical files share one object.
int CommandTexFiles(const std::wstring& list_path, const std::wstring& out_dir) {
    const CabinetApi& cab = Cabinet();
    if (!cab.ok) {
        PrintError(L"error: cabinet.dll compression is not available\n");
        return 1;
    }
    std::vector<TexItem> items;
    if (!ReadTexList(list_path, &items)) {
        return 1;
    }
    const std::wstring objects = Join(out_dir, kTexMirrorDir);
    CreateDirectoryW(objects.c_str(), nullptr);

    // path -> (sha256, size), filled by the workers; copy lines are
    // resolved from it afterwards (their source is always listed first).
    std::map<std::string, std::pair<std::string, uint64_t>> staged;
    std::set<std::string> done_shas;  // objects already written this run
    std::vector<size_t> copies;
    std::mutex lock;
    std::atomic<bool> failed{false};
    std::wstring error;
    std::atomic<size_t> next{0};
    std::atomic<uint32_t> written{0};
    std::atomic<uint32_t> reused{0};
    std::atomic<uint64_t> object_bytes{0};
    const unsigned count = (std::max)(1u, std::thread::hardware_concurrency());
    std::vector<std::thread> workers;
    for (unsigned w = 0; w < count; ++w) {
        workers.emplace_back([&]() {
            void* compressor = nullptr;
            if (!cab.CreateCompressor(kLzms, nullptr, &compressor)) {
                if (!failed.exchange(true)) {
                    error = L"could not start Windows' LZMS compressor";
                }
                return;
            }
            std::vector<BYTE> raw;
            for (;;) {
                const size_t i = next++;
                if (i >= items.size() || failed.load()) {
                    break;
                }
                const TexItem& item = items[i];
                if (item.copy) {
                    std::lock_guard<std::mutex> guard(lock);
                    copies.push_back(i);
                    continue;
                }
                if (!ReadFileAll(item.source, raw)) {
                    if (!failed.exchange(true)) {
                        error = L"cannot read " + item.source;
                    }
                    break;
                }
                BYTE digest[32] = {};
                if (!Sha256Digest(raw.data(), raw.size(), digest)) {
                    if (!failed.exchange(true)) {
                        error = L"cannot hash " + item.source;
                    }
                    break;
                }
                const std::string sha = HexEncode(digest, 32);
                const std::wstring object = Join(objects, Utf8ToWide(sha));
                {
                    // Identical files share an object: the first worker to
                    // see a sha writes it; the rest only record their row.
                    std::lock_guard<std::mutex> guard(lock);
                    if (!done_shas.insert(sha).second) {
                        staged[item.path] = std::make_pair(sha, raw.size());
                        continue;
                    }
                }
                if (FileExists(object)) {
                    ++reused;
                    WIN32_FILE_ATTRIBUTE_DATA info{};
                    if (GetFileAttributesExW(object.c_str(), GetFileExInfoStandard, &info)) {
                        object_bytes += static_cast<uint64_t>(info.nFileSizeLow) |
                                        (static_cast<uint64_t>(info.nFileSizeHigh) << 32);
                    }
                } else {
                    // The object holds the file whole, LZMS when that is
                    // smaller, else stored.
                    std::vector<BYTE> squashed(raw.size() + raw.size() / 2 + 65536);
                    SIZE_T got = 0;
                    uint32_t kind = 0;
                    if (!raw.empty() &&
                        cab.Compress(compressor, raw.data(), raw.size(), squashed.data(),
                                     squashed.size(), &got) &&
                        got < raw.size()) {
                        kind = 1;
                        squashed.resize(got);
                    }
                    std::vector<BYTE> blob(kTexObjHeaderSize +
                                           (kind ? squashed.size() : raw.size()));
                    memcpy(blob.data(), kTexObjMagic, sizeof(kTexObjMagic));
                    PutLe<uint32_t>(blob.data() + 8, kind);
                    PutLe<uint64_t>(blob.data() + 12, raw.size());
                    if (kind) {
                        memcpy(blob.data() + kTexObjHeaderSize, squashed.data(),
                               squashed.size());
                    } else {
                        memcpy(blob.data() + kTexObjHeaderSize, raw.data(), raw.size());
                    }
                    const std::wstring temp = object + L".tmp";
                    if (!WriteFileQuick(temp, blob.data(), blob.size()) ||
                        !MoveFileExW(temp.c_str(), object.c_str(),
                                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                        DeleteFileW(temp.c_str());
                        if (!failed.exchange(true)) {
                            error = L"cannot write " + object;
                        }
                        break;
                    }
                    ++written;
                    object_bytes += blob.size();
                }
                {
                    std::lock_guard<std::mutex> guard(lock);
                    staged[item.path] = std::make_pair(sha, raw.size());
                }
            }
            cab.CloseCompressor(compressor);
        });
    }
    for (std::thread& t : workers) {
        t.join();
    }
    if (failed.load()) {
        PrintError(L"error: %ls\n", error.c_str());
        return 1;
    }
    for (size_t i : copies) {
        const TexItem& item = items[i];
        const auto from = staged.find(item.from);
        if (from == staged.end()) {
            PrintError(L"error: internal: %hs was not staged\n", item.from.c_str());
            return 1;
        }
        staged[item.path] = from->second;
    }

    // The fragment: rows sorted by path, the digest over the sorted list.
    std::vector<std::string> rows;
    uint64_t total_bytes = 0;
    rows.reserve(items.size());
    for (const TexItem& item : items) {
        const auto it = staged.find(item.path);
        if (it == staged.end()) {
            PrintError(L"error: internal: %hs was not staged\n", item.path.c_str());
            return 1;
        }
        total_bytes += it->second.second;
        rows.push_back(item.path + "|" + std::to_string(it->second.second) + "|" +
                       it->second.first);
    }
    std::sort(rows.begin(), rows.end());
    std::string digest_text;
    for (const std::string& row : rows) {
        digest_text += row + "\n";
    }
    BYTE digest[32] = {};
    if (!Sha256Digest(digest_text.data(), digest_text.size(), digest)) {
        PrintError(L"error: could not hash the file list\n");
        return 1;
    }
    std::string text = "# Written by mw4patch.exe texfiles; tools\\New-Mw4Release.ps1 merges this\n"
                       "# into mw4patch-manifest.ini (schema=2).\n";
    text += "textures.count=" + std::to_string(rows.size()) + "\n";
    text += "textures.bytes=" + std::to_string(total_bytes) + "\n";
    text += "textures.download=" + std::to_string(object_bytes.load()) + "\n";
    text += "textures.digest=" + HexEncode(digest, 32) + "\n";
    for (size_t k = 0; k < rows.size(); ++k) {
        text += "tex." + std::to_string(k + 1) + "=" + rows[k] + "\n";
    }
    const std::wstring fragment = Join(out_dir, L"manifest-textures.ini");
    if (!WriteFileAll(fragment, text.data(), text.size())) {
        PrintError(L"error: cannot write %ls\n", fragment.c_str());
        return 1;
    }
    Print(L"Textures staged: %zu file(s), %u object(s) written, %u reused, %llu MB of "
          L"objects, %llu MB installed\n",
          items.size(), written.load(), reused.load(), object_bytes.load() >> 20,
          total_bytes >> 20);
    Print(L"Fragment: %ls (digest %hs)\n", fragment.c_str(), HexEncode(digest, 32).c_str());
    return 0;
}

// mw4patch.exe moviespack <folder> <out-dir> [<pack version>]: the release's
// movies pack, MW4Mercs-ModernizationPatch-Movies-<version>.mw4mov, from
// every <name>.mp4 in the folder. Movies are stored as they are (MP4 does
// not compress again); each entry carries the movie's SHA-256.
int CommandMoviesPack(const std::wstring& folder, const std::wstring& out_dir,
                      const std::wstring& version) {
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(Join(folder, L"*.mp4").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) {
        PrintError(L"error: no .mp4 files in %ls\n", folder.c_str());
        return 1;
    }
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            names.push_back(fd.cFileName);
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    if (names.empty()) {
        PrintError(L"error: no .mp4 files in %ls\n", folder.c_str());
        return 1;
    }
    std::sort(names.begin(), names.end());
    CreateDirectoryW(out_dir.c_str(), nullptr);
    const std::wstring stem = std::wstring(kMoviePackPrefix) + version;
    {
        // This pack version's earlier build.
        WIN32_FIND_DATAW fd{};
        HANDLE find = FindFirstFileW(Join(out_dir, stem + L"*").c_str(), &fd);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                DeleteFileW(Join(out_dir, fd.cFileName).c_str());
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
    }
    std::vector<std::vector<BYTE>> data(names.size());
    std::vector<std::vector<BYTE>> sha(names.size(), std::vector<BYTE>(32));
    std::string id_text;
    uint64_t total_bytes = 0;
    for (size_t i = 0; i < names.size(); ++i) {
        const std::string name = WideToUtf8(names[i]);
        if (name.find(' ') != std::string::npos) {
            PrintError(L"error: movie names must not contain spaces: %ls\n", names[i].c_str());
            return 1;
        }
        if (!ReadFileAll(Join(folder, names[i]), data[i]) ||
            !Sha256Digest(data[i].data(), data[i].size(), sha[i].data())) {
            PrintError(L"error: cannot read %ls\n", names[i].c_str());
            return 1;
        }
        id_text += name + " " + HexEncode(sha[i].data(), 32) + "\n";
        total_bytes += data[i].size();
    }
    BYTE id[32] = {};
    Sha256Digest(id_text.data(), id_text.size(), id);
    const std::wstring temp = Join(out_dir, stem + L".tmp");
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        PrintError(L"error: cannot write %ls\n", temp.c_str());
        return 1;
    }
    BYTE header[kMovHeaderSize] = {};
    memcpy(header, kMovMagic, sizeof(kMovMagic));
    PutLe<uint32_t>(header + 8, static_cast<uint32_t>(names.size()));
    memcpy(header + 16, id, 16);
    PutLe<uint64_t>(header + 32, total_bytes);
    bool ok = WriteExact(file, header, sizeof(header));
    uint64_t file_bytes = kMovHeaderSize;
    for (size_t i = 0; ok && i < names.size(); ++i) {
        const std::string name = WideToUtf8(names[i]);
        BYTE fixed_[kMovEntryFixed] = {};
        PutLe<uint16_t>(fixed_, static_cast<uint16_t>(name.size()));
        PutLe<uint64_t>(fixed_ + 4, data[i].size());
        PutLe<uint64_t>(fixed_ + 12, data[i].size());
        memcpy(fixed_ + 20, sha[i].data(), 32);
        ok = WriteExact(file, fixed_, sizeof(fixed_)) &&
             WriteExact(file, name.data(), name.size()) &&
             WriteExact(file, data[i].data(), data[i].size());
        file_bytes += sizeof(fixed_) + name.size() + data[i].size();
    }
    if (ok) {
        // Header field 40: the pack file's own size.
        BYTE size[8] = {};
        PutLe<uint64_t>(size, file_bytes);
        LARGE_INTEGER at{};
        at.QuadPart = 40;
        ok = SetFilePointerEx(file, at, nullptr, FILE_BEGIN) && WriteExact(file, size, sizeof(size));
    }
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(temp.c_str());
        PrintError(L"error: cannot write %ls\n", temp.c_str());
        return 1;
    }
    const std::wstring final_name = Join(out_dir, stem + L".mw4mov");
    if (!MoveFileExW(temp.c_str(), final_name.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        PrintError(L"error: cannot finish %ls\n", final_name.c_str());
        return 1;
    }
    Print(L"%ls  %llu MB, %zu movie(s)\n", final_name.c_str(), file_bytes >> 20, names.size());
    Print(L"Pack %hs: %zu movie(s), %llu MB\n", HexEncode(id, 16).c_str(), names.size(),
          total_bytes >> 20);
    return 0;
}

// mw5: 1 / 0 = MW5-style controls on / off; -1 = keep the installed value
// (off on a first install). company: the same for the full company of 7
// lancemates in campaign missions, and solaris for skipping the opening blasts.
// The Throttle Decay choice made in the game
// (Options > Game, saved in mw4hook.ini) is kept across re-installs.
// movies / textures: 1 / 0 = the HD component on / off; -1 = keep the
// installed choice, on for a first install (owner decision 2026-12-11).
// Their packs come from next to the installer or, unless no_download, from
// the release host through the manifest; a component whose pack cannot be
// obtained is skipped with a warning, never a failed install. The Direct3D
// 11 renderer and its per-pixel lighting are always on (owner decision
// 2026-12-11, release 3.0.0).
std::wstring ExeDir();

// Check both images before changing the installation. A successful file copy
// alone does not tell us whether Windows will allow the game to map a DLL.
struct StagedHook {
    std::wstring path;

    ~StagedHook() {
        if (!path.empty()) {
            DeleteFileW(path.c_str());
        }
    }

    bool Prepare(const std::wstring& target, const std::vector<BYTE>& bytes) {
        const std::wstring temp = target + L".mw4patch-new-" +
                                  std::to_wstring(GetCurrentProcessId()) + L".dll";
        if (!WriteFileAll(temp, bytes.data(), bytes.size(), CREATE_NEW)) {
            PrintError(L"error: could not stage %ls\n", target.c_str());
            return false;
        }
        path = temp;
        // Map as executable code for the policy check, but never run the
        // game's hooks inside Setup or resolve their imports.
        HMODULE image = LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
        if (!image) {
            const DWORD error = GetLastError();
            PrintError(L"error: Windows could not load %ls (error %lu). "
                       L"No installed files were replaced.\n", target.c_str(), error);
            return false;
        }
        FreeLibrary(image);
        return true;
    }

    bool Install(RollbackState& state, const std::wstring& target) {
        if (!state.Replace(target, path)) {
            return false;
        }
        path.clear();
        return true;
    }
};

// A Wine prefix can contain other games. Only fill missing per-application
// values, and only remove an unchanged value this install actually created.
constexpr wchar_t kWineOverrides[] =
    L"Software\\Wine\\AppDefaults\\MW4Mercs.exe\\DllOverrides";
constexpr wchar_t kWineOrder[] = L"native,builtin";

bool OwnWineOrder(HKEY key, const wchar_t* dll) {
    wchar_t order[32] = {};
    DWORD type = 0, bytes = sizeof(order);
    return RegQueryValueExW(key, dll, nullptr, &type, reinterpret_cast<BYTE*>(order), &bytes)
               == ERROR_SUCCESS &&
           type == REG_SZ && bytes == sizeof(kWineOrder) &&
           !memcmp(order, kWineOrder, sizeof(kWineOrder));
}

using Settings = std::map<std::string, std::string>;

void RemoveWineOverrides(const Settings& owned) {
    if (!RunningUnderWine() || owned.empty()) return;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kWineOverrides, 0, KEY_QUERY_VALUE | KEY_SET_VALUE,
                      &key) != ERROR_SUCCESS) return;
    for (const wchar_t* dll : {L"dinput", L"ddraw"}) {
        auto item = owned.find("wine." + WideToUtf8(dll));
        if (item != owned.end() && item->second == "1" && OwnWineOrder(key, dll) &&
            RegDeleteValueW(key, dll) != ERROR_SUCCESS)
            PrintError(L"warning: could not remove the Wine override for %ls\n", dll);
    }
    RegCloseKey(key);
}

void ConfigureWineOverrides(const Settings& previous, Settings& record, Settings& added) {
    if (!RunningUnderWine()) return;
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kWineOverrides, 0, nullptr, 0,
                        KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        PrintError(L"warning: could not configure Wine DLL loading for MW4Mercs.exe\n");
        return;
    }
    for (const wchar_t* dll : {L"dinput", L"ddraw"}) {
        const std::string name = "wine." + WideToUtf8(dll);
        const auto old = previous.find(name);
        if (RegQueryValueExW(key, dll, nullptr, nullptr, nullptr, nullptr) == ERROR_FILE_NOT_FOUND) {
            if (RegSetValueExW(key, dll, 0, REG_SZ, reinterpret_cast<const BYTE*>(kWineOrder),
                               sizeof(kWineOrder)) == ERROR_SUCCESS) {
                record[name] = added[name] = "1";
                Print(L"Wine: configured %ls for MW4Mercs.exe\n", dll);
            } else {
                PrintError(L"warning: could not configure %ls for MW4Mercs.exe\n", dll);
            }
        } else if (old != previous.end() && old->second == "1" && OwnWineOrder(key, dll)) {
            record[name] = "1";
        } else {
            Print(L"Wine: leaving existing %ls override unchanged\n", dll);
        }
    }
    RegCloseKey(key);
}

int CommandInstall(const std::wstring& install, bool assumeYes, int mw5 = -1, int company = -1,
                   int solaris = -1, int movies = -1, int textures = -1, int portraits = -1,
                   bool no_download = false,
                   const std::wstring& manifest_url = kManifestUrl) {
    Print(L"mw4patch %ls - install\n", kToolVersion);
    Print(L"Install: %ls\n\n", install.c_str());

    if (!DirectoryExists(install)) {
        PrintError(L"error: install directory not found\n");
        return 1;
    }
    const std::wstring exe = Join(install, kGameExe);
    if (!FileExists(exe)) {
        PrintError(L"error: MW4Mercs.exe not found in the install directory\n");
        return 1;
    }
    if (IsGameRunning()) {
        PrintError(L"error: MW4Mercs.exe is running. Close the game first.\n");
        return 3;
    }

    std::string exeHash;
    if (!Sha256File(exe, exeHash)) {
        PrintError(L"error: could not hash MW4Mercs.exe\n");
        return 1;
    }
    Print(L"MW4Mercs.exe SHA-256: %hs\n", exeHash.c_str());
    if (exeHash != kExpectedExeSha256) {
        PrintError(L"error: unsupported MW4Mercs.exe build\n");
        PrintError(L"expected: %hs\n", kExpectedExeSha256);
        PrintError(L"actual:   %hs\n", exeHash.c_str());
        return 2;
    }

    Print(L"\nVerifying core files:\n");
    VerifyResult verify = VerifyCoreFiles(install, false);
    if (!verify.Ok()) {
        PrintError(L"\nerror: this install does not match the supported 3.1c "
                   L"baseline. Nothing was changed.\n");
        return 2;
    }

    std::vector<BYTE> dinput;
    std::vector<BYTE> ddraw;
    std::vector<BYTE> ini;
    std::vector<BYTE> optionsTemplate;
    if (!LoadResourceBytes(IDR_HOOK_DLL, dinput) ||
        !LoadResourceBytes(IDR_DDRAW_DLL, ddraw) ||
        !LoadResourceBytes(IDR_HOOK_INI, ini)) {
        PrintError(L"error: embedded hook payload is missing\n");
        return 1;
    }

    // The record of an earlier patch: what it installed, and where.
    const std::wstring recordPath = Join(install, kRecordName);
    const bool updating = FileExists(recordPath);
    std::map<std::string, std::string> oldRecord;
    if (updating) {
        ReadKeyValueFile(recordPath, oldRecord);
    }

    // The HD packs (owner decision 2026-12-11): from next to the installer,
    // or downloaded from the release host when the manifest lists them.
    // Content that is already installed is never taken again.
    const std::wstring exe_dir = ExeDir();
    Manifest manifest;
    bool manifest_tried = false;
    auto GetManifest = [&]() -> const Manifest& {
        if (!manifest_tried && !no_download) {
            manifest_tried = true;
            manifest = FetchManifest(manifest_url);
        }
        return manifest;
    };

    // Upscaled textures (issue #69). Per-file (owner decision 2026-12-12):
    // the manifest lists every file with its SHA-256, and only what is
    // missing or changed is taken — from the textures\ mirror next to the
    // installer (a copy of the manifest there makes it work offline) or
    // from the host.
    const std::string texDigest = InstalledTextureDigest(install);
    const int installedTextures = InstalledHdTextures(install);
    const bool wantTextures =
        textures >= 0 ? textures != 0
                      : (installedTextures == -1 ? true : installedTextures == 1);
    Manifest localManifestText;
    const Manifest* tex_manifest = nullptr;
    auto TexManifest = [&]() -> const Manifest* {
        if (!tex_manifest) {
            const Manifest& m = GetManifest();
            if (m.ok && m.textures.present) {
                tex_manifest = &m;
            } else {
                localManifestText = LocalManifest(exe_dir);
                if (localManifestText.ok && localManifestText.textures.present) {
                    Print(L"Using the manifest next to the installer\n");
                    tex_manifest = &localManifestText;
                }
            }
        }
        return tex_manifest;
    };
    bool texCurrent = false;  // the installed set matches the manifest's digest
    TexPlan texPlan;
    if (wantTextures) {
        const Manifest* m = TexManifest();
        if (m) {
            if (!texDigest.empty() && m->textures.digest == texDigest) {
                // The digest matches; confirm the folders still hold what
                // the manifest says before trusting the record (a cheap
                // count, so a deleted or damaged file is still repaired;
                // a same-size corruption in place waits for the next
                // content change).
                uint32_t files = 0;
                uint64_t bytes = 0;
                CountFilesBytes(Join(install, kTexDirName), &files, &bytes);
                CountFilesBytes(Join(install, kNormalDirName), &files, &bytes);
                texCurrent = files == m->textures.count && bytes == m->textures.bytes;
                if (!texCurrent) {
                    texPlan =
                        PlanTextureFiles(install, m->textures, Join(exe_dir, kTexMirrorDir));
                }
            } else {
                // A bundle-era install (no digest) is compared file by
                // file; same content then simply refreshes the record.
                texPlan = PlanTextureFiles(install, m->textures, Join(exe_dir, kTexMirrorDir));
            }
        }
    }
    enum TexAction { kTexNone, kTexKeep, kTexInstall, kTexRemove };
    TexAction texAction = kTexNone;
    if (!wantTextures) {
        texAction = installedTextures == 1 ? kTexRemove : kTexNone;
    } else if (texCurrent) {
        texAction = kTexKeep;
    } else if (TexManifest()) {
        texAction = kTexInstall;
    } else if (installedTextures == 1) {
        texAction = kTexKeep;  // no manifest to check with; keep what is there
    }

    // Upscaled movies (issue #52). A damaged pack is treated as none.
    MovPack movPack = FindMoviesPack(exe_dir);
    std::vector<HdMovie> hdMovies;
    if (!movPack.path.empty()) {
        std::wstring mov_error;
        hdMovies = MoviesInPack(movPack, &mov_error);
        if (hdMovies.empty()) {
            PrintError(L"warning: %ls\n", mov_error.c_str());
            movPack = MovPack{};
        }
    }
    const int installedMovies = InstalledHdMovies(install);
    const bool useMovies =
        movies >= 0 ? movies != 0
                    : (installedMovies == -1 ? true : installedMovies == 1);
    const std::string installedPack =
        oldRecord.count("hd_movies_pack") ? oldRecord.at("hd_movies_pack") : "";
    bool movDownload = false;  // the pack is not here yet
    bool moviesCurrent = false;  // the host serves the pack that is installed
    if (useMovies && movPack.path.empty()) {
        const Manifest& m = GetManifest();
        if (m.ok && m.movies.present) {
            if (installedPack.empty() || m.movies.id != installedPack) {
                movDownload = true;
            } else {
                moviesCurrent = true;
            }
        } else if (manifest_tried) {
            PrintError(L"warning: the movies pack is not next to the installer and the "
                       L"manifest could not be used: %ls\n",
                       m.error.empty() ? L"it lists no movies pack" : m.error.c_str());
        }
    }
    {
        const int installed_mw5 = InstalledMw5(install);
        const bool use_mw5 = mw5 >= 0 ? mw5 != 0 : installed_mw5 == 1;
        const bool use_company =
            company >= 0 ? company != 0 : InstalledFullCompany(install) == 1;
        const bool use_solaris = solaris >= 0 ? solaris != 0 : InstalledSolaris(install) == 1;
        const std::wstring existing = Join(install, kIniName);
        const int decay = FileExists(existing)
                              ? static_cast<int>(GetPrivateProfileIntW(L"controls", L"decay", 0,
                                                                       existing.c_str()))
                              : 0;
        // Start from the installed ini so every player-edited setting survives
        // (joystick_none, effects_shown, tuning, experimental filters, ...),
        // and only overwrite the settings this installer manages.
        std::string text;
        if (FileExists(existing)) {
            std::vector<BYTE> oldBytes;
            if (ReadFileAll(existing, oldBytes) && oldBytes.size() <= (1u << 20)) {
                text.assign(oldBytes.begin(), oldBytes.end());
            }
        }
        if (text.empty()) {
            text.assign(ini.begin(), ini.end());
        }
        SetIniValue(text, "controls", "mw5", use_mw5 ? "1" : "0");
        SetIniValue(text, "controls", "decay", decay ? "1" : "0");
        // A missing key takes the new default. Keep an existing opt-out on update.
        if (updating && InstalledIniInt(install, L"frontend", L"native_res") == 0) {
            SetIniValue(text, "frontend", "native_res", "0");
        }
        // The mouse aim point is part of the MW5-style controls choice, but
        // an update must not turn off a setting the player enabled on its own
        // (it also hides the Gyro Aim switch and the reticle aim). Keep it
        // when the MW5 choice is unchanged; follow that choice when changed.
        const int installed_track = InstalledIniInt(install, L"aim", L"track_pointer");
        const bool mw5_unchanged = installed_mw5 < 0 || use_mw5 == (installed_mw5 == 1);
        const bool use_track =
            mw5_unchanged && installed_track >= 0 ? installed_track != 0 : use_mw5;
        SetIniValue(text, "aim", "track_pointer", use_track ? "1" : "0");
        SetIniValue(text, "campaign", "full_company", use_company ? "1" : "0");
        SetIniValue(text, "campaign", "solaris_full_strength", use_solaris ? "1" : "0");
        ApplyGraphicsDefaults(text);
        // [graphics] hd_textures is written below, once the bundles are known.
        ini.assign(text.begin(), text.end());
        Print(L"MechWarrior 5-style controls: %ls\n", use_mw5 ? L"on" : L"off");
        Print(L"Mouse aim point and Gyro Aim: %ls\n", use_track ? L"on" : L"off");
        Print(L"Full company in campaign missions: %ls\n", use_company ? L"on" : L"off");
        Print(L"Full-strength Solaris opponents: %ls\n", use_solaris ? L"on" : L"off");
        Print(L"Direct3D 11 renderer: on, per-pixel lighting: %ls (Ctrl+F10 in a mission "
              L"switches the new look)\n",
              InstalledIniInt(install, L"graphics", L"lighting") == 0 ? L"off" : L"on");
    }

    const std::wstring optionsPath = Join(install, kOptionsName);
    const std::wstring dinputPath = Join(install, kHookName);
    const std::wstring ddrawPath = Join(install, kDdrawName);
    const std::wstring iniPath = Join(install, kIniName);
    const std::wstring optionsBackup = Join(install, kOptionsBackup);
    const std::wstring dinputBackup = Join(install, kHookBackup);
    const std::wstring ddrawBackup = Join(install, kDdrawBackup);
    const std::wstring iniBackup = Join(install, kIniBackup);

    std::string dinputHash;
    std::string ddrawHash;
    std::string iniHash;
    if (!Sha256Bytes(dinput.data(), dinput.size(), dinputHash) ||
        !Sha256Bytes(ddraw.data(), ddraw.size(), ddrawHash) ||
        !Sha256Bytes(ini.data(), ini.size(), iniHash)) {
        PrintError(L"error: could not hash the embedded payload\n");
        return 1;
    }

    bool existingDinput = FileExists(dinputPath);
    bool existingDdraw = FileExists(ddrawPath);
    bool existingIni = FileExists(iniPath);
    bool existingOptions = FileExists(optionsPath);
    bool backupOptions = existingOptions && !FileExists(optionsBackup);
    bool backupDinput = existingDinput && !FileExists(dinputBackup);
    bool backupDdraw = existingDdraw && !FileExists(ddrawBackup);
    bool backupIni = existingIni && !FileExists(iniBackup);

    if (existingDinput && backupDinput) {
        std::string existingHash;
        if (Sha256File(dinputPath, existingHash) && existingHash == dinputHash) {
            backupDinput = false;  // re-install over our own hook
        }
    }
    if (existingDdraw && backupDdraw) {
        std::string existingHash;
        if (Sha256File(ddrawPath, existingHash) && existingHash == ddrawHash) {
            backupDdraw = false;
        }
    }
    if (existingIni && backupIni) {
        std::string existingHash;
        if (Sha256File(iniPath, existingHash) && existingHash == iniHash) {
            backupIni = false;
        }
    }
    // Updating our own install: the hook files there are ours (an older
    // version, or mw4hook.ini changed by the game), not files to restore.
    if (updating) {
        backupDinput = false;
        backupDdraw = false;
        backupIni = false;
    }

    // (The texture plan's sizes are in texPlan; nothing to sum here.)

    Print(L"\nPlan:\n");
    if (updating) {
        Print(L"  - keep the display settings in options.ini; repair invalid ones (update)\n");
    } else {
        Print(L"  - %ls display keys -> 1024x768, 32-bit; quality settings at their highest\n",
              existingOptions ? L"patch" : L"create");
    }
    Print(L"  - install %ls (%hs)\n", kHookName, dinputHash.c_str());
    Print(L"  - install %ls (%hs)\n", kDdrawName, ddrawHash.c_str());
    Print(L"  - install %ls\n", kIniName);
    if (FileExists(Join(install, kImagehlpName))) {
        Print(L"  - set aside %ls (NVIDIA Hardware Error; restored on uninstall)\n",
              kImagehlpName);
    }
    Print(L"  - create %ls\n", kShortcutName);
    if (useMovies) {
        if (movDownload) {
            Print(L"  - download the movies pack (%llu MB) and install %u upscaled movies in "
                  L"%ls\\\n",
                  manifest.movies.size >> 20, manifest.movies.count, kHdDirName);
        } else if (!hdMovies.empty()) {
            Print(L"  - install %zu upscaled movies in %ls\\ (%llu MB)\n", hdMovies.size(),
                  kHdDirName, movPack.bytes >> 20);
        } else {
            Print(L"  - upscaled movies: skipped, %ls\n", movPack.problem.c_str());
        }
    } else if (oldRecord.count("hd_movies") && oldRecord["hd_movies"] == "1") {
        Print(L"  - remove the upscaled movies from %ls\\\n", kHdDirName);
    }
    if (texAction == kTexInstall) {
        const Manifest* m = TexManifest();
        if (texPlan.fetch.empty()) {
            Print(L"  - refresh the record of %u upscaled texture file(s) (all already up to date)\n",
                  m->textures.count);
        } else if (texPlan.mirror == texPlan.fetch.size()) {
            Print(L"  - install %u changed or missing texture file(s) (%llu MB) from the %ls\\ "
                  L"folder next to the installer (%u already up to date)\n",
                  static_cast<uint32_t>(texPlan.fetch.size()), texPlan.bytes >> 20,
                  kTexMirrorDir, texPlan.have);
        } else {
            Print(L"  - install %u changed or missing texture file(s) of %u (%llu MB; %u from the "
                  L"%ls\\ folder next to the installer, the rest downloaded, about %llu MB)\n",
                  static_cast<uint32_t>(texPlan.fetch.size()), m->textures.count,
                  texPlan.bytes >> 20, texPlan.mirror, kTexMirrorDir,
                  (texPlan.bytes - texPlan.mirror_bytes) >> 20);
        }
    } else if (texAction == kTexKeep && texCurrent) {
        Print(L"  - upscaled textures: already current (%u file(s))\n",
              TexManifest()->textures.count);
    } else if (texAction == kTexKeep) {
        Print(L"  - upscaled textures: kept as installed (no manifest could be used to check)\n");
    } else if (texAction == kTexRemove) {
        Print(L"  - remove the upscaled textures\n");
    }
    if (backupOptions || backupDinput || backupDdraw || backupIni) {
        Print(L"  - backups:");
        if (backupOptions) {
            Print(L" %ls", kOptionsBackup);
        }
        if (backupDinput) {
            Print(L" %ls", kHookBackup);
        }
        if (backupDdraw) {
            Print(L" %ls", kDdrawBackup);
        }
        if (backupIni) {
            Print(L" %ls", kIniBackup);
        }
        Print(L"\n");
    }
    Print(L"\n");

    if (!assumeYes && !PromptYesNo(L"Apply the patch?")) {
        Print(L"Aborted.\n");
        return 3;
    }

    // The movies pack is downloaded now, after the confirmation, checked
    // against the manifest, and removed again after a successful install
    // (it is re-downloadable); one the player put there stays. The textures
    // take their objects one by one while they install.
    std::vector<std::wstring> downloaded;
    if (movDownload) {
        const std::wstring dir = DownloadDir();
        const std::wstring base = UrlBase(manifest_url);
        if (dir.empty()) {
            PrintError(L"warning: no folder to download the movies pack into could be found; "
                       L"it is skipped\n");
            movDownload = false;
        } else {
            Url url;
            const std::wstring name = Utf8ToWide(manifest.movies.file);
            if (ParseUrl(base + name, &url)) {
                std::wstring why;
                bool now = false;
                if (HttpFetchFile(url, dir, name, manifest.movies.size,
                                  manifest.movies.sha256, &why, &now)) {
                    if (now) {
                        downloaded.push_back(Join(dir, name));
                    }
                    movPack = FindMoviesPack(dir);
                    hdMovies = MoviesInPack(movPack, nullptr);
                } else {
                    PrintError(L"warning: %ls\n", why.c_str());
                }
            } else {
                PrintError(L"warning: the manifest's movies URL is not valid\n");
            }
        }
    }

    if (texAction == kTexInstall) {
        Print(L"Upscaled textures: on (%u file(s), Ctrl+F10 in game)\n",
              TexManifest()->textures.count);
    } else if (texAction == kTexKeep) {
        if (texCurrent) {
            Print(L"Upscaled textures: on, already current (%u file(s), Ctrl+F10 in game)\n",
                  TexManifest()->textures.count);
        } else {
            Print(L"Upscaled textures: on, kept as installed (no manifest could be used to "
                  L"check; Ctrl+F10 in game)\n");
        }
    } else if (texAction == kTexRemove) {
        Print(L"Upscaled textures: off\n");
    } else if (wantTextures) {
        if (manifest_tried && !manifest.ok) {
            Print(L"Upscaled textures: not installed - the manifest could not be read (%ls)\n",
                  manifest.error.c_str());
        } else if (no_download) {
            Print(L"Upscaled textures: not installed - downloads are off and no %ls\\ mirror or "
                  L"manifest is next to the installer\n",
                  kTexMirrorDir);
        } else {
            Print(L"Upscaled textures: not installed - the manifest lists no textures\n");
        }
    } else {
        Print(L"Upscaled textures: off\n");
    }
    if (useMovies && !hdMovies.empty()) {
        Print(L"Upscaled movies: on (%zu movie(s), %llu MB)\n", hdMovies.size(),
              movPack.bytes >> 20);
    } else if (useMovies && moviesCurrent) {
        Print(L"Upscaled movies: on, the installed pack is current\n");
    } else if (useMovies) {
        Print(L"Upscaled movies: on, but no pack could be obtained - the movies an earlier "
              L"install put there stay\n");
    }

    StagedHook inputHook, drawHook;
    if (!inputHook.Prepare(dinputPath, dinput) || !drawHook.Prepare(ddrawPath, ddraw)) {
        return 4;
    }

    RollbackState state;
    if (backupOptions && !CopyFileTo(optionsPath, optionsBackup)) {
        PrintError(L"error: could not back up options.ini\n");
        return 1;
    }
    if (backupDinput && !CopyFileTo(dinputPath, dinputBackup)) {
        PrintError(L"error: could not back up dinput.dll\n");
        return 1;
    }
    if (backupDdraw && !CopyFileTo(ddrawPath, ddrawBackup)) {
        PrintError(L"error: could not back up ddraw.dll\n");
        return 1;
    }
    if (backupIni && !CopyFileTo(iniPath, iniBackup)) {
        PrintError(L"error: could not back up mw4hook.ini\n");
        return 1;
    }

    std::wstring error;
    if (!updating) {
        if (!state.BeforeEdit(optionsPath)) {
            PrintError(L"error: could not save options.ini for rollback\n");
            return 1;
        }
        if (!PatchOptionsIni(install, error)) {
            PrintError(L"error: %ls\n", error.c_str());
            Rollback(install, state);
            return 1;
        }
    }

    if (!inputHook.Install(state, dinputPath)) {
        PrintError(L"error: could not install dinput.dll\n");
        Rollback(install, state);
        return 1;
    }

    if (!drawHook.Install(state, ddrawPath)) {
        PrintError(L"error: could not install ddraw.dll\n");
        Rollback(install, state);
        return 1;
    }

    // Upscaled movies (issue #52). A file of the same name that the patch did
    // not install is the player's own and is kept.
    std::map<std::string, std::string> movieRecord, staleMovies;
    bool hdDirCreated = oldRecord.count("hd_dir_created") && oldRecord["hd_dir_created"] == "1";
    if (useMovies && !hdMovies.empty()) {
        const std::wstring hdDir = Join(install, kHdDirName);
        if (!DirectoryExists(hdDir)) {
            if (!CreateDirectoryW(hdDir.c_str(), nullptr)) {
                PrintError(L"error: could not create %ls\n", kHdDirName);
                Rollback(install, state);
                return 1;
            }
            hdDirCreated = true;
            state.hdDirCreated = true;
        }
        HANDLE pack = CreateFileW(movPack.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (pack == INVALID_HANDLE_VALUE) {
            PrintError(L"error: could not open %ls\n", movPack.path.c_str());
            Rollback(install, state);
            return 1;
        }
        int written = 0;
        int kept = 0;
        for (const HdMovie& m : hdMovies) {
            const std::wstring path = Join(hdDir, Utf8ToWide(m.name));
            const bool ours = oldRecord.count("movie." + m.name) != 0;
            if (FileExists(path)) {
                std::string actual;
                if (Sha256File(path, actual) && actual == m.sha256) {
                    movieRecord["movie." + m.name] = m.sha256;
                    ++kept;
                    continue;
                }
                if (!ours) {
                    Print(L"Keeping your own %ls\\%hs\n", kHdDirName, m.name.c_str());
                    continue;
                }
            }
            const std::wstring temp = path + L".mw4patch-new";
            if (!ExtractMovie(pack, m, temp) ||
                !state.Replace(path, temp)) {
                DeleteFileW(temp.c_str());
                PrintError(L"error: could not install %ls\\%hs\n", kHdDirName, m.name.c_str());
                CloseHandle(pack);
                Rollback(install, state);
                return 1;
            }
            movieRecord["movie." + m.name] = m.sha256;
            ++written;
        }
        CloseHandle(pack);
        // Movies an earlier pack installed that this one does not ship.
        for (const auto& pair : oldRecord) {
            if (pair.first.rfind("movie.", 0) == 0 && !movieRecord.count(pair.first)) {
                staleMovies.insert(pair);
            }
        }
        Print(L"Upscaled movies: %d installed, %d already up to date\n", written, kept);
    } else if (useMovies) {
        // No pack could be obtained, or the installed one is current: the
        // movies an earlier install put there stay as they are.
        for (const auto& pair : oldRecord) {
            if (pair.first.rfind("movie.", 0) == 0) {
                movieRecord.insert(pair);
            }
        }
    } else if (updating) {
        staleMovies = oldRecord;
    }

    // Delay all deletions until the new install record and both texture
    // lists are in place. Rollback restores any files replaced in the meantime.
    std::set<std::wstring> keepTextures;
    std::wstring texCachePath;
    PendingFile list, sidecar, recordFile;
    if (texAction == kTexInstall) {
        const auto& texturesToInstall = TexManifest()->textures;
        if (!StageTextureList(install, texturesToInstall.digest, texturesToInstall.files,
                              list, sidecar)) {
            PrintError(L"error: could not stage texture lists\n");
            Rollback(install, state);
            return 1;
        }
        texCachePath = TextureCachePath();
        bool cancelled = false;
        if (!InstallTextureFiles(install, exe_dir, texCachePath, texturesToInstall, texPlan,
                                 !no_download, UrlBase(manifest_url), &keepTextures,
                                 &state.textures, &cancelled)) {
            if (!cancelled) {
                Rollback(install, state);
                return 1;
            }
            // Leave the old list, hashes and digest intact on updates.
            Print(L"Texture download cancelled. Restoring previous textures...\n");
            const bool restored = UndoTextures(install, state.textures);
            state.textures.clear();  // never undo a restored file twice
            if (!restored) {
                PrintError(L"error: texture restoration incomplete. Check the recovery paths above.\n");
                Rollback(install, state);
                return 1;
            }
            texAction = installedTextures == 1 ? kTexKeep : kTexNone;
            Print(L"Cached downloads kept for the next update. Continuing installation.\n");
        }
    }

    // Finalize the config only once we know which textures are installed.
    const bool texturesOn = texAction == kTexInstall || texAction == kTexKeep;
    {
        std::string text(ini.begin(), ini.end());
        SetIniValue(text, "graphics", "hd_textures", texturesOn ? "1" : "0");
        const bool usePortraits = portraits >= 0 ? portraits != 0 : PilotPortraitsEnabled(install);
        SetIniValue(text, "graphics", "pilot_portraits", usePortraits ? "1" : "0");
        Print(L"Remastered pilot portraits: %ls\n", texturesOn && usePortraits ? L"on" : L"off");
        ini.assign(text.begin(), text.end());
    }
    if (!Sha256Bytes(ini.data(), ini.size(), iniHash)) {
        PrintError(L"error: could not hash the embedded payload\n");
        Rollback(install, state);
        return 1;
    }
    PendingFile iniFile;
    if (!iniFile.Stage(iniPath, std::string(ini.begin(), ini.end())) ||
        !iniFile.Install(state, iniPath)) {
        PrintError(L"error: could not install mw4hook.ini\n");
        Rollback(install, state);
        return 1;
    }

    if (!state.BeforeEdit(Join(install, kShortcutName))) {
        PrintError(L"warning: could not save the windowed shortcut, leaving it unchanged\n");
    } else if (!CreateWindowedShortcut(install, kShortcutName, error)) {
        PrintError(L"warning: %ls\n", error.c_str());
    } else {
        state.shortcutWritten = true;
    }

    // Make the player's existing desktop-style shortcut use the windowed
    // launch too. Back it up first so uninstall can restore it.
    const std::wstring existingShortcut = Join(install, kExistingShortcutName);
    const std::wstring existingShortcutBackup =
        Join(install, kExistingShortcutBackup);
    bool updateExistingShortcut = FileExists(existingShortcut);
    if (updateExistingShortcut) {
        if (!FileExists(existingShortcutBackup)) {
            if (!CopyFileTo(existingShortcut, existingShortcutBackup)) {
                PrintError(L"warning: could not back up the existing shortcut; "
                           L"leaving it unchanged\n");
                updateExistingShortcut = false;
            } else {
                state.existingShortcutBackup = true;
            }
        } else {
            state.existingShortcutBackup = true;
        }
    }
    if (updateExistingShortcut && !state.BeforeEdit(existingShortcut)) {
        PrintError(L"warning: could not save the existing shortcut, leaving it unchanged\n");
        updateExistingShortcut = false;
    }
    if (updateExistingShortcut) {
        if (CreateWindowedShortcut(install, kExistingShortcutName, error)) {
            state.existingShortcutWritten = true;
        } else {
            PrintError(L"warning: could not update the existing shortcut: %ls\n",
                       error.c_str());
        }
    }

    // The game's old imagehlp.dll (NVIDIA "Hardware Error", #35). A failure
    // is only a warning: the hook still refuses the game's own load of it.
    bool imagehlpMoved = false;
    const bool imagehlpAside = SetAsideImagehlp(install, &imagehlpMoved);
    state.imagehlpSetAside = imagehlpMoved;
    if (imagehlpMoved) {
        Print(L"Set aside %ls (restored on uninstall)\n", kImagehlpName);
    } else if (!imagehlpAside && FileExists(Join(install, kImagehlpName))) {
        PrintError(L"warning: could not set aside %ls\n", kImagehlpName);
    }

    std::map<std::string, std::string> record;
    record["tool_version"] = WideToUtf8(kToolVersion);
    if (imagehlpAside) {
        record["aside.imagehlp.dll"] = WideToUtf8(kImagehlpAside);
    }
    record["installed_utc"] = WideToUtf8(IsoUtcNow());
    record["install_path"] = WideToUtf8(install);
    record["target_sha256"] = kExpectedExeSha256;
    record["file.dinput.dll"] = dinputHash;
    record["file.ddraw.dll"] = ddrawHash;
    record["file.mw4hook.ini"] = iniHash;
    if (!hdMovies.empty()) {
        record["hd_movies"] = useMovies ? "1" : "0";
        if (useMovies) {
            record["hd_movies_pack"] = movPack.id;
        }
    } else if (useMovies && oldRecord.count("hd_movies") && oldRecord["hd_movies"] == "1") {
        // No pack was obtained, or the installed one is current: the record
        // keeps describing the movies that are still there.
        record["hd_movies"] = "1";
        if (oldRecord.count("hd_movies_pack")) {
            record["hd_movies_pack"] = oldRecord["hd_movies_pack"];
        }
    } else if (oldRecord.count("hd_movies")) {
        record["hd_movies"] = "0";
    }
    if (hdDirCreated) {
        record["hd_dir_created"] = "1";
    }
    record.insert(movieRecord.begin(), movieRecord.end());
    record["hd_textures"] = texturesOn ? "1" : "0";
    if (texturesOn) {
        if (texAction == kTexInstall) {
            record["hd_textures_digest"] = TexManifest()->textures.digest;
        } else if (!texDigest.empty()) {
            record["hd_textures_digest"] = texDigest;
        } else if (oldRecord.count("hd_textures_bundle")) {
            // Kept from a bundle-era install (3.0.2 and earlier): no digest
            // to trust, so a later update compares every file with the
            // manifest instead.
            record["hd_textures_bundle"] = oldRecord["hd_textures_bundle"];
        }
    }
    if (state.shortcutWritten) {
        record["file.shortcut"] = WideToUtf8(kShortcutName);
    }
    if (state.existingShortcutWritten) {
        record["file.existing_shortcut"] = WideToUtf8(kExistingShortcutName);
    }
    if (backupOptions) {
        record["backup.options.ini"] = WideToUtf8(kOptionsBackup);
    }
    if (backupDinput) {
        record["backup.dinput.dll"] = WideToUtf8(kHookBackup);
    }
    if (backupDdraw) {
        record["backup.ddraw.dll"] = WideToUtf8(kDdrawBackup);
    }
    if (backupIni) {
        record["backup.mw4hook.ini"] = WideToUtf8(kIniBackup);
    }
    if (state.existingShortcutBackup) {
        record["backup.existing_shortcut"] =
            WideToUtf8(kExistingShortcutBackup);
    }
    const std::wstring listPath = Join(install, kTexListName);
    const std::wstring hashPath = Join(install, kTexHashesName);
    const bool hadList = FileExists(listPath);
    const bool hadHashes = FileExists(hashPath);
    Settings addedOverrides;
    ConfigureWineOverrides(oldRecord, record, addedOverrides);
    if (!recordFile.Stage(recordPath, RecordText(record)) ||
        (texAction == kTexInstall &&
         (!sidecar.Install(state, hashPath) || !list.Install(state, listPath))) ||
        !recordFile.Install(state, recordPath)) {
        RemoveWineOverrides(addedOverrides);
        PrintError(L"error: could not commit the install record or texture lists\n");
        Rollback(install, state);
        return 1;
    }

    if (!staleMovies.empty()) RemoveRecordedMovies(install, staleMovies);
    if (texAction == kTexInstall) {
        if (hadList) RemoveListedTextures(install, &keepTextures, hadHashes);
        if (!texCachePath.empty()) RemoveTexCache(texCachePath);
    } else if (texAction == kTexRemove) {
        RemoveListedTextures(install);
    }
    state.Commit();

    // An update keeps the player's display choices but repairs values the
    // game cannot use (the "hardware not compatible" dialog). Done last, so a
    // failure here never rolls back the install.
    if (updating) {
        int repaired = 0;
        std::wstring repairError;
        if (!PatchOptionsIni(install, repairError, true, &repaired)) {
            PrintError(L"warning: options.ini not checked: %ls\n", repairError.c_str());
        } else if (repaired > 0) {
            Print(L"Repaired %d invalid display setting(s) in options.ini\n", repaired);
        }
    }

    // Files this run downloaded are re-downloadable and matched against the
    // record by content id, so they are removed again: no gigabytes left in
    // the download folder (the packs the player put there stay).
    for (const std::wstring& file : downloaded) {
        DeleteFileW(file.c_str());
    }
    if (!downloaded.empty()) {
        Print(L"Removed the %zu pack file(s) this run downloaded\n", downloaded.size());
    }

    Print(L"\nInstalled:\n");
    Print(L"  dinput.dll   %hs\n", dinputHash.c_str());
    Print(L"  ddraw.dll    %hs\n", ddrawHash.c_str());
    Print(L"  mw4hook.ini %hs\n", iniHash.c_str());
    Print(L"  record      %ls\n", recordPath.c_str());
    Print(L"\nLaunch with the new shortcut, or:\n  MW4Mercs.exe -window\n");
    return 0;
}

int CommandUninstall(const std::wstring& install, bool assumeYes) {
    Print(L"mw4patch %ls - uninstall\n", kToolVersion);
    Print(L"Install: %ls\n\n", install.c_str());

    if (!DirectoryExists(install)) {
        PrintError(L"error: install directory not found\n");
        return 1;
    }
    const std::wstring exe = Join(install, kGameExe);
    if (!FileExists(exe)) {
        PrintError(L"error: MW4Mercs.exe not found in the install directory\n");
        return 1;
    }
    std::string exeHash;
    if (!Sha256File(exe, exeHash) || exeHash != kExpectedExeSha256) {
        PrintError(L"error: the folder is not a supported MechWarrior 4: Mercenaries 3.1c install; "
                   L"nothing was changed\n");
        return 2;
    }
    if (IsGameRunning()) {
        PrintError(L"error: MW4Mercs.exe is running. Close the game first.\n");
        return 3;
    }

    const std::wstring recordPath = Join(install, kRecordName);
    const std::wstring dinputPath = Join(install, kHookName);
    const std::wstring ddrawPath = Join(install, kDdrawName);
    const std::wstring iniPath = Join(install, kIniName);
    const std::wstring optionsPath = Join(install, kOptionsName);
    const std::wstring dinputBackup = Join(install, kHookBackup);
    const std::wstring ddrawBackup = Join(install, kDdrawBackup);
    const std::wstring iniBackup = Join(install, kIniBackup);
    const std::wstring optionsBackup = Join(install, kOptionsBackup);
    const std::wstring shortcutPath = Join(install, kShortcutName);

    std::map<std::string, std::string> record;
    bool haveRecord = ReadKeyValueFile(recordPath, record);
    if (!haveRecord) {
        Print(L"No install record found; removing known hook files only.\n");
    }

    std::string embeddedDinputHash;
    std::string embeddedDdrawHash;
    std::string embeddedIniHash;
    std::vector<BYTE> dinput;
    std::vector<BYTE> ddraw;
    std::vector<BYTE> ini;
    if (LoadResourceBytes(IDR_HOOK_DLL, dinput)) {
        Sha256Bytes(dinput.data(), dinput.size(), embeddedDinputHash);
    }
    if (LoadResourceBytes(IDR_DDRAW_DLL, ddraw)) {
        Sha256Bytes(ddraw.data(), ddraw.size(), embeddedDdrawHash);
    }
    if (LoadResourceBytes(IDR_HOOK_INI, ini)) {
        Sha256Bytes(ini.data(), ini.size(), embeddedIniHash);
    }

    auto removeIfMatches = [&](const std::wstring& path,
                               const std::string& expected) -> bool {
        if (!FileExists(path)) {
            return true;
        }
        std::string actual;
        if (!Sha256File(path, actual)) {
            PrintError(L"warning: could not hash %ls; leaving it\n", path.c_str());
            return false;
        }
        if (!expected.empty() && actual != expected) {
            PrintError(L"warning: %ls does not match the installed hook; "
                       L"leaving it\n",
                       path.c_str());
            return false;
        }
        return DeleteFileW(path.c_str()) != FALSE;
    };

    std::string recordDinputHash;
    auto it = record.find("file.dinput.dll");
    if (it != record.end()) {
        recordDinputHash = it->second;
    }
    if (recordDinputHash.empty()) {
        recordDinputHash = embeddedDinputHash;
    }
    std::string recordDdrawHash;
    it = record.find("file.ddraw.dll");
    if (it != record.end()) {
        recordDdrawHash = it->second;
    }
    if (recordDdrawHash.empty()) {
        recordDdrawHash = embeddedDdrawHash;
    }
    std::string recordIniHash;
    it = record.find("file.mw4hook.ini");
    if (it != record.end()) {
        recordIniHash = it->second;
    }
    if (recordIniHash.empty()) {
        recordIniHash = embeddedIniHash;
    }

    Print(L"Plan:\n");
    Print(L"  - remove %ls (if it matches our hook)\n", kHookName);
    Print(L"  - remove %ls (if it matches our hook)\n", kDdrawName);
    Print(L"  - remove %ls\n", kIniName);
    Print(L"  - remove %ls\n", kShortcutName);
    if (record.count("hd_movies") && record["hd_movies"] == "1") {
        Print(L"  - remove the upscaled movies the patch installed in %ls\\\n", kHdDirName);
    }
    if (FileExists(Join(install, kTexListName))) {
        Print(L"  - remove the upscaled textures (%ls\\, %ls\\)\n", kTexDirName, kNormalDirName);
    }
    Print(L"  - restore backups\n\n");
    if (!assumeYes && !PromptYesNo(L"Remove the patch?")) {
        Print(L"Aborted.\n");
        return 3;
    }

    removeIfMatches(dinputPath, recordDinputHash);
    removeIfMatches(ddrawPath, recordDdrawHash);
    // mw4hook.ini is the patch's own settings file; the game writes to it
    // (Throttle Decay), so its hash changes. Always remove it (a
    // previous one, if any, is restored from its backup below).
    (void)recordIniHash;
    if (FileExists(iniPath)) {
        DeleteFileW(iniPath.c_str());
    }
    // The hook's per-pilot records (new pilots' pending setup, camouflage).
    DeleteFileW(Join(install, L"mw4hook-pilots.ini").c_str());
    // Input devices the game closed on (issue #34).
    DeleteFileW(Join(install, L"mw4hook-input.ini").c_str());
    // Upscaled movies the patch installed (#52); the player's own are kept.
    if (haveRecord) {
        RemoveRecordedMovies(install, record);
    }
    // Upscaled textures the bundles installed (#69).
    RemoveListedTextures(install);
    // The game's imagehlp.dll, set aside on install (#35).
    if (RestoreImagehlp(install)) {
        Print(L"Restored %ls\n", kImagehlpName);
    }
    // Hook log files: the log folder (since 2026-12-09) and any older ones
    // in the game folder.
    WIN32_FIND_DATAW found{};
    HANDLE find = FindFirstFileW(Join(install, L"mw4hook-*.log").c_str(), &found);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            DeleteFileW(Join(install, found.cFileName).c_str());
        } while (FindNextFileW(find, &found));
        FindClose(find);
    }
    const std::wstring logFolder = Join(install, L"mw4hook-logs");
    find = FindFirstFileW(Join(logFolder, L"mw4hook-*.log").c_str(), &found);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            DeleteFileW(Join(logFolder, found.cFileName).c_str());
        } while (FindNextFileW(find, &found));
        FindClose(find);
    }
    RemoveDirectoryW(logFolder.c_str());  // only when empty: the player's own files stay

    if (FileExists(shortcutPath)) {
        DeleteFileW(shortcutPath.c_str());
    }

    if (FileExists(optionsBackup)) {
        if (CopyFileTo(optionsBackup, optionsPath)) {
            DeleteFileW(optionsBackup.c_str());
            Print(L"Restored options.ini\n");
        } else {
            PrintError(L"warning: could not restore options.ini\n");
        }
    }
    if (FileExists(dinputBackup)) {
        if (!FileExists(dinputPath) || removeIfMatches(dinputPath, recordDinputHash)) {
            if (MoveFileExW(dinputBackup.c_str(), dinputPath.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                Print(L"Restored previous dinput.dll\n");
            }
        } else {
            PrintError(L"warning: left %ls in place; backup kept as %ls\n",
                       dinputPath.c_str(), dinputBackup.c_str());
        }
    }
    if (FileExists(ddrawBackup)) {
        if (!FileExists(ddrawPath) || removeIfMatches(ddrawPath, recordDdrawHash)) {
            if (MoveFileExW(ddrawBackup.c_str(), ddrawPath.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                Print(L"Restored previous ddraw.dll\n");
            }
        } else {
            PrintError(L"warning: left %ls in place; backup kept as %ls\n",
                       ddrawPath.c_str(), ddrawBackup.c_str());
        }
    }
    if (FileExists(iniBackup)) {
        if (MoveFileExW(iniBackup.c_str(), iniPath.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            Print(L"Restored previous mw4hook.ini\n");
        }
    }

    const std::wstring existingShortcutBackup =
        Join(install, kExistingShortcutBackup);
    if (FileExists(existingShortcutBackup)) {
        if (CopyFileTo(existingShortcutBackup,
                       Join(install, kExistingShortcutName))) {
            DeleteFileW(existingShortcutBackup.c_str());
            Print(L"Restored previous shortcut\n");
        }
    }

    RemoveWineOverrides(record);
    DeleteFileW(recordPath.c_str());
    Print(L"\nUninstall complete.\n");
    return 0;
}

int CommandVerify(const std::wstring& install) {
    Print(L"mw4patch %ls - verify\n", kToolVersion);
    Print(L"Install: %ls\n\n", install.c_str());

    const std::wstring exe = Join(install, kGameExe);
    if (!FileExists(exe)) {
        PrintError(L"error: MW4Mercs.exe not found\n");
        return 1;
    }
    std::string exeHash;
    if (!Sha256File(exe, exeHash)) {
        PrintError(L"error: could not hash MW4Mercs.exe\n");
        return 1;
    }
    Print(L"MW4Mercs.exe SHA-256: %hs\n", exeHash.c_str());
    bool exeOk = exeHash == kExpectedExeSha256;
    Print(L"Supported build: %ls\n\n", exeOk ? L"yes" : L"NO");

    VerifyResult verify = VerifyCoreFiles(install, false);

    const std::wstring dinputPath = Join(install, kHookName);
    const std::wstring ddrawPath = Join(install, kDdrawName);
    const std::wstring recordPath = Join(install, kRecordName);
    std::string embeddedHash;
    std::string embeddedDdrawHash;
    std::vector<BYTE> dinput;
    std::vector<BYTE> ddraw;
    if (LoadResourceBytes(IDR_HOOK_DLL, dinput)) {
        Sha256Bytes(dinput.data(), dinput.size(), embeddedHash);
    }
    if (LoadResourceBytes(IDR_DDRAW_DLL, ddraw)) {
        Sha256Bytes(ddraw.data(), ddraw.size(), embeddedDdrawHash);
    }
    if (FileExists(dinputPath)) {
        std::string actual;
        if (Sha256File(dinputPath, actual)) {
            Print(L"dinput.dll hook: %ls\n",
                  actual == embeddedHash ? L"installed (matches)"
                                         : L"present (unknown hash)");
        }
    } else {
        Print(L"dinput.dll hook: not installed\n");
    }
    if (FileExists(ddrawPath)) {
        std::string actual;
        if (Sha256File(ddrawPath, actual)) {
            Print(L"ddraw.dll frontend scaler: %ls\n",
                  actual == embeddedDdrawHash ? L"installed (matches)"
                                              : L"present (unknown hash)");
        }
    } else {
        Print(L"ddraw.dll frontend scaler: not installed\n");
    }
    Print(L"Install record: %ls\n",
          FileExists(recordPath) ? L"present" : L"absent");

    return (exeOk && verify.Ok()) ? 0 : 2;
}

int CommandInfo(const std::wstring& install) {
    Print(L"mw4patch %ls - info\n", kToolVersion);
    Print(L"Install: %ls\n\n", install.c_str());

    const std::wstring optionsPath = Join(install, kOptionsName);
    if (FileExists(optionsPath)) {
        std::vector<BYTE> data;
        if (ReadFileAll(optionsPath, data)) {
            std::string text(data.begin(), data.end());
            Print(L"options.ini display keys:\n");
            size_t start = 0;
            while (start < text.size()) {
                size_t end = text.find('\n', start);
                if (end == std::string::npos) {
                    end = text.size();
                }
                std::string line = TrimAscii(text.substr(start, end - start));
                std::string lower = ToLowerAscii(line);
                if (lower.rfind("screenwidth=", 0) == 0 ||
                    lower.rfind("screenheight=", 0) == 0 ||
                    lower.rfind("bitdepth=", 0) == 0 ||
                    lower.rfind("windowed=", 0) == 0 ||
                    lower.rfind("videodriverindex=", 0) == 0) {
                    Print(L"  %hs\n", line.c_str());
                }
                start = end + 1;
            }
        }
    } else {
        Print(L"options.ini: absent\n");
    }

    const std::wstring recordPath = Join(install, kRecordName);
    std::map<std::string, std::string> record;
    if (ReadKeyValueFile(recordPath, record)) {
        Print(L"\nInstall record:\n");
        for (const auto& pair : record) {
            Print(L"  %hs=%hs\n", pair.first.c_str(), pair.second.c_str());
        }
    } else {
        Print(L"\nInstall record: absent\n");
    }
    return 0;
}

void PrintUsage() {
    Print(L"mw4patch %ls\n", kToolVersion);
    Print(L"Usage:\n");
    Print(L"  mw4patch.exe install   [install-dir] [--yes] [--mw5 | --no-mw5]\n"
          L"                         [--full-company | --no-full-company]\n"
          L"                         [--solaris-full-strength | --no-solaris-full-strength]\n"
          L"                         [--hd-movies | --no-hd-movies]\n"
          L"                         [--hd-textures | --no-hd-textures]\n"
          L"                         [--pilot-portraits | --no-pilot-portraits]\n"
          L"                         [--no-download] [--manifest-url <url>]\n");
    Print(L"  mw4patch.exe uninstall [install-dir] [--yes]\n");
    Print(L"  mw4patch.exe verify    [install-dir]\n");
    Print(L"  mw4patch.exe info      [install-dir]\n");
    Print(L"  mw4patch.exe texfiles  <list> <out-dir>  (stage the texture objects and fragment)\n");
    Print(L"  mw4patch.exe bundle    <list> <out-dir> [<pack version>]  (texture bundles, deprecated)\n");
    Print(L"  mw4patch.exe moviespack <folder> <out-dir> [<pack version>]  (movies pack)\n");
    Print(L"\nIf install-dir is omitted, the current directory is used.\n");
    Print(L"The HD movies are installed from the %ls*.mw4mov pack next to\n"
          L"mw4patch.exe or downloaded from the release host when it is missing;\n"
          L"the upscaled textures are taken file by file from the textures\\ mirror\n"
          L"next to mw4patch.exe (a copy of the manifest there lists them) or from\n"
          L"the host, only what is missing or changed (--no-download stops all\n"
          L"fetching).\n",
          kMoviePackPrefix);
}

std::wstring DefaultInstall() {
    wchar_t buffer[MAX_PATH] = {};
    DWORD length = GetCurrentDirectoryW(MAX_PATH, buffer);
    if (length == 0 || length >= MAX_PATH) {
        return std::wstring();
    }
    return buffer;
}

std::wstring NormalizePath(const std::wstring& path) {
    wchar_t buffer[MAX_PATH];
    DWORD length = GetFullPathNameW(path.c_str(), MAX_PATH, buffer, nullptr);
    if (length == 0 || length >= MAX_PATH) {
        return path;
    }
    std::wstring result = buffer;
    while (result.size() > 3 && (result.back() == L'\\' || result.back() == L'/')) {
        result.pop_back();
    }
    return result;
}

// ---------------------------------------------------------------------------
// Double-click mode. Explorer starts the patcher with no arguments in a
// console of its own that closes as soon as the process exits, so: find the
// game folder automatically (or ask for it), offer install or uninstall, and
// wait for Enter before closing.
// ---------------------------------------------------------------------------

bool OwnsConsole() {
    DWORD processes[4] = {};
    return GetConsoleProcessList(processes, 4) <= 1;
}

void WaitForEnter() {
    Print(L"\nPress Enter to close...");
    wchar_t buffer[16] = {};
    fgetws(buffer, 16, stdin);
}

bool IsGameDir(const std::wstring& dir) {
    return !dir.empty() && FileExists(Join(dir, L"MW4Mercs.exe"));
}

std::wstring ExeDir() {
    wchar_t buffer[MAX_PATH] = {};
    DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return std::wstring();
    }
    std::wstring path = buffer;
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

std::wstring FindGameDir() {
    const std::wstring exe = ExeDir();
    const std::wstring folder = L"Mechwarrior Mercenaries - Mektek Mekpak";
    std::vector<std::wstring> candidates = {exe, DefaultInstall()};
    // Repository layout: dist\mw4patch.exe next to MekTek\<game folder>.
    if (!exe.empty()) {
        candidates.push_back(Join(Join(Join(exe, L".."), L"MekTek"), folder));
    }
    wchar_t programs[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"ProgramFiles(x86)", programs, MAX_PATH)) {
        candidates.push_back(Join(Join(programs, L"MekTek.net"), folder));
    }
    if (GetEnvironmentVariableW(L"ProgramFiles", programs, MAX_PATH)) {
        candidates.push_back(Join(Join(programs, L"MekTek.net"), folder));
    }
    for (const std::wstring& candidate : candidates) {
        if (IsGameDir(candidate)) {
            return NormalizePath(candidate);
        }
    }
    return std::wstring();
}

std::wstring AskGameDir() {
    for (;;) {
        Print(L"Could not find MW4Mercs.exe automatically.\n");
        Print(L"Drag the game folder (or MW4Mercs.exe) into this window and press Enter,\n");
        Print(L"or press Enter on an empty line to quit:\n> ");
        wchar_t buffer[MAX_PATH * 2] = {};
        if (!fgetws(buffer, MAX_PATH * 2, stdin)) {
            return std::wstring();
        }
        std::wstring path = buffer;
        while (!path.empty() && (path.back() == L'\n' || path.back() == L'\r' ||
                                 path.back() == L' ' || path.back() == L'"')) {
            path.pop_back();
        }
        while (!path.empty() && (path.front() == L' ' || path.front() == L'"')) {
            path.erase(0, 1);
        }
        if (path.empty()) {
            return std::wstring();
        }
        const std::wstring exe_name = L"mw4mercs.exe";
        if (path.size() >= exe_name.size() &&
            _wcsicmp(path.c_str() + path.size() - exe_name.size(), exe_name.c_str()) == 0) {
            size_t slash = path.find_last_of(L"\\/");
            path = slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
        }
        if (IsGameDir(path)) {
            return NormalizePath(path);
        }
        Print(L"\nMW4Mercs.exe is not in: %ls\n\n", path.c_str());
    }
}

int RunInteractive() {
    Print(L"mw4patch %ls - MechWarrior 4: Mercenaries 3.1c compatibility patch\n\n",
          kToolVersion);
    std::wstring install = FindGameDir();
    if (install.empty()) {
        install = AskGameDir();
        if (install.empty()) {
            Print(L"Nothing done.\n");
            return 3;
        }
    }
    if (FileExists(Join(install, kRecordName))) {
        Print(L"The patch is already installed in:\n  %ls\n\n", install.c_str());
        return CommandUninstall(install, false);
    }
    return CommandInstall(install, false);
}

}  // namespace

#ifdef MW4PATCH_GUI
// ---------------------------------------------------------------------------
// GUI installer (MW4Mercs-ModernizationPatch-Setup.exe). Same install/uninstall
// code as the command line build; this is only the window around it.
// ---------------------------------------------------------------------------
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <thread>

namespace gui {

enum : int {
    kIdFolder = 100,
    kIdBrowse,
    kIdStatus,
    kIdWindowed,
    kIdDecay,
    kIdMw5,
    kIdCompany,
    kIdLog,
    kIdInstall,
    kIdUninstall,
    kIdClose,
    kIdMovies,  // after the others: the regression test uses the IDs above
    kIdPlay,
    kIdTextures,  // 113 (was the Direct3D 11 checkbox, always on since 3.0.0)
    kIdSolaris,
    kIdGameDownload,
    kIdPortraits,
    kIdCancelTextures,
    kIdLicenses,
};
constexpr wchar_t kGameDownloadUrl[] =
    L"https://www.moddb.com/games/mechwarrior-4-mercenaries/downloads/mw4-mercs-mektek";
constexpr UINT kMsgTexturePhase = WM_APP + 3;
constexpr UINT kMsgLog = WM_APP + 1;   // lParam: heap string (free())
constexpr UINT kMsgDone = WM_APP + 2;  // wParam: result, lParam: 1 install, 2 uninstall
constexpr UINT_PTR kCheckTimer = 1;

HWND g_wnd = nullptr;
HWND g_folder = nullptr;
HWND g_status = nullptr;
HWND g_mw5 = nullptr;
HWND g_company = nullptr;
HWND g_solaris = nullptr;
HWND g_movies = nullptr;
HWND g_textures = nullptr;
HWND g_portraits = nullptr;
HWND g_play = nullptr;
// What the textures component can draw on next to the installer: the
// manifest copy (the release stages one there) or the textures\ mirror.
struct GuiTex {
    bool present = false;
    uint32_t files = 0;
    uint64_t bytes = 0;  // installed
};
GuiTex g_tex;
MovPack g_mov;        // the movies pack next to the installer
// From the command line: --no-download stops the HD packs from being fetched
// from the release host; --manifest-url overrides where they come from (a
// regression-test helper).
bool g_no_download = false;
std::wstring g_manifest_url;
// The folder the optional checkboxes were last set for: a different folder
// gets its installed choices, or the defaults (unticked) when the patch is
// not installed there, never the previous folder's.
std::wstring g_choices_dir;
HWND g_log = nullptr;
HWND g_cancelTextures = nullptr;
bool g_cancelAccepted = false;
HWND g_install = nullptr;
HWND g_uninstall = nullptr;
HWND g_browse = nullptr;
HFONT g_font = nullptr;
HFONT g_title_font = nullptr;
HFONT g_mono = nullptr;
int g_dpi = 96;
bool g_busy = false;
bool g_supported = false;
bool g_installed = false;

int S(int v) { return MulDiv(v, g_dpi, 96); }

constexpr int kFormWidth = 612;
constexpr int kFormHeight = 796;
int g_min_width = 0;

struct ControlLayout {
    HWND hwnd;
    int id, x, y, width, height;
};
std::vector<ControlLayout> g_controls;

void LayoutForm(HWND hwnd, int scroll_delta = 0) {
    if (g_controls.empty()) {
        return;
    }
    RECT client{};
    GetClientRect(hwnd, &client);
    SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS};
    info.nMax = S(kFormHeight) - 1;
    info.nPage = client.bottom;
    info.nPos = GetScrollPos(hwnd, SB_VERT) + scroll_delta;
    // Windows clamps the position and hides the bar when the whole form fits.
    const int pos = SetScrollInfo(hwnd, SB_VERT, &info, TRUE);
    GetClientRect(hwnd, &client);  // The bar can change the available width.
    const int dx = client.right - S(kFormWidth);
    const int dy = (std::max<int>)(0, client.bottom - S(kFormHeight));
    HDWP batch = BeginDeferWindowPos(static_cast<int>(g_controls.size()));
    for (const auto& c : g_controls) {
        const bool right = c.id == kIdInstall || c.id == kIdUninstall || c.id == kIdClose;
        const bool bottom = right || c.id == kIdPlay || c.id == kIdCancelTextures;
        const int x = c.x + (right || c.id == kIdBrowse ? dx : 0);
        const int y = c.y + (bottom ? dy : 0) - pos;
        const int width = c.width + (bottom || c.id == kIdBrowse ? 0 : dx);
        const int height = c.height + (c.id == kIdLog ? dy : 0);
        batch = DeferWindowPos(batch, c.hwnd, nullptr, x, y, width, height,
                               SWP_NOZORDER | SWP_NOACTIVATE);
        if (!batch) {
            return;
        }
    }
    EndDeferWindowPos(batch);
}

void ScrollForm(HWND hwnd, int action) {
    SCROLLINFO info{sizeof(info), SIF_ALL};
    if (!GetScrollInfo(hwnd, SB_VERT, &info) || info.nPage == 0) {
        return;
    }
    const int page = static_cast<int>(info.nPage);
    switch (action) {
        case SB_TOP: LayoutForm(hwnd, -info.nPos); break;
        case SB_BOTTOM: LayoutForm(hwnd, info.nMax - info.nPos); break;
        case SB_LINEUP: LayoutForm(hwnd, -S(20)); break;
        case SB_LINEDOWN: LayoutForm(hwnd, S(20)); break;
        case SB_PAGEUP: LayoutForm(hwnd, -page); break;
        case SB_PAGEDOWN: LayoutForm(hwnd, page); break;
        case SB_THUMBPOSITION:
        case SB_THUMBTRACK: LayoutForm(hwnd, info.nTrackPos - info.nPos); break;
    }
}

void ShowFocusedControl() {
    HWND focus = GetFocus();
    if (!IsChild(g_wnd, focus)) {
        return;
    }
    RECT control{}, client{};
    GetWindowRect(focus, &control);
    MapWindowPoints(nullptr, g_wnd, reinterpret_cast<POINT*>(&control), 2);
    GetClientRect(g_wnd, &client);
    if (control.top < 0 || control.bottom > client.bottom) {
        LayoutForm(g_wnd, control.top < 0 ? control.top - S(16)
                                           : control.bottom - client.bottom + S(16));
    }
}

void Sink(const wchar_t* text) {
    std::wstring t;
    for (const wchar_t* p = text; *p; ++p) {
        if (*p == L'\n') {
            t += L"\r\n";
        } else {
            t += *p;
        }
    }
    PostMessageW(g_wnd, kMsgLog, 0, reinterpret_cast<LPARAM>(_wcsdup(t.c_str())));
}

std::wstring FolderText() {
    wchar_t buffer[MAX_PATH * 2] = {};
    GetWindowTextW(g_folder, buffer, MAX_PATH * 2);
    std::wstring path = buffer;
    while (!path.empty() && (path.back() == L' ' || path.back() == L'"')) {
        path.pop_back();
    }
    while (!path.empty() && (path.front() == L' ' || path.front() == L'"')) {
        path.erase(0, 1);
    }
    const std::wstring exe_name = L"mw4mercs.exe";
    if (path.size() >= exe_name.size() &&
        _wcsicmp(path.c_str() + path.size() - exe_name.size(), exe_name.c_str()) == 0) {
        size_t slash = path.find_last_of(L"\\/");
        path = slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
    }
    return path.empty() ? path : NormalizePath(path);
}

void UpdatePortraitAvailability() {
    EnableWindow(g_portraits, !g_busy && SendMessageW(g_textures, BM_GETCHECK, 0, 0) == BST_CHECKED);
}

void UpdateState() {
    const std::wstring dir = FolderText();
    g_supported = false;
    g_installed = false;
    const wchar_t* status = L"";
    if (dir.empty()) {
        status = L"Choose the folder that contains MW4Mercs.exe.";
    } else if (!IsGameDir(dir)) {
        status = L"MW4Mercs.exe was not found in this folder.";
    } else {
        std::string hash;
        if (Sha256File(Join(dir, kGameExe), hash) && hash == kExpectedExeSha256) {
            g_supported = true;
            g_installed = FileExists(Join(dir, kRecordName));
            status = g_installed ? L"\x2714  MechWarrior 4: Mercenaries 3.1c - the patch is installed."
                                 : L"\x2714  MechWarrior 4: Mercenaries 3.1c found.";
        } else {
            status = L"This MW4Mercs.exe is not the supported 3.1c version (51.03.01.0030).";
        }
    }
    SetWindowTextW(g_status, status);
    const bool new_folder = _wcsicmp(dir.c_str(), g_choices_dir.c_str()) != 0;
    if (g_installed) {
        SendMessageW(g_mw5, BM_SETCHECK, InstalledMw5(dir) == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(g_company, BM_SETCHECK,
                     InstalledFullCompany(dir) == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(g_solaris, BM_SETCHECK,
                     InstalledSolaris(dir) == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(g_movies, BM_SETCHECK,
                     InstalledHdMovies(dir) != 0 ? BST_CHECKED : BST_UNCHECKED, 0);
        // Installed textures stay ticked.
        const int textures = InstalledHdTextures(dir);
        SendMessageW(g_textures, BM_SETCHECK,
                     textures != 0 ? BST_CHECKED : BST_UNCHECKED, 0);
    } else if (new_folder) {
        SendMessageW(g_mw5, BM_SETCHECK, BST_UNCHECKED, 0);
        SendMessageW(g_company, BM_SETCHECK, BST_UNCHECKED, 0);
        SendMessageW(g_solaris, BM_SETCHECK, BST_UNCHECKED, 0);
        // Both HD components are on by default (owner decision 2026-12-11):
        // missing packs are downloaded from the release host.
        SendMessageW(g_textures, BM_SETCHECK, BST_CHECKED, 0);
        SendMessageW(g_movies, BM_SETCHECK, BST_CHECKED, 0);
    }
    if (new_folder) {
        SendMessageW(g_portraits, BM_SETCHECK,
                     !g_installed || PilotPortraitsEnabled(dir) ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    g_choices_dir = dir;
    SetWindowTextW(g_install, g_installed ? L"Update" : L"Install");
    EnableWindow(g_install, g_supported && !g_busy);
    EnableWindow(g_uninstall, g_installed && !g_busy);
    EnableWindow(GetDlgItem(g_wnd, kIdLicenses), !g_busy);
    EnableWindow(g_browse, !g_busy);
    EnableWindow(g_folder, !g_busy);
    EnableWindow(g_mw5, !g_busy);
    EnableWindow(g_company, !g_busy);
    EnableWindow(g_solaris, !g_busy);
    EnableWindow(g_movies, !g_busy);
    EnableWindow(g_textures, !g_busy);
    UpdatePortraitAvailability();
    EnableWindow(g_play, g_installed && !g_busy);
}

// Starts the game the way the patch's shortcut does (-window, game folder as
// the working directory), then closes the installer.
void LaunchGame() {
    const std::wstring dir = FolderText();
    if (IsGameRunning()) {
        MessageBoxW(g_wnd, L"MechWarrior 4 is already running.", L"Play",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    const std::wstring shortcut = Join(dir, kShortcutName);
    const std::wstring exe = Join(dir, kGameExe);
    if (!RunningUnderWine() && IsProcessElevated()) {
        // The game folder needed elevation to install, but the game itself
        // must not inherit the administrator token (see issue #191).
        DWORD error = 0;
        if (!StartAsShellUser(exe, L"-window", dir, &error)) {
            wchar_t message[512];
            swprintf_s(message,
                       L"The installer is running as administrator and could not start the game "
                       L"with standard user rights%s%lu%s.\n\nStart the game from its windowed "
                       L"shortcut instead.",
                       error ? L" (Windows error " : L"", error, error ? L")" : L"");
            MessageBoxW(g_wnd, message, L"Play", MB_OK | MB_ICONWARNING);
            return;
        }
        DestroyWindow(g_wnd);
        return;
    }
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.lpVerb = L"open";
    // Start MW4Mercs.exe -window directly (issue #73), not through a shortcut.
    (void)shortcut;
    info.lpFile = exe.c_str();
    info.lpParameters = L"-window";
    info.lpDirectory = dir.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info)) {
        MessageBoxW(g_wnd, L"The game could not be started.", L"Play", MB_OK | MB_ICONWARNING);
        return;
    }
    DestroyWindow(g_wnd);
}

void Browse() {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog)))) {
        return;
    }
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(L"Select the MechWarrior 4: Mercenaries folder (contains MW4Mercs.exe)");
    if (SUCCEEDED(dialog->Show(g_wnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                SetWindowTextW(g_folder, path);
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
    UpdateState();
}

// Folders under Program Files usually need administrator rights.
bool CanWrite(const std::wstring& dir) {
    const std::wstring probe = Join(dir, L"mw4patch-write-test.tmp");
    HANDLE file = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(file);
    return true;
}

bool RestartAsAdmin(const std::wstring& dir) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring params = L"--dir \"" + dir + L"\"";
    if (SendMessageW(g_mw5, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        params += L" --mw5";
    }
    if (SendMessageW(g_company, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        params += L" --full-company";
    }
    params += SendMessageW(g_solaris, BM_GETCHECK, 0, 0) == BST_CHECKED
                  ? L" --solaris-full-strength" : L" --no-solaris-full-strength";
    params += SendMessageW(g_movies, BM_GETCHECK, 0, 0) == BST_CHECKED ? L" --hd-movies"
                                                                       : L" --no-hd-movies";
    params += SendMessageW(g_textures, BM_GETCHECK, 0, 0) == BST_CHECKED ? L" --hd-textures"
                                                                          : L" --no-hd-textures";
    params += SendMessageW(g_portraits, BM_GETCHECK, 0, 0) == BST_CHECKED
                  ? L" --pilot-portraits" : L" --no-pilot-portraits";
    if (g_no_download) {
        params += L" --no-download";
    }
    if (!g_manifest_url.empty()) {
        params += L" --manifest-url \"" + g_manifest_url + L"\"";
    }
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.lpVerb = L"runas";
    info.lpFile = exe;
    info.lpParameters = params.c_str();
    info.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&info) != FALSE;
}

void Run(int action) {
    const std::wstring dir = FolderText();
    if (!CanWrite(dir)) {
        if (MessageBoxW(g_wnd,
                        L"Windows does not allow changes in this folder without administrator "
                        L"rights.\n\nRestart the installer as administrator?",
                        L"Administrator rights needed", MB_YESNO | MB_ICONQUESTION) == IDYES &&
            RestartAsAdmin(dir)) {
            DestroyWindow(g_wnd);
        }
        return;
    }
    if (action == 2 &&
        MessageBoxW(g_wnd,
                    L"Remove the patch? The game's own files were never changed; your previous "
                    L"options.ini and shortcut are restored.",
                    L"Uninstall", MB_YESNO | MB_ICONQUESTION) != IDYES) {
        return;
    }
    const bool mw5 = SendMessageW(g_mw5, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool company = SendMessageW(g_company, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool solaris = SendMessageW(g_solaris, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool movies = SendMessageW(g_movies, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool textures = SendMessageW(g_textures, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool portraits = SendMessageW(g_portraits, BM_GETCHECK, 0, 0) == BST_CHECKED;
    g_busy = true;
    g_cancelAccepted = false;
    UpdateState();
    SetWindowTextW(g_log, L"");
    const bool no_download = g_no_download;
    const std::wstring manifest_url = g_manifest_url.empty() ? kManifestUrl : g_manifest_url;
    std::thread([dir, mw5, company, solaris, movies, textures, portraits, no_download, manifest_url, action]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const int result =
            action == 1
                ? CommandInstall(dir, true, mw5, company, solaris, movies, textures, portraits,
                                 no_download, manifest_url)
                : CommandUninstall(dir, true);
        CoUninitialize();
        PostMessageW(g_wnd, kMsgDone, static_cast<WPARAM>(result), action);
    }).detach();
}

void Finished(int result, int action) {
    g_busy = false;
    UpdateState();
    if (action == 2) {
        MessageBoxW(g_wnd,
                    result == 0 ? L"The patch was removed."
                                : L"Uninstall did not complete. See the log for details.",
                    L"Uninstall", MB_OK | (result == 0 ? MB_ICONINFORMATION : MB_ICONWARNING));
        return;
    }
    if (result != 0) {
        const wchar_t* why = result == 4 ? L"Could not prepare the new DLLs. No installed files "
                                           L"were replaced. See the log for details."
                           : result == 3 ? L"Close MechWarrior 4 and try again."
                           : result == 2 ? L"This is not an unmodified MechWarrior 4: "
                                           L"Mercenaries 3.1c install. Nothing was changed."
                                         : L"See the log for details. Nothing was left half "
                                           L"installed.";
        MessageBoxW(g_wnd, why, L"Installation failed", MB_OK | MB_ICONWARNING);
        return;
    }
    std::wstring text =
        L"The patch is installed.\n\n"
        L"\x2022 Windowed / borderless: Options > Video > Windowed (Alt+Enter switches)\n"
        L"\x2022 Direct3D 11 with per-pixel lighting: Ctrl+F10 in "
        L"a mission switches the new look off and back on\n"
        L"\x2022 Throttle Decay: Options > Game (off until you turn it on)";
    if (SendMessageW(g_mw5, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        text += L"\n\x2022 MechWarrior 5-style controls: new pilots get them automatically; "
                L"for an existing pilot press DEFAULT in Options > Controls, then OK";
    }
    if (SendMessageW(g_company, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        text += L"\n\x2022 Full company allows 7 lancemates except on solo missions, Checkmate, "
                L"Hesperus 2 - Escort and Spaceport (3). A second lance needs a commander.";
    }
    if (SendMessageW(g_solaris, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        text += L"\n\x2022 Solaris Light and Medium matches skip the opening fuel tank blasts.";
    }
    if (SendMessageW(g_movies, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        text += L"\n\x2022 Upscaled movies: the intros, campaign movies and menu loops play "
                L"in high resolution";
    }
    if (g_cancelAccepted) {
        text += L"\n\nTexture download cancelled. Previous textures were kept. "
                L"Select Upscaled textures and click Update to resume.";
    }
    text += L"\n\nPress Play to start the game.";
    MessageBoxW(g_wnd, text.c_str(), L"Installed", MB_OK | MB_ICONINFORMATION);
}

HWND Child(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h,
           int id, HFONT font = nullptr) {
    HWND hwnd = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w),
                                S(h), g_wnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                GetModuleHandleW(nullptr), nullptr);
    g_controls.push_back({hwnd, id, S(x), S(y), S(w), S(h)});
    SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : g_font), TRUE);
    return hwnd;
}

void CreateControls(const std::wstring& initial_dir, bool initial_mw5, bool initial_company,
                    bool initial_movies, bool initial_textures) {
    // The initial choices belong to the initial folder (passed on an
    // administrator restart, or read from its install).
    g_choices_dir = initial_dir;
    std::wstring title =
        std::wstring(L"MechWarrior 4 Mercenaries Modernization Patch (") + kToolVersion + L")";
    Child(L"STATIC", title.c_str(), 0, 16, 14, 580, 26, 0, g_title_font);
    Child(WC_LINK,
          L"This patch requires MekTek 3.1c (build 51.03.01.0030).   "
          L"<a>Download the game from ModDB</a>",
          WS_TABSTOP, 16, 44, 580, 20, kIdGameDownload);

    Child(L"STATIC", L"Game folder (contains MW4Mercs.exe):", 0, 16, 76, 400, 18, 0);
    g_folder = Child(L"EDIT", initial_dir.c_str(), WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 16,
                     96, 480, 24, kIdFolder);
    g_browse = Child(L"BUTTON", L"Browse...", WS_TABSTOP | BS_PUSHBUTTON, 504, 95, 92, 26,
                     kIdBrowse);
    g_status = Child(L"STATIC", L"", 0, 16, 126, 580, 20, kIdStatus);

    Child(L"BUTTON", L"Components", BS_GROUPBOX, 16, 154, 580, 458, 0);
    HWND windowed = Child(L"BUTTON", L"Windowed mode and display fixes (required)",
                          BS_AUTOCHECKBOX, 30, 176, 550, 20, kIdWindowed);
    SendMessageW(windowed, BM_SETCHECK, BST_CHECKED, 0);
    EnableWindow(windowed, FALSE);
    Child(L"STATIC",
          L"Alt+Enter switches between windowed and borderless fullscreen. Ctrl+F10 toggles "
          L"remastered graphics in missions. Includes frame rate, audio and terrain fixes.",
          0, 50, 197, 530, 32, 0);
    HWND decay = Child(L"BUTTON", L"Throttle Decay setting (included)", BS_AUTOCHECKBOX, 30,
                       234, 550, 20, kIdDecay);
    SendMessageW(decay, BM_SETCHECK, BST_CHECKED, 0);
    EnableWindow(decay, FALSE);
    Child(L"STATIC",
          L"Adds a Throttle Decay On/Off switch to Options > Game. Off until you turn it on.", 0,
          50, 255, 530, 18, 0);
    g_mw5 = Child(L"BUTTON", L"MechWarrior 5-style controls (optional)",
                  WS_TABSTOP | BS_AUTOCHECKBOX, 30, 278, 550, 20, kIdMw5);
    SendMessageW(g_mw5, BM_SETCHECK, initial_mw5 ? BST_CHECKED : BST_UNCHECKED, 0);
    Child(L"STATIC",
          L"MW5-style keys (X full stop, P power, numpad throttle presets), faster W/S throttle "
          L"and mouse aiming with an aim point the torso turns to.",
          0, 50, 299, 530, 32, 0);
    g_company = Child(L"BUTTON", L"Full company in campaign missions (optional, experimental)",
                      WS_TABSTOP | BS_AUTOCHECKBOX, 30, 336, 550, 20, kIdCompany);
    SendMessageW(g_company, BM_SETCHECK, initial_company ? BST_CHECKED : BST_UNCHECKED, 0);
    Child(L"STATIC",
          L"Field up to 8 'Mechs. Checkmate, Hesperus 2 - Escort and Spaceport keep 4. Solo stays solo.",
          0, 50, 357, 530, 18, 0);
    g_solaris = Child(L"BUTTON", L"Full-strength Solaris opponents (optional)",
                      WS_TABSTOP | BS_AUTOCHECKBOX, 30, 381, 550, 20, kIdSolaris);
    Child(L"STATIC", L"Skip the opening fuel tank blasts in Light and Medium arena matches.",
          0, 50, 402, 530, 18, 0);
    std::wstring movies_label;
    if (!g_mov.path.empty()) {
        movies_label = L"Upscaled movies (optional, " + std::to_wstring(g_mov.bytes >> 20) +
                       L" MB)";
    } else {
        movies_label = L"Upscaled movies (optional, about 270 MB; downloaded when missing)";
    }
    g_movies = Child(L"BUTTON", movies_label.c_str(), WS_TABSTOP | BS_AUTOCHECKBOX, 30, 432, 550,
                     20, kIdMovies);
    SendMessageW(g_movies, BM_SETCHECK, initial_movies ? BST_CHECKED : BST_UNCHECKED, 0);
    Child(L"STATIC",
          L"The intros, campaign movies and menu loops in high resolution (AI-upscaled from "
          L"the originals). The game's own movies stay as they are.",
          0, 50, 453, 530, 32, 0);
    std::wstring textures_label;
    std::wstring textures_text;
    if (g_tex.present) {
        textures_label = L"Upscaled textures (" + std::to_wstring(g_tex.files) +
                         L" files, " + std::to_wstring(g_tex.bytes >> 20) + L" MB installed)";
        textures_text = L"Sharper 'Mech, terrain and building textures, upscaled from the game's "
                        L"own art. Ctrl+F10 in a mission switches back to the original look.";
    } else {
        textures_label = L"Upscaled textures (about 8.5 GB; downloaded when missing)";
        textures_text = L"Sharper 'Mech, terrain and building textures. Updates download only "
                        L"missing or changed files. Ctrl+F10 in a mission restores the original look.";
    }
    g_textures = Child(L"BUTTON", textures_label.c_str(), WS_TABSTOP | BS_AUTOCHECKBOX, 30, 492,
                       550, 20, kIdTextures);
    SendMessageW(g_textures, BM_SETCHECK, initial_textures ? BST_CHECKED : BST_UNCHECKED, 0);
    Child(L"STATIC", textures_text.c_str(), 0, 50, 513, 530, 48, 0);
    g_portraits = Child(L"BUTTON", L"Remastered pilot portraits (requires upscaled textures)",
                        WS_TABSTOP | BS_AUTOCHECKBOX, 30, 562, 550, 20, kIdPortraits);
    Child(L"STATIC", L"Uncheck to use the original portraits for all 22 lancemates, Castle and Spectre.",
          0, 50, 583, 530, 20, 0);

    Child(WC_LINK, L"<a>Decoder licenses</a>", WS_TABSTOP, 467, 74, 128, 20, kIdLicenses);
    g_log = Child(L"EDIT", L"",
                  WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 16, 624,
                  580, 114, kIdLog, g_mono);
    g_play = Child(L"BUTTON", L"Play", WS_TABSTOP | BS_PUSHBUTTON, 16, 750, 96, 30, kIdPlay);
    g_cancelTextures = Child(L"BUTTON", L"Cancel textures", WS_TABSTOP | BS_PUSHBUTTON,
                             122, 750, 156, 30, kIdCancelTextures);
    ShowWindow(g_cancelTextures, SW_HIDE);
    g_install = Child(L"BUTTON", L"Install", WS_TABSTOP | BS_DEFPUSHBUTTON, 288, 750, 96, 30,
                      kIdInstall);
    g_uninstall =
        Child(L"BUTTON", L"Uninstall", WS_TABSTOP | BS_PUSHBUTTON, 394, 750, 96, 30, kIdUninstall);
    Child(L"BUTTON", L"Close", WS_TABSTOP | BS_PUSHBUTTON, 500, 750, 96, 30, kIdClose);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_GETMINMAXINFO: {
            auto* limits = reinterpret_cast<MINMAXINFO*>(lparam);
            limits->ptMinTrackSize = {g_min_width, S(200)};
            return 0;
        }
        case WM_SIZE:
            if (wparam != SIZE_MINIMIZED) {
                LayoutForm(hwnd);
            }
            return 0;
        case WM_VSCROLL:
            if (!lparam) {
                ScrollForm(hwnd, LOWORD(wparam));
                return 0;
            }
            break;
        case WM_MOUSEWHEEL: {
            static int remainder = 0;
            remainder += GET_WHEEL_DELTA_WPARAM(wparam);
            const int ticks = remainder / WHEEL_DELTA;
            remainder %= WHEEL_DELTA;
            if (ticks) {
                UINT lines = 3;
                SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
                RECT client{};
                GetClientRect(hwnd, &client);
                const int step = lines == WHEEL_PAGESCROLL ? client.bottom
                                  : (std::min<int>)(client.bottom, S(20) * lines);
                LayoutForm(hwnd, -ticks * step);
            }
            return 0;
        }
        case WM_NOTIFY: {
            const auto* header = reinterpret_cast<const NMHDR*>(lparam);
            if (header->idFrom == kIdLicenses &&
                (header->code == NM_CLICK || header->code == NM_RETURN)) {
                if (g_busy) return 0;
                std::vector<BYTE> notices;
                if (LoadResourceBytes(IDR_DECODER_NOTICES, notices)) {
                    auto text = Utf8ToWide(std::string(notices.begin(), notices.end()));
                    SetWindowTextW(g_log, text.c_str());
                    SendMessageW(g_log, EM_SETSEL, 0, 0);
                    SetFocus(g_log);
                }
                return 0;
            }
            if (header->idFrom == kIdGameDownload &&
                (header->code == NM_CLICK || header->code == NM_RETURN)) {
                if (reinterpret_cast<INT_PTR>(ShellExecuteW(
                        hwnd, L"open", kGameDownloadUrl, nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
                    MessageBoxW(hwnd, kGameDownloadUrl, L"Could not open ModDB", MB_OK | MB_ICONWARNING);
                }
                return 0;
            }
            break;
        }
        case kMsgTexturePhase:
            if (wparam) {
                SetWindowTextW(g_cancelTextures, L"Cancel textures");
                EnableWindow(g_cancelTextures, TRUE);
            }
            ShowWindow(g_cancelTextures, wparam ? SW_SHOWNA : SW_HIDE);
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
                case kIdCancelTextures:
                    if (HIWORD(wparam) == BN_CLICKED && CancelTextures()) {
                        g_cancelAccepted = true;
                        SetWindowTextW(g_cancelTextures, L"Cancelling...");
                        EnableWindow(g_cancelTextures, FALSE);
                        Sink(L"Stopping texture downloads. The rest of Setup will continue.\n");
                    }
                    return 0;
                case kIdTextures:
                    if (HIWORD(wparam) == BN_CLICKED) {
                        UpdatePortraitAvailability();
                    }
                    return 0;
                case kIdBrowse:
                    Browse();
                    return 0;
                case kIdInstall:
                    Run(1);
                    return 0;
                case kIdUninstall:
                    Run(2);
                    return 0;
                case kIdPlay:
                    if (!g_busy) {
                        LaunchGame();
                    }
                    return 0;
                case kIdClose:
                    if (!g_busy) {
                        DestroyWindow(hwnd);
                    }
                    return 0;
                case kIdFolder:
                    if (HIWORD(wparam) == EN_CHANGE) {
                        SetTimer(hwnd, kCheckTimer, 400, nullptr);
                    }
                    return 0;
            }
            break;
        case WM_TIMER:
            if (wparam == kCheckTimer) {
                KillTimer(hwnd, kCheckTimer);
                UpdateState();
            }
            return 0;
        case kMsgLog: {
            wchar_t* text = reinterpret_cast<wchar_t*>(lparam);
            const int length = GetWindowTextLengthW(g_log);
            SendMessageW(g_log, EM_SETSEL, length, length);
            SendMessageW(g_log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(text));
            free(text);
            return 0;
        }
        case kMsgDone:
            Finished(static_cast<int>(wparam), static_cast<int>(lparam));
            return 0;
        case WM_CTLCOLORSTATIC:
            if (reinterpret_cast<HWND>(lparam) != g_log) {
                SetBkMode(reinterpret_cast<HDC>(wparam), TRANSPARENT);
                return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
            }
            break;
        case WM_CLOSE:
            if (!g_busy) {
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

}  // namespace gui

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    SetProcessDPIAware();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_LINK_CLASS};
    InitCommonControlsEx(&controls);

    // --dir "<folder>", --mw5, --full-company, the HD component choices,
    // --no-download and --manifest-url are passed when restarting as
    // administrator; the last two also serve the regression test.
    std::wstring dir;
    bool mw5 = false;
    bool company = false;
    int solaris = -1;
    int movies = -1;
    int textures = -1;
    int portraits = -1;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--dir") == 0 && i + 1 < argc) {
            dir = argv[++i];
        } else if (_wcsicmp(argv[i], L"--mw5") == 0) {
            mw5 = true;
        } else if (_wcsicmp(argv[i], L"--full-company") == 0) {
            company = true;
        } else if (_wcsicmp(argv[i], L"--solaris-full-strength") == 0) {
            solaris = 1;
        } else if (_wcsicmp(argv[i], L"--no-solaris-full-strength") == 0) {
            solaris = 0;
        } else if (_wcsicmp(argv[i], L"--hd-movies") == 0) {
            movies = 1;
        } else if (_wcsicmp(argv[i], L"--no-hd-movies") == 0) {
            movies = 0;
        } else if (_wcsicmp(argv[i], L"--hd-textures") == 0) {
            textures = 1;
        } else if (_wcsicmp(argv[i], L"--no-hd-textures") == 0) {
            textures = 0;
        } else if (_wcsicmp(argv[i], L"--pilot-portraits") == 0) {
            portraits = 1;
        } else if (_wcsicmp(argv[i], L"--no-pilot-portraits") == 0) {
            portraits = 0;
        } else if (_wcsicmp(argv[i], L"--no-download") == 0) {
            gui::g_no_download = true;
        } else if (_wcsicmp(argv[i], L"--manifest-url") == 0 && i + 1 < argc) {
            gui::g_manifest_url = argv[++i];
        }
    }
    if (argv) {
        LocalFree(argv);
    }
    if (dir.empty()) {
        dir = FindGameDir();
        if (!dir.empty()) {
            mw5 = InstalledMw5(dir) == 1;
            company = InstalledFullCompany(dir) == 1;
        }
    }
    // The packs next to the installer (downloads fill in what is missing).
    {
        const Manifest local = LocalManifest(ExeDir());
        if (local.ok && local.textures.present) {
            gui::g_tex.present = true;
            gui::g_tex.files = local.textures.count;
            gui::g_tex.bytes = local.textures.bytes;
        }
    }
    gui::g_mov = FindMoviesPack(ExeDir());
    // Both HD components are on by default (owner decision 2026-12-11);
    // an install that switched one off keeps it off.
    if (textures < 0) {
        textures = dir.empty() || InstalledHdTextures(dir) != 0 ? 1 : 0;
    }
    if (movies < 0) {
        movies = dir.empty() || InstalledHdMovies(dir) != 0 ? 1 : 0;
    }
    HDC screen = GetDC(nullptr);
    gui::g_dpi = GetDeviceCaps(screen, LOGPIXELSY);
    ReleaseDC(nullptr, screen);
    NONCLIENTMETRICSW metrics{};
    metrics.cbSize = sizeof(metrics);
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);
    gui::g_font = CreateFontIndirectW(&metrics.lfMessageFont);
    LOGFONTW title = metrics.lfMessageFont;
    title.lfHeight = -MulDiv(12, gui::g_dpi, 72);
    title.lfWeight = FW_SEMIBOLD;
    gui::g_title_font = CreateFontIndirectW(&title);
    LOGFONTW mono = metrics.lfMessageFont;
    wcscpy_s(mono.lfFaceName, L"Consolas");
    gui::g_mono = CreateFontIndirectW(&mono);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = gui::WindowProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"MW4ModernizationPatchSetup";
    RegisterClassExW(&wc);

    RECT work = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    RECT rect = {0, 0, gui::S(gui::kFormWidth), gui::S(gui::kFormHeight)};
    const DWORD style = WS_OVERLAPPEDWINDOW;
    AdjustWindowRect(&rect, style, FALSE);
    const int height = (std::min)(rect.bottom - rect.top, work.bottom - work.top);
    // Keep the original controls wide enough even when the scrollbar appears.
    const int width = rect.right - rect.left + GetSystemMetrics(SM_CXVSCROLL);
    gui::g_min_width = width;
    gui::g_wnd = CreateWindowExW(0, wc.lpszClassName, L"MechWarrior 4 Mercenaries Modernization Patch",
                                 style, work.left + (work.right - work.left - width) / 2,
                                 work.top + (work.bottom - work.top - height) / 2, width, height,
                                 nullptr, nullptr, instance, nullptr);
    g_output_sink = gui::Sink;
    g_textureNotify = [](bool active) {
        PostMessageW(gui::g_wnd, gui::kMsgTexturePhase, active, 0);
    };
    gui::CreateControls(dir, mw5, company, movies != 0, textures != 0);
    gui::LayoutForm(gui::g_wnd);
    gui::UpdateState();
    // Explicit choices on an administrator restart override the installed setting.
    SendMessageW(gui::g_textures, BM_SETCHECK, textures ? BST_CHECKED : BST_UNCHECKED, 0);
    const bool show_portraits = portraits >= 0 ? portraits != 0
                                              : !gui::g_installed || PilotPortraitsEnabled(dir);
    SendMessageW(gui::g_portraits, BM_SETCHECK, show_portraits ? BST_CHECKED : BST_UNCHECKED, 0);
    gui::UpdatePortraitAvailability();
    if (solaris >= 0) {
        SendMessageW(gui::g_solaris, BM_SETCHECK, solaris ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    ShowWindow(gui::g_wnd, show);
    UpdateWindow(gui::g_wnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.hwnd != gui::g_log &&
            (msg.wParam == VK_PRIOR || msg.wParam == VK_NEXT)) {
            gui::ScrollForm(gui::g_wnd, msg.wParam == VK_PRIOR ? SB_PAGEUP : SB_PAGEDOWN);
            continue;
        }
        if (!IsDialogMessageW(gui::g_wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        } else if (msg.message == WM_KEYDOWN && msg.wParam == VK_TAB) {
            gui::ShowFocusedControl();
        }
    }
    CoUninitialize();
    return 0;
}
#else

int wmain(int argc, wchar_t** argv) {
    if (argc == 1) {
        SetConsoleOutputCP(CP_UTF8);
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool owns_console = OwnsConsole();
        int result = RunInteractive();
        CoUninitialize();
        if (owns_console) {
            WaitForEnter();
        }
        return result;
    }

    SetConsoleOutputCP(CP_UTF8);
    if (_wcsicmp(argv[1], L"bundle") == 0) {
        if (argc != 4 && argc != 5) {
            PrintUsage();
            return 1;
        }
        const std::wstring pack_version =
            argc == 5 ? argv[4] : std::wstring(kToolVersion);
        return CommandBundle(NormalizePath(argv[2]), NormalizePath(argv[3]), pack_version);
    }
    if (_wcsicmp(argv[1], L"texfiles") == 0) {
        if (argc != 4) {
            PrintUsage();
            return 1;
        }
        return CommandTexFiles(NormalizePath(argv[2]), NormalizePath(argv[3]));
    }
    if (_wcsicmp(argv[1], L"moviespack") == 0) {
        if (argc != 4 && argc != 5) {
            PrintUsage();
            return 1;
        }
        const std::wstring pack_version =
            argc == 5 ? argv[4] : std::wstring(kToolVersion);
        return CommandMoviesPack(NormalizePath(argv[2]), NormalizePath(argv[3]), pack_version);
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    std::wstring command = L"install";
    std::wstring install;
    bool assumeYes = false;
    int mw5 = -1;
    int company = -1;
    int solaris = -1;
    int movies = -1;
    int textures = -1;
    int portraits = -1;
    bool no_download = false;
    std::wstring manifest_url = kManifestUrl;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"--yes" || arg == L"-y") {
            assumeYes = true;
        } else if (arg == L"--mw5") {
            mw5 = 1;
        } else if (arg == L"--no-mw5") {
            mw5 = 0;
        } else if (arg == L"--full-company") {
            company = 1;
        } else if (arg == L"--no-full-company") {
            company = 0;
        } else if (arg == L"--solaris-full-strength") {
            solaris = 1;
        } else if (arg == L"--no-solaris-full-strength") {
            solaris = 0;
        } else if (arg == L"--hd-movies") {
            movies = 1;
        } else if (arg == L"--no-hd-movies") {
            movies = 0;
        } else if (arg == L"--hd-textures") {
            textures = 1;
        } else if (arg == L"--no-hd-textures") {
            textures = 0;
        } else if (arg == L"--pilot-portraits") {
            portraits = 1;
        } else if (arg == L"--no-pilot-portraits") {
            portraits = 0;
        } else if (arg == L"--no-download") {
            no_download = true;
        } else if (arg == L"--manifest-url" && i + 1 < argc) {
            manifest_url = argv[++i];
        } else if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
            PrintUsage();
            CoUninitialize();
            return 0;
        } else if (arg == L"install" || arg == L"uninstall" ||
                   arg == L"verify" || arg == L"info") {
            command = arg;
        } else if (!arg.empty() && arg[0] == L'-') {
            PrintError(L"error: unknown option: %ls\n", arg.c_str());
            PrintUsage();
            CoUninitialize();
            return 1;
        } else {
            install = arg;
        }
    }

    if (install.empty()) {
        install = DefaultInstall();
    }
    install = NormalizePath(install);

    if (command == L"install") {
        int result = CommandInstall(install, assumeYes, mw5, company, solaris, movies, textures, portraits,
                                     no_download, manifest_url);
        CoUninitialize();
        return result;
    }
    if (command == L"uninstall") {
        int result = CommandUninstall(install, assumeYes);
        CoUninitialize();
        return result;
    }
    if (command == L"verify") {
        int result = CommandVerify(install);
        CoUninitialize();
        return result;
    }
    if (command == L"info") {
        int result = CommandInfo(install);
        CoUninitialize();
        return result;
    }

    PrintUsage();
    CoUninitialize();
    return 1;
}
#endif  // MW4PATCH_GUI
