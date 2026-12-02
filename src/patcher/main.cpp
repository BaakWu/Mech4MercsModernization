// mw4patch.exe - MechWarrior 4: Mercenaries 3.1c modern patch (development).
//
// A single self-contained executable that:
//   1. verifies the supported 3.1c build against the core manifest,
//   2. backs up options.ini and any conflicting hook files,
//   3. patches the display configuration,
//   4. extracts the embedded dinput.dll hook, ddraw.dll frontend scaler, and
//      mw4patch.ini,
//   5. creates a windowed shortcut,
//   6. writes an install record, and supports uninstall/rollback.
//
// No game files are redistributed. The embedded payload is our own hook.
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <wincrypt.h>

#include <algorithm>
#include <cstdarg>
#include <cstdlib>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <map>
#include <string>
#include <vector>

#include "resource.h"

namespace {

constexpr const wchar_t* kToolVersion = L"2.2.0";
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
constexpr const wchar_t* kIniName = L"mw4patch.ini";
constexpr const wchar_t* kIniBackup = L"mw4patch.ini.mw4patch-backup";
// Up to 2.2.0 the settings file was mw4hook.ini. MW4Engine (the DX11
// renderer, issue #64) reads its own mw4hook.ini from the game folder, so
// ours was renamed; an update or uninstall retires the old one.
constexpr const wchar_t* kLegacyIniName = L"mw4hook.ini";
constexpr const wchar_t* kLegacyIniBackup = L"mw4hook.ini.mw4patch-backup";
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
// Optional component; the release embeds them (owner decision 2026-11-28).
constexpr const wchar_t* kHdDirName = L"mw4patch-hd";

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

bool WriteFileAll(const std::wstring& path, const void* data, size_t size) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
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
            return false;
        }
        offset += written;
    }
    FlushFileBuffers(file);
    CloseHandle(file);
    return true;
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

// A resource in place (the movies are too large to copy around).
bool ResourceView(int id, const BYTE** data, DWORD* size) {
    HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    HGLOBAL handle = resource ? LoadResource(nullptr, resource) : nullptr;
    *data = handle ? static_cast<const BYTE*>(LockResource(handle)) : nullptr;
    *size = resource ? SizeofResource(nullptr, resource) : 0;
    return *data && *size;
}

// The embedded upscaled movies: IDR_HD_LIST holds "<id> <name> <sha256>"
// lines; a build without movies has no list.
struct HdMovie {
    int id = 0;
    std::string name;
    std::string sha256;
};

std::vector<HdMovie> EmbeddedHdMovies() {
    std::vector<HdMovie> movies;
    std::vector<BYTE> list;
    if (!LoadResourceBytes(IDR_HD_LIST, list)) {
        return movies;
    }
    std::string text(list.begin(), list.end());
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        eol = eol == std::string::npos ? text.size() : eol;
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        char name[MAX_PATH] = {};
        char sha[80] = {};
        int id = 0;
        if (sscanf_s(line.c_str(), "%d %259s %79s", &id, name, static_cast<unsigned>(sizeof(name)),
                     sha, static_cast<unsigned>(sizeof(sha))) == 3) {
            movies.push_back({id, name, sha});
        }
    }
    return movies;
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

bool WriteKeyValueFile(const std::wstring& path,
                       const std::map<std::string, std::string>& values) {
    std::string text;
    for (const auto& pair : values) {
        text += pair.first;
        text += '=';
        text += pair.second;
        text += "\r\n";
    }
    return WriteFileAll(path, text.data(), text.size());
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

    const std::vector<std::pair<std::string, std::string>> wanted = {
        {"videodriverindex", "0"},
        {"screenwidth", "1024"},
        {"screenheight", "768"},
        {"bitdepth", "32"},
        // Options > Video > Windowed (read by the hook; default on).
        {"windowed", "true"}};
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

struct RollbackState {
    bool optionsPatched = false;
    bool dinputWritten = false;
    bool ddrawWritten = false;
    bool iniWritten = false;
    bool shortcutWritten = false;
    bool existingShortcutWritten = false;
    bool recordWritten = false;
    bool optionsBackup = false;
    bool dinputBackup = false;
    bool ddrawBackup = false;
    bool iniBackup = false;
    bool existingShortcutBackup = false;
    bool imagehlpSetAside = false;
    std::vector<std::wstring> moviesWritten;
    bool hdDirCreated = false;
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

void Rollback(const std::wstring& install, const RollbackState& state) {
    Print(L"Rolling back...\n");
    for (const std::wstring& movie : state.moviesWritten) {
        DeleteFileW(movie.c_str());
    }
    if (state.hdDirCreated) {
        RemoveDirectoryW(Join(install, kHdDirName).c_str());  // only when empty
    }
    if (state.imagehlpSetAside) {
        RestoreImagehlp(install);
    }
    if (state.recordWritten) {
        DeleteFileW(Join(install, kRecordName).c_str());
    }
    if (state.shortcutWritten) {
        DeleteFileW(Join(install, kShortcutName).c_str());
    }
    if (state.existingShortcutWritten) {
        const std::wstring target = Join(install, kExistingShortcutName);
        const std::wstring backup = Join(install, kExistingShortcutBackup);
        if (state.existingShortcutBackup && FileExists(backup)) {
            CopyFileTo(backup, target);
        } else {
            DeleteFileW(target.c_str());
        }
    }
    if (state.dinputWritten) {
        const std::wstring target = Join(install, kHookName);
        const std::wstring backup = Join(install, kHookBackup);
        if (state.dinputBackup && FileExists(backup)) {
            CopyFileTo(backup, target);
        } else {
            DeleteFileW(target.c_str());
        }
    }
    if (state.ddrawWritten) {
        const std::wstring target = Join(install, kDdrawName);
        const std::wstring backup = Join(install, kDdrawBackup);
        if (state.ddrawBackup && FileExists(backup)) {
            CopyFileTo(backup, target);
        } else {
            DeleteFileW(target.c_str());
        }
    }
    if (state.iniWritten) {
        const std::wstring target = Join(install, kIniName);
        const std::wstring backup = Join(install, kIniBackup);
        if (state.iniBackup && FileExists(backup)) {
            CopyFileTo(backup, target);
        } else {
            DeleteFileW(target.c_str());
        }
    }
    if (state.optionsPatched) {
        const std::wstring target = Join(install, kOptionsName);
        const std::wstring backup = Join(install, kOptionsBackup);
        if (state.optionsBackup && FileExists(backup)) {
            CopyFileTo(backup, target);
        }
    }
    Print(L"Rollback complete. Backups were not deleted.\n");
}

bool PromptYesNo(const wchar_t* question) {
    Print(L"%ls [y/N] ", question);
    wchar_t buffer[32] = {};
    if (!fgetws(buffer, 32, stdin)) {
        return false;
    }
    return buffer[0] == L'y' || buffer[0] == L'Y';
}

// An earlier version's mw4hook.ini is ours when its install record lists
// it and it is not MW4Engine's (that one has a [d3d11] section).
bool LegacyIniIsOurs(const std::wstring& install) {
    std::map<std::string, std::string> record;
    if (!ReadKeyValueFile(Join(install, kRecordName), record) ||
        !record.count("file.mw4hook.ini")) {
        return false;
    }
    const std::wstring path = Join(install, kLegacyIniName);
    if (!FileExists(path)) {
        return false;
    }
    wchar_t keys[64] = {};
    return GetPrivateProfileStringW(L"d3d11", nullptr, L"", keys, 64, path.c_str()) == 0;
}

// The installed settings to carry over: mw4patch.ini, or an earlier
// version's mw4hook.ini; empty when there are none.
std::wstring InstalledIniPath(const std::wstring& install) {
    const std::wstring path = Join(install, kIniName);
    if (FileExists(path)) {
        return path;
    }
    return LegacyIniIsOurs(install) ? Join(install, kLegacyIniName) : std::wstring();
}

// Removes an earlier version's mw4hook.ini and puts back the file that
// install backed up under that name (MW4Engine's settings, for example).
void RetireLegacyIni(const std::wstring& install) {
    const std::wstring path = Join(install, kLegacyIniName);
    const std::wstring backup = Join(install, kLegacyIniBackup);
    if (!DeleteFileW(path.c_str())) {
        return;
    }
    Print(L"Removed the earlier settings file %ls (now %ls)\n", kLegacyIniName, kIniName);
    if (FileExists(backup) &&
        MoveFileExW(backup.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) {
        Print(L"Restored previous %ls\n", kLegacyIniName);
    }
}

// A value in the installed settings: its number, or -1 when there is no
// such file or key.
int InstalledIniInt(const std::wstring& install, const wchar_t* section, const wchar_t* key) {
    const std::wstring path = InstalledIniPath(install);
    if (path.empty()) {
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
        const std::wstring path = Join(dir, Utf8ToWide(pair.first.substr(6)));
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

// ---------------------------------------------------------------------------
// Reforged (issue #64): MW4Engine (DIMOSUS.X's DirectX 11 renderer), the
// upscaled movies in its MPEG-1 form and the HD Map Pack (owner decision
// 2026-12-01: redistributable). About 1.1 GB, too large for resources in a
// 32-bit image, so the release appends it to the installer: the files'
// bytes, then a directory of UTF-8 lines "<offset>\t<size>\t<sha256>\t<path>"
// (offsets from the start of the installer file, paths relative to the game
// folder), then a 24-byte footer: "MW4RFGD1", the directory's offset and
// size (little-endian uint64). Every file is new to the game folder (checked
// against the full manifest when the pack is built); stock files are never
// written.
// ---------------------------------------------------------------------------
struct PackFile {
    unsigned long long offset = 0;
    unsigned long long size = 0;
    std::string sha256;
    std::wstring path;
};

// Top-level folders the pack creates (none is part of the stock game) and
// MW4Engine's own runtime folders. Removed whole on uninstall when the
// install created them.
const wchar_t* const kReforgedRoots[] = {
    L"Content\\Clouds",       L"Content\\Clutter",   L"Content\\Effects",
    L"Content\\Fonts",        L"Content\\Lighting",  L"Content\\Models",
    L"Content\\TexturesHD",   L"Content\\Water",     L"Content\\TexturesCache",
    L"Content\\ModelsCache",  L"mw4hook_licenses",   L"mw4patch-reforged",
    L"_modtools"};
// Files MW4Engine writes in the game folder while it runs (in _modtools
// when that folder exists).
const wchar_t* const kReforgedRuntimeFiles[] = {
    L"mw4hook.log",       L"mw4hook_stats.txt",   L"mw4hook_gpu.txt",    L"mw4hook_mlr.txt",
    L"mw4hook_world.txt", L"mw4hook_samples.bin", L"mw4hook_crumbs.bin", L".ffmpeg.log",
    L"water_tiles.txt",   L"water_wet.raw",       L"heightmap.raw",      L"heightmap.txt",
    L"heightmap.bmp"};
// Root files of the pack that a player may already have (their own
// MW4Engine): backed up before the first install, restored on uninstall.
const wchar_t* const kReforgedBackedUp[] = {L"version.dll", L"mw4hook.dll", L"mw4hook.ini"};

const std::vector<PackFile>& ReforgedPack() {
    static bool read = false;
    static std::vector<PackFile> files;
    if (read) {
        return files;
    }
    read = true;
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    HANDLE f = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return files;
    }
    LARGE_INTEGER size{};
    struct Footer {
        char magic[8];
        unsigned long long dir_offset;
        unsigned long long dir_size;
    } footer{};
    DWORD got = 0;
    LARGE_INTEGER at{};
    at.QuadPart = 0;
    if (GetFileSizeEx(f, &size) && size.QuadPart > static_cast<LONGLONG>(sizeof(footer))) {
        at.QuadPart = size.QuadPart - sizeof(footer);
        if (SetFilePointerEx(f, at, nullptr, FILE_BEGIN) &&
            ReadFile(f, &footer, sizeof(footer), &got, nullptr) && got == sizeof(footer) &&
            memcmp(footer.magic, "MW4RFGD1", 8) == 0 && footer.dir_size < (16u << 20) &&
            footer.dir_offset + footer.dir_size <= static_cast<unsigned long long>(at.QuadPart)) {
            std::string dir(static_cast<size_t>(footer.dir_size), '\0');
            at.QuadPart = static_cast<LONGLONG>(footer.dir_offset);
            if (SetFilePointerEx(f, at, nullptr, FILE_BEGIN) &&
                ReadFile(f, &dir[0], static_cast<DWORD>(dir.size()), &got, nullptr) &&
                got == dir.size()) {
                size_t pos = 0;
                while (pos < dir.size()) {
                    size_t eol = dir.find('\n', pos);
                    if (eol == std::string::npos) {
                        eol = dir.size();
                    }
                    const std::string line = dir.substr(pos, eol - pos);
                    pos = eol + 1;
                    size_t t1 = line.find('\t');
                    size_t t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
                    size_t t3 = t2 == std::string::npos ? t2 : line.find('\t', t2 + 1);
                    if (t3 == std::string::npos) {
                        continue;
                    }
                    PackFile pf;
                    pf.offset = _strtoui64(line.substr(0, t1).c_str(), nullptr, 10);
                    pf.size = _strtoui64(line.substr(t1 + 1, t2 - t1 - 1).c_str(), nullptr, 10);
                    pf.sha256 = line.substr(t2 + 1, t3 - t2 - 1);
                    pf.path = Utf8ToWide(line.substr(t3 + 1));
                    // No absolute paths or ".." in a pack.
                    if (pf.path.empty() || pf.path.find(L"..") != std::wstring::npos ||
                        pf.path.find(L':') != std::wstring::npos || pf.path[0] == L'\\' ||
                        pf.offset + pf.size > footer.dir_offset) {
                        files.clear();
                        break;
                    }
                    files.push_back(pf);
                }
            }
        }
    }
    CloseHandle(f);
    return files;
}

unsigned long long ReforgedPackBytes() {
    unsigned long long total = 0;
    for (const PackFile& pf : ReforgedPack()) {
        total += pf.size;
    }
    return total;
}

// 1 / 0 from the install record, -1 when the patch is not installed or the
// record predates the option.
int InstalledReforged(const std::wstring& install) {
    std::map<std::string, std::string> record;
    if (!ReadKeyValueFile(Join(install, kRecordName), record)) {
        return -1;
    }
    auto it = record.find("reforged");
    return it == record.end() ? -1 : (it->second == "1" ? 1 : 0);
}

// Creates the folders of |relative| (a file path) under |install|; the
// top-level ones it creates are noted in |created|.
bool EnsureFolders(const std::wstring& install, const std::wstring& relative,
                   std::map<std::string, std::string>& created) {
    size_t pos = 0;
    while ((pos = relative.find(L'\\', pos)) != std::wstring::npos) {
        const std::wstring folder = relative.substr(0, pos);
        const std::wstring full = Join(install, folder);
        if (!DirectoryExists(full)) {
            if (!CreateDirectoryW(full.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
                return false;
            }
            for (const wchar_t* root : kReforgedRoots) {
                if (_wcsicmp(folder.c_str(), root) == 0) {
                    created["reforged.root." + WideToUtf8(root)] = "1";
                }
            }
        }
        ++pos;
    }
    return true;
}

// Copies one pack file out of the installer (temp file, checked, then moved).
bool ExtractPackFile(HANDLE self, const PackFile& pf, const std::wstring& target) {
    const std::wstring temp = target + L".mw4patch-new";
    HANDLE out = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER at{};
    at.QuadPart = static_cast<LONGLONG>(pf.offset);
    bool ok = SetFilePointerEx(self, at, nullptr, FILE_BEGIN) != FALSE;
    std::vector<BYTE> buffer(4 << 20);
    unsigned long long left = pf.size;
    while (ok && left) {
        const DWORD chunk = static_cast<DWORD>(left < buffer.size() ? left : buffer.size());
        DWORD got = 0;
        DWORD put = 0;
        ok = ReadFile(self, buffer.data(), chunk, &got, nullptr) && got == chunk &&
             WriteFile(out, buffer.data(), chunk, &put, nullptr) && put == chunk;
        left -= chunk;
    }
    CloseHandle(out);
    std::string hash;
    ok = ok && Sha256File(temp, hash) && hash == pf.sha256 &&
         MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!ok) {
        DeleteFileW(temp.c_str());
    }
    return ok;
}

// Installs or refreshes the pack. |record| gets the "reforged*" keys; the
// old record's backups and created folders are carried over. A player's own
// mw4hook.ini (MW4Engine's settings, also written by the Windowed setting)
// is kept when one is there.
bool InstallReforgedPack(const std::wstring& install, const std::map<std::string, std::string>& oldRecord,
                         std::map<std::string, std::string>& record) {
    const std::vector<PackFile>& pack = ReforgedPack();
    for (const auto& pair : oldRecord) {
        if (pair.first.rfind("reforged.root.", 0) == 0 || pair.first.rfind("reforged.backup.", 0) == 0) {
            record.insert(pair);
        }
    }
    const bool had = oldRecord.count("reforged") && oldRecord.at("reforged") == "1";
    // MW4Engine's runtime folders, created when it runs: ours to remove when
    // they are not there before the first install.
    if (!had) {
        for (const wchar_t* root : {L"Content\\TexturesCache", L"Content\\ModelsCache", L"_modtools"}) {
            if (!DirectoryExists(Join(install, root))) {
                record["reforged.root." + WideToUtf8(root)] = "1";
            }
        }
    }
    for (const wchar_t* name : kReforgedBackedUp) {
        const std::wstring path = Join(install, name);
        const std::wstring backup = path + L".mw4patch-backup";
        const std::string key = "reforged.backup." + WideToUtf8(name);
        if (!had && FileExists(path) && !FileExists(backup)) {
            if (!CopyFileTo(path, backup)) {
                PrintError(L"error: could not back up %ls\n", name);
                return false;
            }
            record[key] = WideToUtf8(name) + ".mw4patch-backup";
            Print(L"Backed up your %ls (restored on uninstall)\n", name);
        }
    }
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    HANDLE self = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (self == INVALID_HANDLE_VALUE) {
        PrintError(L"error: could not read the Reforged files from the installer\n");
        return false;
    }
    int written = 0;
    int kept = 0;
    bool ok = true;
    for (const PackFile& pf : pack) {
        const std::wstring target = Join(install, pf.path);
        record["reforged.file." + WideToUtf8(pf.path)] = pf.sha256;
        if (FileExists(target)) {
            std::string actual;
            if (Sha256File(target, actual) && actual == pf.sha256) {
                ++kept;
                continue;
            }
            if (_wcsicmp(pf.path.c_str(), L"mw4hook.ini") == 0 && had) {
                ++kept;  // the player's MW4Engine settings
                continue;
            }
        }
        if (!EnsureFolders(install, pf.path, record) || !ExtractPackFile(self, pf, target)) {
            PrintError(L"error: could not install %ls\n", pf.path.c_str());
            ok = false;
            break;
        }
        if (++written % 100 == 0) {
            Print(L"  Reforged: %d files...\n", written);
        }
    }
    CloseHandle(self);
    record["reforged"] = ok ? "1" : "0";
    if (ok) {
        Print(L"Reforged graphics: %d files installed, %d already up to date\n", written, kept);
    }
    return ok;
}

// Deletes a folder tree (the pack's own folders only).
void DeleteTree(const std::wstring& dir) {
    WIN32_FIND_DATAW found{};
    HANDLE find = FindFirstFileW(Join(dir, L"*").c_str(), &found);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = found.cFileName;
            if (name == L"." || name == L"..") {
                continue;
            }
            const std::wstring path = Join(dir, name);
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                DeleteTree(path);
            } else {
                SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(path.c_str());
            }
        } while (FindNextFileW(find, &found));
        FindClose(find);
    }
    RemoveDirectoryW(dir.c_str());
}

// Removes what the record says the pack installed: its files (the player's
// changed copies too), the folders it created whole (with MW4Engine's caches),
// MW4Engine's runtime files; restores backed-up files.
void RemoveReforgedPack(const std::wstring& install, const std::map<std::string, std::string>& record) {
    int removed = 0;
    for (const auto& pair : record) {
        if (pair.first.rfind("reforged.file.", 0) == 0) {
            const std::wstring path = Join(install, Utf8ToWide(pair.first.substr(14)));
            if (FileExists(path) && DeleteFileW(path.c_str())) {
                ++removed;
            }
        }
    }
    for (const auto& pair : record) {
        if (pair.first.rfind("reforged.root.", 0) == 0) {
            DeleteTree(Join(install, Utf8ToWide(pair.first.substr(14))));
        }
    }
    for (const wchar_t* name : kReforgedRuntimeFiles) {
        DeleteFileW(Join(install, name).c_str());
    }
    for (const auto& pair : record) {
        if (pair.first.rfind("reforged.backup.", 0) == 0) {
            const std::wstring path = Join(install, Utf8ToWide(pair.first.substr(16)));
            const std::wstring backup = Join(install, Utf8ToWide(pair.second));
            if (FileExists(backup) &&
                MoveFileExW(backup.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                Print(L"Restored your %ls\n", path.c_str() + install.size() + 1);
            }
        }
    }
    if (removed) {
        Print(L"Removed Reforged graphics (%d files)\n", removed);
    }
}

// Sets "key=value" inside "[section]" of an ini held as text (CRLF lines).
// Adds the key, or the section, when missing.
void SetIniValue(std::string& text, const std::string& section, const std::string& key,
                 const std::string& value) {
    const std::string header = "[" + section + "]";
    size_t at = text.find(header);
    if (at == std::string::npos) {
        if (!text.empty() && text.back() != '\n') {
            text += "\r\n";
        }
        text += "\r\n" + header + "\r\n" + key + "=" + value + "\r\n";
        return;
    }
    size_t line = text.find('\n', at);
    line = line == std::string::npos ? text.size() : line + 1;
    size_t end = text.find("\n[", line);
    end = end == std::string::npos ? text.size() : end + 1;
    for (size_t pos = line; pos < end;) {
        size_t eol = text.find('\n', pos);
        eol = eol == std::string::npos ? text.size() : eol;
        if (text.compare(pos, key.size() + 1, key + "=") == 0) {
            size_t value_end = eol;
            if (value_end > pos && text[value_end - 1] == '\r') {
                --value_end;
            }
            text.replace(pos + key.size() + 1, value_end - pos - key.size() - 1, value);
            return;
        }
        pos = eol + 1;
    }
    text.insert(end, key + "=" + value + "\r\n");
}

// mw5: 1 / 0 = MW5-style controls on / off; -1 = keep the installed value
// (off on a first install). company: the same for the full company of 7
// lancemates in campaign missions. The Throttle Decay choice made in the game
// (Options > Game, saved in mw4patch.ini) is kept across re-installs.
// movies: the upscaled movies (issue #52); -1 = keep the installed choice
// (on for a first install). Ignored by a build without movies.
// reforged: Reforged graphics (issue #64); -1 = keep the installed choice
// (off for a first install). A build without the pack keeps what is there.
int CommandInstall(const std::wstring& install, bool assumeYes, int mw5 = -1, int company = -1,
                   int movies = -1, int reforged = -1) {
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
    // Reforged graphics (issue #64).
    const bool hasPack = !ReforgedPack().empty();
    const int installedReforged = InstalledReforged(install);
    const bool useReforged =
        hasPack ? (reforged >= 0 ? reforged != 0 : installedReforged == 1) : installedReforged == 1;
    {
        // The renderer: Reforged when newly installed, the player's choice
        // (the main menu's REFORGED tick box) on an update, else Classic.
        std::string renderer = "classic";
        const std::wstring settings = InstalledIniPath(install);
        if (useReforged && installedReforged == 1 && !settings.empty()) {
            wchar_t value[32] = {};
            GetPrivateProfileStringW(L"graphics", L"renderer", L"classic", value, 32, settings.c_str());
            renderer = _wcsicmp(value, L"reforged") == 0 ? "reforged" : "classic";
        } else if (useReforged) {
            renderer = "reforged";
        }
        std::string text(ini.begin(), ini.end());
        SetIniValue(text, "graphics", "renderer", renderer);
        ini.assign(text.begin(), text.end());
    }
    {
        const int installed_mw5 = InstalledMw5(install);
        const bool use_mw5 = mw5 >= 0 ? mw5 != 0 : installed_mw5 == 1;
        const bool use_company =
            company >= 0 ? company != 0 : InstalledFullCompany(install) == 1;
        const std::wstring existing = InstalledIniPath(install);
        const int decay = !existing.empty()
                              ? static_cast<int>(GetPrivateProfileIntW(L"controls", L"decay", 0,
                                                                       existing.c_str()))
                              : 0;
        std::string text(ini.begin(), ini.end());
        SetIniValue(text, "controls", "mw5", use_mw5 ? "1" : "0");
        SetIniValue(text, "controls", "decay", decay ? "1" : "0");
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
        // Player tuning kept from an existing install.
        if (!existing.empty()) {
            for (const wchar_t* key : {L"sensitivity", L"marker", L"gyro", L"gyro_carry", L"auto_center"}) {
                wchar_t value[64] = {};
                GetPrivateProfileStringW(L"aim", key, L"", value, 64, existing.c_str());
                if (value[0]) {
                    char narrow_key[32] = {};
                    char narrow_value[64] = {};
                    WideCharToMultiByte(CP_ACP, 0, key, -1, narrow_key, 32, nullptr, nullptr);
                    WideCharToMultiByte(CP_ACP, 0, value, -1, narrow_value, 64, nullptr, nullptr);
                    SetIniValue(text, "aim", narrow_key, narrow_value);
                }
            }
        }
        ini.assign(text.begin(), text.end());
        Print(L"MechWarrior 5-style controls: %ls\n", use_mw5 ? L"on" : L"off");
        Print(L"Mouse aim point and Gyro Aim: %ls\n", use_track ? L"on" : L"off");
        Print(L"Full company in campaign missions: %ls\n", use_company ? L"on" : L"off");
    }
    std::string dinputHash;
    std::string ddrawHash;
    std::string iniHash;
    if (!Sha256Bytes(dinput.data(), dinput.size(), dinputHash) ||
        !Sha256Bytes(ddraw.data(), ddraw.size(), ddrawHash) ||
        !Sha256Bytes(ini.data(), ini.size(), iniHash)) {
        PrintError(L"error: could not hash the embedded payload\n");
        return 1;
    }

    const std::wstring optionsPath = Join(install, kOptionsName);
    const std::wstring dinputPath = Join(install, kHookName);
    const std::wstring ddrawPath = Join(install, kDdrawName);
    const std::wstring iniPath = Join(install, kIniName);
    const std::wstring optionsBackup = Join(install, kOptionsBackup);
    const std::wstring dinputBackup = Join(install, kHookBackup);
    const std::wstring ddrawBackup = Join(install, kDdrawBackup);
    const std::wstring iniBackup = Join(install, kIniBackup);
    const std::wstring recordPath = Join(install, kRecordName);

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
    // version, or mw4patch.ini changed by the game), not files to restore.
    if (FileExists(recordPath)) {
        backupDinput = false;
        backupDdraw = false;
        backupIni = false;
    }

    // An update keeps the player's display settings (resolution, Windowed);
    // only a first install sets the known-good 1024x768 / 32-bit keys.
    const bool updating = FileExists(recordPath);
    const bool retireLegacyIni = LegacyIniIsOurs(install);
    std::map<std::string, std::string> oldRecord;
    if (updating) {
        ReadKeyValueFile(recordPath, oldRecord);
    }

    const std::vector<HdMovie> hdMovies = EmbeddedHdMovies();
    const int installedMovies = InstalledHdMovies(install);
    const bool useMovies = !hdMovies.empty() &&
                           (movies >= 0 ? movies != 0 : installedMovies != 0);
    unsigned long long moviesBytes = 0;
    for (const HdMovie& m : hdMovies) {
        HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(m.id), RT_RCDATA);
        moviesBytes += resource ? SizeofResource(nullptr, resource) : 0;
    }
    if (hdMovies.empty()) {
        Print(L"Upscaled movies: not included in this build\n");
    } else {
        Print(L"Upscaled movies: %ls\n", useMovies ? L"on" : L"off");
    }
    Print(L"\nPlan:\n");
    if (updating) {
        Print(L"  - keep the display settings in options.ini; repair invalid ones (update)\n");
    } else {
        Print(L"  - %ls display keys -> 1024x768, 32-bit\n",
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
        Print(L"  - install %zu upscaled movies in %ls\\ (%llu MB)\n", hdMovies.size(), kHdDirName,
              moviesBytes >> 20);
    } else if (oldRecord.count("hd_movies") && oldRecord["hd_movies"] == "1") {
        Print(L"  - remove the upscaled movies from %ls\\\n", kHdDirName);
    }
    if (hasPack && useReforged) {
        Print(L"  - install Reforged graphics: MW4Engine, its movies and the HD maps (%zu files, %llu MB)\n",
              ReforgedPack().size(), ReforgedPackBytes() >> 20);
    } else if (hasPack && installedReforged == 1) {
        Print(L"  - remove Reforged graphics\n");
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

    RollbackState state;
    state.optionsBackup = backupOptions;
    state.dinputBackup = backupDinput;
    state.ddrawBackup = backupDdraw;
    state.iniBackup = backupIni;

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
        PrintError(L"error: could not back up %ls\n", kIniName);
        return 1;
    }

    std::wstring error;
    if (!updating) {
        if (!PatchOptionsIni(install, error)) {
            PrintError(L"error: %ls\n", error.c_str());
            Rollback(install, state);
            return 1;
        }
        state.optionsPatched = true;
    }

    const std::wstring dinputTemp = dinputPath + L".mw4patch-new";
    if (!WriteFileAll(dinputTemp, dinput.data(), dinput.size()) ||
        !MoveFileExW(dinputTemp.c_str(), dinputPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(dinputTemp.c_str());
        PrintError(L"error: could not install dinput.dll\n");
        Rollback(install, state);
        return 1;
    }
    state.dinputWritten = true;

    const std::wstring ddrawTemp = ddrawPath + L".mw4patch-new";
    if (!WriteFileAll(ddrawTemp, ddraw.data(), ddraw.size()) ||
        !MoveFileExW(ddrawTemp.c_str(), ddrawPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(ddrawTemp.c_str());
        PrintError(L"error: could not install ddraw.dll\n");
        Rollback(install, state);
        return 1;
    }
    state.ddrawWritten = true;

    const std::wstring iniTemp = iniPath + L".mw4patch-new";
    if (!WriteFileAll(iniTemp, ini.data(), ini.size()) ||
        !MoveFileExW(iniTemp.c_str(), iniPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(iniTemp.c_str());
        PrintError(L"error: could not install %ls\n", kIniName);
        Rollback(install, state);
        return 1;
    }
    state.iniWritten = true;

    // Upscaled movies (issue #52). A file of the same name that the patch did
    // not install is the player's own and is kept.
    std::map<std::string, std::string> movieRecord;
    bool hdDirCreated = oldRecord.count("hd_dir_created") && oldRecord["hd_dir_created"] == "1";
    if (useMovies) {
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
            const BYTE* data = nullptr;
            DWORD size = 0;
            const std::wstring temp = path + L".mw4patch-new";
            if (!ResourceView(m.id, &data, &size) || !WriteFileAll(temp, data, size) ||
                !MoveFileExW(temp.c_str(), path.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                DeleteFileW(temp.c_str());
                PrintError(L"error: could not install %ls\\%hs\n", kHdDirName, m.name.c_str());
                Rollback(install, state);
                return 1;
            }
            state.moviesWritten.push_back(path);
            movieRecord["movie." + m.name] = m.sha256;
            ++written;
        }
        // Movies an earlier version installed that this one does not ship.
        std::map<std::string, std::string> stale;
        for (const auto& pair : oldRecord) {
            if (pair.first.rfind("movie.", 0) == 0 && !movieRecord.count(pair.first)) {
                stale.insert(pair);
            }
        }
        RemoveRecordedMovies(install, stale);
        Print(L"Upscaled movies: %d installed, %d already up to date\n", written, kept);
    } else if (updating && !hdMovies.empty()) {
        RemoveRecordedMovies(install, oldRecord);
        hdDirCreated = hdDirCreated && DirectoryExists(Join(install, kHdDirName));
    } else if (updating) {
        // A build without movies leaves an earlier install's movies as they are.
        for (const auto& pair : oldRecord) {
            if (pair.first.rfind("movie.", 0) == 0) {
                movieRecord.insert(pair);
            }
        }
    }

    // Reforged graphics (issue #64).
    std::map<std::string, std::string> reforgedRecord;
    if (hasPack && useReforged) {
        if (!InstallReforgedPack(install, oldRecord, reforgedRecord)) {
            RemoveReforgedPack(install, reforgedRecord);
            Rollback(install, state);
            return 1;
        }
    } else if (hasPack && installedReforged == 1) {
        RemoveReforgedPack(install, oldRecord);
        reforgedRecord["reforged"] = "0";
    } else if (hasPack) {
        reforgedRecord["reforged"] = "0";
    } else {
        for (const auto& pair : oldRecord) {
            if (pair.first.rfind("reforged", 0) == 0) {
                reforgedRecord.insert(pair);  // a build without the pack keeps it
            }
        }
    }

    if (!CreateWindowedShortcut(install, kShortcutName, error)) {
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
    record["file.mw4patch.ini"] = iniHash;
    if (!hdMovies.empty()) {
        record["hd_movies"] = useMovies ? "1" : "0";
    } else if (oldRecord.count("hd_movies")) {
        record["hd_movies"] = oldRecord["hd_movies"];
    }
    if (hdDirCreated) {
        record["hd_dir_created"] = "1";
    }
    record.insert(movieRecord.begin(), movieRecord.end());
    record.insert(reforgedRecord.begin(), reforgedRecord.end());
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
        record["backup.mw4patch.ini"] = WideToUtf8(kIniBackup);
    }
    if (state.existingShortcutBackup) {
        record["backup.existing_shortcut"] =
            WideToUtf8(kExistingShortcutBackup);
    }
    if (!WriteKeyValueFile(recordPath, record)) {
        PrintError(L"error: could not write the install record\n");
        Rollback(install, state);
        return 1;
    }
    state.recordWritten = true;
    if (retireLegacyIni) {
        RetireLegacyIni(install);
    }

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

    Print(L"\nInstalled:\n");
    Print(L"  dinput.dll   %hs\n", dinputHash.c_str());
    Print(L"  ddraw.dll    %hs\n", ddrawHash.c_str());
    Print(L"  mw4patch.ini %hs\n", iniHash.c_str());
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
    it = record.find("file.mw4patch.ini");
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
    Print(L"  - restore backups\n\n");
    if (!assumeYes && !PromptYesNo(L"Remove the patch?")) {
        Print(L"Aborted.\n");
        return 3;
    }

    removeIfMatches(dinputPath, recordDinputHash);
    removeIfMatches(ddrawPath, recordDdrawHash);
    // mw4patch.ini is the patch's own settings file; the game writes to it
    // (Throttle Decay), so its hash changes. Always remove it (a
    // previous one, if any, is restored from its backup below).
    (void)recordIniHash;
    if (FileExists(iniPath)) {
        DeleteFileW(iniPath.c_str());
    }
    // An install made by 2.2.0 or earlier: its settings were mw4hook.ini.
    if (LegacyIniIsOurs(install)) {
        RetireLegacyIni(install);
    }
    // The hook's per-pilot records (new pilots' pending setup, camouflage).
    DeleteFileW(Join(install, L"mw4hook-pilots.ini").c_str());
    // Input devices the game closed on (issue #34).
    DeleteFileW(Join(install, L"mw4hook-input.ini").c_str());
    // Reforged graphics (#64): MW4Engine, its movies and the HD maps.
    if (haveRecord && record.count("reforged") && record["reforged"] == "1") {
        RemoveReforgedPack(install, record);
    }
    // Upscaled movies the patch installed (#52); the player's own are kept.
    if (haveRecord) {
        RemoveRecordedMovies(install, record);
    }
    // The game's imagehlp.dll, set aside on install (#35).
    if (RestoreImagehlp(install)) {
        Print(L"Restored %ls\n", kImagehlpName);
    }
    // Hook log files.
    WIN32_FIND_DATAW found{};
    HANDLE find = FindFirstFileW(Join(install, L"mw4hook-*.log").c_str(), &found);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            DeleteFileW(Join(install, found.cFileName).c_str());
        } while (FindNextFileW(find, &found));
        FindClose(find);
    }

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
            Print(L"Restored previous %ls\n", kIniName);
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
          L"                         [--hd-movies | --no-hd-movies]\n"
          L"                         [--reforged | --no-reforged]\n");
    Print(L"  mw4patch.exe uninstall [install-dir] [--yes]\n");
    Print(L"  mw4patch.exe verify    [install-dir]\n");
    Print(L"  mw4patch.exe info      [install-dir]\n");
    Print(L"\nIf install-dir is omitted, the current directory is used.\n");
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
    kIdReforged,  // Reforged graphics (issue #64)
};
constexpr UINT kMsgLog = WM_APP + 1;   // lParam: heap string (free())
constexpr UINT kMsgDone = WM_APP + 2;  // wParam: result, lParam: 1 install, 2 uninstall
constexpr UINT_PTR kCheckTimer = 1;

HWND g_wnd = nullptr;
HWND g_folder = nullptr;
HWND g_status = nullptr;
HWND g_mw5 = nullptr;
HWND g_company = nullptr;
HWND g_movies = nullptr;
HWND g_reforged = nullptr;
HWND g_play = nullptr;
bool g_has_movies = false;  // this build embeds the upscaled movies
bool g_has_reforged = false;  // this build carries the Reforged pack
// The folder the optional checkboxes were last set for: a different folder
// gets its installed choices, or the defaults (unticked) when the patch is
// not installed there, never the previous folder's.
std::wstring g_choices_dir;
HWND g_log = nullptr;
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
        SendMessageW(g_movies, BM_SETCHECK,
                     g_has_movies && InstalledHdMovies(dir) != 0 ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(g_reforged, BM_SETCHECK,
                     g_has_reforged && InstalledReforged(dir) == 1 ? BST_CHECKED : BST_UNCHECKED, 0);
    } else if (new_folder) {
        SendMessageW(g_mw5, BM_SETCHECK, BST_UNCHECKED, 0);
        SendMessageW(g_company, BM_SETCHECK, BST_UNCHECKED, 0);
        SendMessageW(g_movies, BM_SETCHECK, g_has_movies ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(g_reforged, BM_SETCHECK, BST_UNCHECKED, 0);
    }
    g_choices_dir = dir;
    SetWindowTextW(g_install, g_installed ? L"Update" : L"Install");
    EnableWindow(g_install, g_supported && !g_busy);
    EnableWindow(g_uninstall, g_installed && !g_busy);
    EnableWindow(g_browse, !g_busy);
    EnableWindow(g_folder, !g_busy);
    EnableWindow(g_mw5, !g_busy);
    EnableWindow(g_company, !g_busy);
    EnableWindow(g_movies, g_has_movies && !g_busy);
    EnableWindow(g_reforged, g_has_reforged && !g_busy);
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
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.lpVerb = L"open";
    if (FileExists(shortcut)) {
        info.lpFile = shortcut.c_str();
    } else {
        info.lpFile = exe.c_str();
        info.lpParameters = L"-window";
    }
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
    params += SendMessageW(g_movies, BM_GETCHECK, 0, 0) == BST_CHECKED ? L" --hd-movies"
                                                                       : L" --no-hd-movies";
    params += SendMessageW(g_reforged, BM_GETCHECK, 0, 0) == BST_CHECKED ? L" --reforged"
                                                                         : L" --no-reforged";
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
    const bool movies = SendMessageW(g_movies, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool reforged = SendMessageW(g_reforged, BM_GETCHECK, 0, 0) == BST_CHECKED;
    g_busy = true;
    UpdateState();
    SetWindowTextW(g_log, L"");
    std::thread([dir, mw5, company, movies, reforged, action]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const int result = action == 1 ? CommandInstall(dir, true, mw5 ? 1 : 0, company ? 1 : 0,
                                                        movies ? 1 : 0, reforged ? 1 : 0)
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
        const wchar_t* why = result == 3 ? L"Close MechWarrior 4 and try again."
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
        L"\x2022 Throttle Decay: Options > Game (off until you turn it on)";
    if (SendMessageW(g_mw5, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        text += L"\n\x2022 MechWarrior 5-style controls: new pilots get them automatically; "
                L"for an existing pilot press DEFAULT in Options > Controls, then OK";
    }
    if (SendMessageW(g_company, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        text += L"\n\x2022 Full company: campaign missions with lancemates take up to 7; "
                L"the Secondary Lance needs a lance commander";
    }
    if (g_has_reforged && SendMessageW(g_reforged, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        text += L"\n\x2022 Reforged graphics: MW4Engine's DirectX 11 renderer and the HD maps. "
                L"The REFORGED box on the main menu switches back to Classic (the game restarts)";
    }
    if (g_has_movies && SendMessageW(g_movies, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        text += L"\n\x2022 Upscaled movies: the intros, campaign movies and menu loops play "
                L"in high resolution";
    }
    text += L"\n\nPress Play to start the game.";
    MessageBoxW(g_wnd, text.c_str(), L"Installed", MB_OK | MB_ICONINFORMATION);
}

HWND Child(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h,
           int id, HFONT font = nullptr) {
    HWND hwnd = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w),
                                S(h), g_wnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                GetModuleHandleW(nullptr), nullptr);
    SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : g_font), TRUE);
    return hwnd;
}

void CreateControls(const std::wstring& initial_dir, bool initial_mw5, bool initial_company,
                    bool initial_movies, bool initial_reforged) {
    // The initial choices belong to the initial folder (passed on an
    // administrator restart, or read from its install).
    g_choices_dir = initial_dir;
    std::wstring title =
        std::wstring(L"MechWarrior 4 Mercenaries Modernization Patch (") + kToolVersion + L")";
    Child(L"STATIC", title.c_str(), 0, 16, 14, 580, 26, 0, g_title_font);
    Child(L"STATIC",
          L"For MechWarrior 4: Mercenaries 3.1c (MekTek). Only the game's old imagehlp.dll "
          L"is set aside; uninstall puts everything back.",
          0, 16, 44, 580, 20, 0);

    Child(L"STATIC", L"Game folder (contains MW4Mercs.exe):", 0, 16, 76, 400, 18, 0);
    g_folder = Child(L"EDIT", initial_dir.c_str(), WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 16,
                     96, 480, 24, kIdFolder);
    g_browse = Child(L"BUTTON", L"Browse...", WS_TABSTOP | BS_PUSHBUTTON, 504, 95, 92, 26,
                     kIdBrowse);
    g_status = Child(L"STATIC", L"", 0, 16, 126, 580, 20, kIdStatus);

    Child(L"BUTTON", L"Components", BS_GROUPBOX, 16, 154, 580, 318, 0);
    HWND windowed = Child(L"BUTTON", L"Windowed mode and display fixes (required)",
                          BS_AUTOCHECKBOX, 30, 176, 550, 20, kIdWindowed);
    SendMessageW(windowed, BM_SETCHECK, BST_CHECKED, 0);
    EnableWindow(windowed, FALSE);
    Child(L"STATIC",
          L"Windowed checkbox in Options > Video (framed window or borderless fullscreen, "
          L"Alt+Enter switches); frame rate, audio, terrain and second-monitor fixes.",
          0, 50, 197, 530, 32, 0);
    HWND decay = Child(L"BUTTON", L"Throttle Decay setting (included)", BS_AUTOCHECKBOX, 30,
                       236, 550, 20, kIdDecay);
    SendMessageW(decay, BM_SETCHECK, BST_CHECKED, 0);
    EnableWindow(decay, FALSE);
    Child(L"STATIC",
          L"Adds a Throttle Decay On/Off switch to Options > Game. Off until you turn it on.", 0,
          50, 257, 530, 18, 0);
    g_mw5 = Child(L"BUTTON", L"MechWarrior 5-style controls (optional)",
                  WS_TABSTOP | BS_AUTOCHECKBOX, 30, 284, 550, 20, kIdMw5);
    SendMessageW(g_mw5, BM_SETCHECK, initial_mw5 ? BST_CHECKED : BST_UNCHECKED, 0);
    Child(L"STATIC",
          L"MW5-style key layout (X full stop, P power, numpad throttle presets), faster W/S "
          L"throttle, and mouse aiming with an aim point the torso turns to. Leave unticked "
          L"to keep MW4's controls.",
          0, 50, 305, 530, 48, 0);
    g_company = Child(L"BUTTON", L"Full company in campaign missions (optional, experimental)",
                      WS_TABSTOP | BS_AUTOCHECKBOX, 30, 350, 550, 20, kIdCompany);
    SendMessageW(g_company, BM_SETCHECK, initial_company ? BST_CHECKED : BST_UNCHECKED, 0);
    Child(L"STATIC",
          L"Campaign missions that allow lancemates allow 7 (the Secondary Lance too), so you "
          L"field 8 'Mechs. Missions are not rebalanced for it.",
          0, 50, 371, 530, 32, 0);
    std::wstring movies_label = L"Upscaled movies (optional)";
    if (g_has_movies) {
        unsigned long long bytes = 0;
        for (const HdMovie& m : EmbeddedHdMovies()) {
            HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(m.id), RT_RCDATA);
            bytes += resource ? SizeofResource(nullptr, resource) : 0;
        }
        movies_label = L"Upscaled movies (optional, " + std::to_wstring(bytes >> 20) + L" MB)";
    } else {
        movies_label = L"Upscaled movies (not included in this build)";
    }
    g_movies = Child(L"BUTTON", movies_label.c_str(), WS_TABSTOP | BS_AUTOCHECKBOX, 30, 412, 550,
                     20, kIdMovies);
    SendMessageW(g_movies, BM_SETCHECK,
                 g_has_movies && initial_movies ? BST_CHECKED : BST_UNCHECKED, 0);
    Child(L"STATIC",
          L"The intros, campaign movies and menu loops in high resolution (AI-upscaled from "
          L"the originals). The game's own movies stay as they are.",
          0, 50, 433, 530, 32, 0);
    std::wstring reforged_label = L"Reforged graphics (optional)";
    if (g_has_reforged) {
        reforged_label = L"Reforged graphics (optional, " + std::to_wstring(ReforgedPackBytes() >> 20) + L" MB)";
    } else {
        reforged_label = L"Reforged graphics (not included in this build)";
    }
    g_reforged = Child(L"BUTTON", reforged_label.c_str(), WS_TABSTOP | BS_AUTOCHECKBOX, 30, 474, 550,
                       20, kIdReforged);
    SendMessageW(g_reforged, BM_SETCHECK,
                 g_has_reforged && initial_reforged ? BST_CHECKED : BST_UNCHECKED, 0);
    Child(L"STATIC",
          L"MW4Engine's DirectX 11 renderer (by DIMOSUS.X) with the HD Map Pack (by Cyber Lord). "
          L"A REFORGED box on the main menu switches between it and the original look; the game "
          L"restarts to switch.",
          0, 50, 495, 530, 32, 0);

    g_log = Child(L"EDIT", L"",
                  WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 16, 546,
                  580, 114, kIdLog, g_mono);
    g_play = Child(L"BUTTON", L"Play", WS_TABSTOP | BS_PUSHBUTTON, 16, 672, 96, 30, kIdPlay);
    g_install = Child(L"BUTTON", L"Install", WS_TABSTOP | BS_DEFPUSHBUTTON, 288, 672, 96, 30,
                      kIdInstall);
    g_uninstall =
        Child(L"BUTTON", L"Uninstall", WS_TABSTOP | BS_PUSHBUTTON, 394, 672, 96, 30, kIdUninstall);
    Child(L"BUTTON", L"Close", WS_TABSTOP | BS_PUSHBUTTON, 500, 672, 96, 30, kIdClose);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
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
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);

    // --dir "<folder>", --mw5 and --full-company are passed when restarting as
    // administrator.
    std::wstring dir;
    bool mw5 = false;
    bool company = false;
    int movies = -1;
    int reforged = -1;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--dir") == 0 && i + 1 < argc) {
            dir = argv[++i];
        } else if (_wcsicmp(argv[i], L"--mw5") == 0) {
            mw5 = true;
        } else if (_wcsicmp(argv[i], L"--full-company") == 0) {
            company = true;
        } else if (_wcsicmp(argv[i], L"--hd-movies") == 0) {
            movies = 1;
        } else if (_wcsicmp(argv[i], L"--no-hd-movies") == 0) {
            movies = 0;
        } else if (_wcsicmp(argv[i], L"--reforged") == 0) {
            reforged = 1;
        } else if (_wcsicmp(argv[i], L"--no-reforged") == 0) {
            reforged = 0;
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
    // Movies: on unless the install there has them switched off.
    if (movies < 0) {
        movies = dir.empty() || InstalledHdMovies(dir) != 0 ? 1 : 0;
    }
    gui::g_has_movies = !EmbeddedHdMovies().empty();
    gui::g_has_reforged = !ReforgedPack().empty();
    // Reforged: as installed there (off for a first install).
    if (reforged < 0) {
        reforged = !dir.empty() && InstalledReforged(dir) == 1 ? 1 : 0;
    }

    HDC screen = GetDC(nullptr);
    gui::g_dpi = GetDeviceCaps(screen, LOGPIXELSY);
    ReleaseDC(nullptr, screen);
    NONCLIENTMETRICSW metrics{};
    metrics.cbSize = sizeof(metrics);
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);
    gui::g_font = CreateFontIndirectW(&metrics.lfMessageFont);
    LOGFONTW title = metrics.lfMessageFont;
    title.lfHeight = -MulDiv(14, gui::g_dpi, 72);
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

    RECT rect = {0, 0, gui::S(612), gui::S(718)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rect, style, FALSE);
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    gui::g_wnd = CreateWindowExW(0, wc.lpszClassName, L"MechWarrior 4 Mercenaries Modernization Patch",
                                 style, (GetSystemMetrics(SM_CXSCREEN) - width) / 2,
                                 (GetSystemMetrics(SM_CYSCREEN) - height) / 2, width, height,
                                 nullptr, nullptr, instance, nullptr);
    g_output_sink = gui::Sink;
    gui::CreateControls(dir, mw5, company, movies != 0, reforged == 1);
    gui::UpdateState();
    ShowWindow(gui::g_wnd, show);
    UpdateWindow(gui::g_wnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(gui::g_wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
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
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    std::wstring command = L"install";
    std::wstring install;
    bool assumeYes = false;
    int mw5 = -1;
    int company = -1;
    int movies = -1;
    int reforged = -1;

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
        } else if (arg == L"--hd-movies") {
            movies = 1;
        } else if (arg == L"--no-hd-movies") {
            movies = 0;
        } else if (arg == L"--reforged") {
            reforged = 1;
        } else if (arg == L"--no-reforged") {
            reforged = 0;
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
        int result = CommandInstall(install, assumeYes, mw5, company, movies, reforged);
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
