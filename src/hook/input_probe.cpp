// Input device safety (issue #34).
//
// At startup the game enumerates every attached DirectInput device and opens
// each controller. Windows' own DirectInput (dinput.dll) has bugs in its HID
// parsing (CHid_InitAxisClass writes past its tables for some devices) that
// close the game before the menus, and which device triggers them is not
// predictable. So, instead of guessing by device type, the hook finds out:
//
// 1. Probe. Before the game's first enumeration, a throwaway process
//    (rundll32 running ProbeInputDevices from this DLL) enumerates the
//    controllers and opens, configures and reads each one the way a game
//    does. It writes each step to a file before taking it. If DirectInput
//    crashes or hangs on a device, only that process ends; the device it
//    was on is not offered to the game.
//
//    The probe lists the controllers on their own (DIDEVTYPE_JOYSTICK), not
//    all devices at once (#40): a headset or receiver that Windows'
//    DirectInput handles badly while walking the HID devices then cannot
//    cost the player the joystick. The game lists the same way
//    (dinput_proxy.cpp). With [input] other_devices=1 the probe lists every
//    device instead, and if that crashes it falls back to listing the
//    controllers and the other devices separately so the controllers are
//    still found.
// 2. Crash memory. Before the game opens a controller, the device is written
//    to mw4hook-input.ini [opening] and removed when the open returns. An
//    entry left there means the game closed during that open: from the next
//    start the device is listed under [skip] and not offered (delete the
//    file to try it again). This works where the probe cannot run.
// 3. The guard around the open in dinput_proxy.cpp, and [input]
//    controllers=0 (keyboard and mouse only).
#include "hook.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#define DIRECTINPUT_VERSION 0x0700
#include <dinput.h>

extern "C" void* g_pfn_DirectInputCreateEx;  // the real export (dinput_proxy.cpp)

namespace mw4hook {
namespace {

// Defined here so the hook does not link dxguid.lib.
const GUID kIidDirectInput7A = {0x9A4CB684, 0x236D, 0x11D3,
                                {0x8E, 0x9D, 0x00, 0xC0, 0x4F, 0x68, 0x44, 0xAE}};
const GUID kIidDirectInputDevice7A = {0x57D7C6BC, 0x2356, 0x11D3,
                                      {0x8E, 0x9D, 0x00, 0xC0, 0x4F, 0x68, 0x44, 0xAE}};
const GUID kXAxis = {0xA36D02E0, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
const GUID kYAxis = {0xA36D02E1, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
const GUID kZAxis = {0xA36D02E2, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
const GUID kRxAxis = {0xA36D02F4, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
const GUID kRyAxis = {0xA36D02F5, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
const GUID kRzAxis = {0xA36D02E3, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
const GUID kSlider = {0xA36D02E4, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};
const GUID kPov = {0xA36D02F2, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0, 0}};

constexpr DWORD kDidftOptional = 0x80000000;  // DIDFT_OPTIONAL
constexpr BYTE kTypeMouse = 2;     // DIDEVTYPE_MOUSE
constexpr BYTE kTypeKeyboard = 3;  // DIDEVTYPE_KEYBOARD
constexpr BYTE kTypeJoystick = 4;  // DIDEVTYPE_JOYSTICK
constexpr DWORD kProbeTimeoutMs = 6000;  // per round

void FormatGuid(const GUID& g, char (&out)[40]) {
    sprintf_s(out, "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", g.Data1, g.Data2,
              g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5],
              g.Data4[6], g.Data4[7]);
}

// ---------------------------------------------------------------------------
// The probe (runs in rundll32)
// ---------------------------------------------------------------------------

HANDLE g_probe_out = INVALID_HANDLE_VALUE;

void ProbeWrite(const char* text) {
    if (g_probe_out == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0;
    WriteFile(g_probe_out, text, static_cast<DWORD>(strlen(text)), &written, nullptr);
    FlushFileBuffers(g_probe_out);
}

// A crash in the probe: record where, and end the process at once (no
// Windows Error Reporting dialog).
LONG WINAPI ProbeCrashFilter(EXCEPTION_POINTERS* info) {
    void* where = info->ExceptionRecord->ExceptionAddress;
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(where), &module);
    char name[MAX_PATH] = "?";
    if (module) {
        char path[MAX_PATH];
        if (GetModuleFileNameA(module, path, MAX_PATH)) {
            const char* slash = strrchr(path, '\\');
            strcpy_s(name, slash ? slash + 1 : path);
        }
    }
    char line[400];
    sprintf_s(line, "crash %08lX %s+0x%X\r\n", info->ExceptionRecord->ExceptionCode, name,
              module ? static_cast<unsigned>(static_cast<char*>(where) -
                                             reinterpret_cast<char*>(module))
                     : 0u);
    ProbeWrite(line);
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_EXECUTE_HANDLER;
}

struct ProbeList {
    DIDEVICEINSTANCEA devices[32];
    int count;
};

BOOL CALLBACK ProbeCollect(const DIDEVICEINSTANCEA* instance, void* ref) {
    ProbeList* list = static_cast<ProbeList*>(ref);
    if (list->count < 32) {
        list->devices[list->count++] = *instance;
    }
    return DIENUM_CONTINUE;
}

// Axis names and their offsets in the probe's DIJOYSTATE, for the log. The
// Xbox pad's right stick is Rx/Ry on paper, but the driver's object order is
// what the game sees, so record it (issue #42).
BOOL CALLBACK ProbeAxis(const DIDEVICEOBJECTINSTANCEA* object, void*) {
    if ((object->dwType & DIDFT_AXIS) == 0) {
        return DIENUM_CONTINUE;
    }
    char line[160];
    sprintf_s(line, "axis %lu %s\r\n", object->dwOfs, object->tszName);
    ProbeWrite(line);
    return DIENUM_CONTINUE;
}

// The standard joystick format (DIJOYSTATE), as c_dfDIJoystick.
void JoystickFormat(DIDATAFORMAT& format, DIOBJECTDATAFORMAT (&objects)[44]) {
    const DWORD axis = DIDFT_AXIS | DIDFT_ANYINSTANCE | kDidftOptional;
    const GUID* axes[8] = {&kXAxis, &kYAxis, &kZAxis, &kRxAxis,
                           &kRyAxis, &kRzAxis, &kSlider, &kSlider};
    int n = 0;
    for (int i = 0; i < 8; ++i) {
        objects[n++] = {axes[i], static_cast<DWORD>(i * 4), axis, DIDOI_ASPECTPOSITION};
    }
    for (int i = 0; i < 4; ++i) {
        objects[n++] = {&kPov, static_cast<DWORD>(32 + i * 4),
                        DIDFT_POV | DIDFT_ANYINSTANCE | kDidftOptional, 0};
    }
    for (int i = 0; i < 32; ++i) {
        objects[n++] = {nullptr, static_cast<DWORD>(48 + i),
                        DIDFT_BUTTON | DIDFT_ANYINSTANCE | kDidftOptional, 0};
    }
    format = {sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), DIDF_ABSAXIS,
              sizeof(DIJOYSTATE), static_cast<DWORD>(n), objects};
}

struct ProbeMode {
    DWORD list_type;       // DIDEVTYPE to list: 0 = every device
    bool open_controllers; // open the controllers the listing returns
    bool open_other;       // open the non-controller devices too
};

// "S" lists the controllers only and opens them; "A" lists every device and
// opens every device the game may be given ([input] other_devices=1); "T<n>"
// lists one DIDEVTYPE and opens its devices (T4 controllers, T1 the others).
bool ParseProbeMode(const char* mode, ProbeMode* out) {
    if (mode[0] == 'S' && mode[1] == '\0') {
        *out = {kTypeJoystick, true, false};
        return true;
    }
    if (mode[0] == 'A' && mode[1] == '\0') {
        *out = {0, true, true};
        return true;
    }
    if (mode[0] == 'T' && mode[1] >= '1' && mode[1] <= '4' && mode[2] == '\0') {
        const DWORD type = static_cast<DWORD>(mode[1] - '0');
        *out = {type, type == kTypeJoystick, type != kTypeJoystick};
        return true;
    }
    return false;
}

// mode: how to list and what to open (see ParseProbeMode); skip: the instance
// GUIDs that failed in earlier rounds.
void RunProbe(const char* mode_name, const char* skip, const char* out_path) {
    ProbeMode mode = {};
    const bool valid_mode = ParseProbeMode(mode_name, &mode);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetUnhandledExceptionFilter(&ProbeCrashFilter);
    g_probe_out = CreateFileA(out_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_probe_out == INVALID_HANDLE_VALUE) {
        return;
    }
    ProbeWrite("start\r\n");
    if (!valid_mode) {
        ProbeWrite("badmode\r\n");
        CloseHandle(g_probe_out);
        g_probe_out = INVALID_HANDLE_VALUE;
        return;
    }
    using Create_t = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
    auto create = reinterpret_cast<Create_t>(g_pfn_DirectInputCreateEx);
    IDirectInput7A* dinput = nullptr;
    if (!create || FAILED(create(GetModuleHandleW(nullptr), 0x0700, kIidDirectInput7A,
                                 reinterpret_cast<void**>(&dinput), nullptr)) ||
        !dinput) {
        ProbeWrite("nodinput\r\n");
        return;
    }
    static ProbeList list = {};
    const HRESULT enumerated =
        dinput->EnumDevices(mode.list_type, &ProbeCollect, &list, DIEDFL_ATTACHEDONLY);
    char line[200];
    sprintf_s(line, "enum %lu %08lX %d\r\n", static_cast<unsigned long>(mode.list_type),
              static_cast<unsigned long>(enumerated), list.count);
    ProbeWrite(line);
    HWND window = CreateWindowExA(0, "STATIC", "", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                                  nullptr, nullptr);
    static DIOBJECTDATAFORMAT objects[44];
    DIDATAFORMAT format;
    JoystickFormat(format, objects);
    for (int i = 0; i < list.count; ++i) {
        const DIDEVICEINSTANCEA& device = list.devices[i];
        const BYTE type = static_cast<BYTE>(device.dwDevType & 0xFF);
        if (type == kTypeMouse || type == kTypeKeyboard) {
            continue;  // the game is not given it
        }
        const bool open = (type == kTypeJoystick && mode.open_controllers) ||
                          (type != kTypeJoystick && mode.open_other);
        if (!open) {
            continue;
        }
        char guid[40];
        FormatGuid(device.guidInstance, guid);
        if (strstr(skip, guid)) {
            continue;  // failed in an earlier round
        }
        sprintf_s(line, "open %s\r\n", guid);
        ProbeWrite(line);
        IDirectInputDevice7A* dev = nullptr;
        const HRESULT opened = dinput->CreateDeviceEx(device.guidInstance, kIidDirectInputDevice7A,
                                                      reinterpret_cast<void**>(&dev), nullptr);
        if (SUCCEEDED(opened) && dev) {
            dev->SetDataFormat(&format);
            dev->EnumObjects(&ProbeAxis, nullptr, DIDFT_AXIS);
            if (window) {
                dev->SetCooperativeLevel(window, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
            }
            if (SUCCEEDED(dev->Acquire())) {
                DIJOYSTATE state = {};
                dev->Poll();
                dev->GetDeviceState(sizeof(state), &state);
                dev->Unacquire();
            }
            dev->Release();
        }
        sprintf_s(line, "ok %s %08lX\r\n", guid, static_cast<unsigned long>(opened));
        ProbeWrite(line);
    }
    if (window) {
        DestroyWindow(window);
    }
    dinput->Release();
    ProbeWrite("done\r\n");
    CloseHandle(g_probe_out);
    g_probe_out = INVALID_HANDLE_VALUE;
}

// ---------------------------------------------------------------------------
// The game side
// ---------------------------------------------------------------------------

struct Blocked {
    char guid[40];
    char reason[200];
};
Blocked g_blocked[32] = {};
int g_blocked_count = 0;
bool g_enumeration_unsafe = false;  // listing every device at once failed (#40)
bool g_joystick_safe = false;       // controllers can be listed on their own
bool g_other_safe = false;          // DIDEVTYPE_DEVICE can be listed on its own
bool g_initialized = false;
wchar_t g_memory_path[MAX_PATH] = {};  // mw4hook-input.ini next to the game

void Block(const char* guid, const char* reason) {
    for (int i = 0; i < g_blocked_count; ++i) {
        if (strcmp(g_blocked[i].guid, guid) == 0) {
            return;
        }
    }
    if (g_blocked_count < 32) {
        strcpy_s(g_blocked[g_blocked_count].guid, guid);
        strncpy_s(g_blocked[g_blocked_count].reason, reason, _TRUNCATE);
        ++g_blocked_count;
    }
}

void MemoryPath() {
    if (!GameFilePath(g_memory_path, MAX_PATH, L"mw4hook-input.ini")) {
        g_memory_path[0] = L'\0';
    }
}

// [opening] entries left by a crash become [skip]; [skip] entries block.
void LoadCrashMemory() {
    if (!g_memory_path[0] || GetFileAttributesW(g_memory_path) == INVALID_FILE_ATTRIBUTES) {
        return;  // nothing remembered (and no file is created)
    }
    wchar_t keys[4096] = {};
    const bool opening = GetPrivateProfileStringW(L"opening", nullptr, L"", keys, 4096,
                                                  g_memory_path) != 0;
    for (const wchar_t* key = keys; *key; key += wcslen(key) + 1) {
        wchar_t name[128] = {};
        GetPrivateProfileStringW(L"opening", key, L"", name, 128, g_memory_path);
        WritePrivateProfileStringW(L"skip", key, name, g_memory_path);
        char text[160] = {};
        if (WideCharToMultiByte(CP_UTF8, 0, name, -1, text, sizeof(text), nullptr, nullptr) <= 0) {
            strcpy_s(text, "?");
        }
        Log("input: the game closed while opening \"%s\" last time; it is skipped from now on "
            "(delete mw4hook-input.ini to try it again)\n",
            text);
    }
    if (opening) {
        WritePrivateProfileStringW(L"opening", nullptr, nullptr, g_memory_path);
    }
    keys[0] = L'\0';
    GetPrivateProfileStringW(L"skip", nullptr, L"", keys, 4096, g_memory_path);
    for (const wchar_t* key = keys; *key; key += wcslen(key) + 1) {
        char guid[40] = {};
        if (WideCharToMultiByte(CP_UTF8, 0, key, -1, guid, sizeof(guid), nullptr, nullptr) <= 0 ||
            !guid[0]) {
            continue;
        }
        Block(guid, "the game closed while opening it before (mw4hook-input.ini [skip])");
    }
}

struct ProbeOutcome {
    bool started = false;
    bool enumerated = false;
    int checked = 0;
    bool stopped = false;  // an open did not return: another round may get further
};

// A cheap, DirectInput-free fingerprint of the attached raw-input devices.
// If it matches the last successful probe, the crash-prone probe does not
// need to be spawned again on the next launch (#207).
std::string DeviceFingerprint() {
    UINT count = 0;
    const UINT first = GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST));
    if (first == static_cast<UINT>(-1)) {
        return std::string();
    }
    if (count == 0) {
        return "none";
    }
    std::vector<RAWINPUTDEVICELIST> devices(count);
    const UINT got = GetRawInputDeviceList(devices.data(), &count, sizeof(RAWINPUTDEVICELIST));
    if (got == static_cast<UINT>(-1) || got == 0) {
        return std::string();
    }
    std::vector<std::string> names;
    names.reserve(got);
    for (UINT i = 0; i < got; ++i) {
        UINT chars = 0;
        if (GetRawInputDeviceInfoA(devices[i].hDevice, RIDI_DEVICENAME, nullptr, &chars) ==
                static_cast<UINT>(-1) ||
            chars == 0 || chars > 4096) {
            continue;
        }
        std::vector<char> name(chars + 1, 0);
        if (GetRawInputDeviceInfoA(devices[i].hDevice, RIDI_DEVICENAME, name.data(), &chars) ==
            static_cast<UINT>(-1)) {
            continue;
        }
        std::string entry(1, static_cast<char>('0' + (devices[i].dwType & 7)));
        entry += '|';
        entry += name.data();
        names.push_back(std::move(entry));
    }
    std::sort(names.begin(), names.end());
    uint64_t hash = 14695981039346656037ull;
    for (const std::string& name : names) {
        for (unsigned char c : name) {
            hash ^= c;
            hash *= 1099511628211ull;
        }
        hash ^= 0xFF;
        hash *= 1099511628211ull;
    }
    char hex[32] = {};
    sprintf_s(hex, "%016llX", static_cast<unsigned long long>(hash));
    return std::string("raw-") + hex;
}

bool ReadProbeCache(const std::string& fingerprint, int mode) {
    if (fingerprint.empty() || !g_memory_path[0] ||
        GetPrivateProfileIntW(L"probe", L"checked", 0, g_memory_path) == 0 ||
        GetPrivateProfileIntW(L"probe", L"mode", -1, g_memory_path) != mode) {
        return false;
    }
    wchar_t wide_fp[128] = {};
    GetPrivateProfileStringW(L"probe", L"fingerprint", L"", wide_fp, 128, g_memory_path);
    char stored[128] = {};
    if (WideCharToMultiByte(CP_UTF8, 0, wide_fp, -1, stored, sizeof(stored), nullptr, nullptr) <= 0 ||
        fingerprint != stored) {
        return false;
    }
    wchar_t keys[4096] = {};
    if (GetPrivateProfileStringW(L"probe-blocked", nullptr, L"", keys, 4096, g_memory_path)) {
        for (const wchar_t* key = keys; *key; key += wcslen(key) + 1) {
            char guid[40] = {};
            char reason[200] = {};
            wchar_t value[200] = {};
            GetPrivateProfileStringW(L"probe-blocked", key, L"", value, 200, g_memory_path);
            if (WideCharToMultiByte(CP_UTF8, 0, key, -1, guid, sizeof(guid), nullptr, nullptr) > 0 &&
                guid[0] &&
                WideCharToMultiByte(CP_UTF8, 0, value, -1, reason, sizeof(reason), nullptr,
                                    nullptr) > 0) {
                Block(guid, reason[0] ? reason : "blocked by the previous input probe");
            }
        }
    }
    g_joystick_safe =
        GetPrivateProfileIntW(L"probe", L"controllers_safe", 0, g_memory_path) != 0;
    g_other_safe = GetPrivateProfileIntW(L"probe", L"other_safe", 0, g_memory_path) != 0;
    g_enumeration_unsafe =
        GetPrivateProfileIntW(L"probe", L"enumeration_unsafe", 0, g_memory_path) != 0;
    Log("input: device set unchanged; reusing the previous probe result "
        "(controllers_safe %d, other_safe %d)\n",
        g_joystick_safe ? 1 : 0, g_other_safe ? 1 : 0);
    return true;
}

void SaveProbeCache(const std::string& fingerprint, int mode) {
    if (fingerprint.empty() || !g_memory_path[0]) {
        return;
    }
    wchar_t wide_fp[128] = {};
    MultiByteToWideChar(CP_UTF8, 0, fingerprint.c_str(), -1, wide_fp, 128);
    wchar_t number[16] = {};
    WritePrivateProfileStringW(L"probe", L"fingerprint", wide_fp, g_memory_path);
    wsprintfW(number, L"%d", mode);
    WritePrivateProfileStringW(L"probe", L"mode", number, g_memory_path);
    WritePrivateProfileStringW(L"probe", L"checked", L"1", g_memory_path);
    WritePrivateProfileStringW(L"probe", L"controllers_safe", g_joystick_safe ? L"1" : L"0",
                               g_memory_path);
    WritePrivateProfileStringW(L"probe", L"other_safe", g_other_safe ? L"1" : L"0", g_memory_path);
    WritePrivateProfileStringW(L"probe", L"enumeration_unsafe", g_enumeration_unsafe ? L"1" : L"0",
                               g_memory_path);
    WritePrivateProfileStringW(L"probe-blocked", nullptr, nullptr, g_memory_path);
    for (int i = 0; i < g_blocked_count; ++i) {
        wchar_t guid[40] = {};
        wchar_t reason[200] = {};
        MultiByteToWideChar(CP_UTF8, 0, g_blocked[i].guid, -1, guid, 40);
        MultiByteToWideChar(CP_UTF8, 0, g_blocked[i].reason, -1, reason, 200);
        WritePrivateProfileStringW(L"probe-blocked", guid, reason, g_memory_path);
    }
}

const char* ProbeLabel(const char* mode) {
    if (strcmp(mode, "S") == 0) return "controllers";
    if (strcmp(mode, "A") == 0) return "all devices";
    if (strcmp(mode, "T1") == 0) return "other devices";
    return mode;
}

// One probe round. stopped is set when it did not return from a device; the
// caller then runs another round without it (in g_blocked) so the devices
// after it are checked too.
ProbeOutcome RunProbeRound(int round, const char* mode) {
    ProbeOutcome outcome;
    wchar_t dll[MAX_PATH];
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&RunProbeRound), &self);
    if (!self || !GetModuleFileNameW(self, dll, MAX_PATH)) {
        Log("input: probe (%s) not run (module path)\n", ProbeLabel(mode));
        return outcome;
    }
    wchar_t system[MAX_PATH];
    UINT n = GetSystemWow64DirectoryW(system, MAX_PATH);  // 32-bit rundll32 on 64-bit Windows
    if (n == 0 || n >= MAX_PATH) {
        n = GetSystemDirectoryW(system, MAX_PATH);
    }
    wchar_t temp[MAX_PATH];
    if (n == 0 || n >= MAX_PATH || !GetTempPathW(MAX_PATH, temp)) {
        Log("input: probe (%s) not run (paths)\n", ProbeLabel(mode));
        return outcome;
    }
    wchar_t out[MAX_PATH];
    swprintf_s(out, L"%smw4hook-input-%lu.txt", temp, GetCurrentProcessId());
    DeleteFileW(out);
    // Arguments: mode, '|', the devices that failed in earlier rounds, '|',
    // the output.
    wchar_t skip[32 * 40 + 2] = {};
    for (int i = 0; i < g_blocked_count; ++i) {
        wchar_t guid[40];
        MultiByteToWideChar(CP_UTF8, 0, g_blocked[i].guid, -1, guid, 40);
        wcscat_s(skip, guid);
        wcscat_s(skip, L",");
    }
    wchar_t wide_mode[8] = {};
    MultiByteToWideChar(CP_UTF8, 0, mode, -1, wide_mode, 8);
    wchar_t command[4 * MAX_PATH + 32 * 40];
    swprintf_s(command, L"\"%s\\rundll32.exe\" \"%s\",ProbeInputDevices %s|%s|%s", system, dll,
               wide_mode, skip, out);
    wchar_t exe[MAX_PATH];
    swprintf_s(exe, L"%s\\rundll32.exe", system);
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    const DWORD start = GetTickCount();
    if (!CreateProcessW(exe, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi)) {
        Log("input: probe (%s) not run (CreateProcess %lu); relying on the crash memory\n",
            ProbeLabel(mode), GetLastError());
        return outcome;
    }
    const DWORD waited = WaitForSingleObject(pi.hProcess, kProbeTimeoutMs);
    if (waited != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 4);
        WaitForSingleObject(pi.hProcess, 1000);
    }
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    char data[8192] = {};
    HANDLE file = CreateFileW(out, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD got = 0;
    if (file != INVALID_HANDLE_VALUE) {
        ReadFile(file, data, sizeof(data) - 1, &got, nullptr);
        CloseHandle(file);
    }
    DeleteFileW(out);
    data[got] = '\0';
    const DWORD elapsed = GetTickCount() - start;
    if (!strstr(data, "start\r\n")) {
        Log("input: probe (%s) did not start (exit %lu); relying on the crash memory\n",
            ProbeLabel(mode), code);
        return outcome;
    }
    if (strstr(data, "nodinput\r\n")) {
        Log("input: probe (%s) could not create DirectInput; relying on the crash memory\n",
            ProbeLabel(mode));
        return outcome;
    }
    outcome.started = true;  // DirectInput was created; an unlisted type means it failed
    // The last "open" without its "ok" is the device it stopped on.
    char pending[40] = {};
    char crash[200] = {};
    char* next = nullptr;
    for (char* line = strtok_s(data, "\r\n", &next); line;
         line = strtok_s(nullptr, "\r\n", &next)) {
        if (strncmp(line, "enum ", 5) == 0) {
            outcome.enumerated = true;
        } else if (strncmp(line, "open ", 5) == 0) {
            strncpy_s(pending, line + 5, _TRUNCATE);
        } else if (strncmp(line, "ok ", 3) == 0) {
            pending[0] = '\0';
            ++outcome.checked;
        } else if (strncmp(line, "crash ", 6) == 0) {
            strncpy_s(crash, line + 6, _TRUNCATE);
        } else if (strncmp(line, "axis ", 5) == 0) {
            Log("input: probe %s\n", line);
        }
    }
    const char* how = crash[0] ? crash : (waited != WAIT_OBJECT_0 ? "no response" : "exited");
    if (!outcome.enumerated) {
        Log("input: probe (%s): DirectInput failed while listing (%s)\n", ProbeLabel(mode), how);
        return outcome;
    }
    if (pending[0]) {
        char reason[200];
        sprintf_s(reason, "DirectInput failed opening it in the probe (%s)", how);
        Block(pending, reason);
    }
    Log("input: probe (%s) round %d: %d device(s) opened and read in %lu ms%s%s\n",
        ProbeLabel(mode), round, outcome.checked, elapsed,
        pending[0] ? "; stopped on one: " : "", pending[0] ? how : "");
    outcome.stopped = pending[0] != '\0';
    return outcome;
}

// Probe rounds until no open is left unfinished; an opened device that
// crashed or hung the probe is in g_blocked and skipped by the next round.
ProbeOutcome RunProbeRounds(const char* mode) {
    ProbeOutcome total;
    for (int round = 1; round <= 4; ++round) {
        const ProbeOutcome outcome = RunProbeRound(round, mode);
        total.started = total.started || outcome.started;
        total.enumerated = total.enumerated || outcome.enumerated;
        total.checked += outcome.checked;
        total.stopped = outcome.stopped;
        if (!outcome.stopped) {
            break;
        }
    }
    return total;
}

}  // namespace

void InputSafetyInit() {
    if (g_initialized) {
        return;
    }
    g_initialized = true;
    MemoryPath();
    LoadCrashMemory();
    const Config& config = GetConfig();
    if (!config.input_controllers) {
        Log("input: controllers are off ([input] controllers=0): the game gets the keyboard and "
            "mouse only\n");
        return;
    }
    const int cache_mode = config.input_other_devices ? 1 : 0;
    const std::string fingerprint = DeviceFingerprint();
    if (ReadProbeCache(fingerprint, cache_mode)) {
        return;
    }
    if (config.input_other_devices) {
        // The stock-like listing of every device is opt-in ([input]
        // other_devices=1). If it crashes, the controllers are still found by
        // listing them on their own (#40).
        const ProbeOutcome all = RunProbeRounds("A");
        if (all.enumerated || !all.started) {
            // Listed, or the probe could not run at all: keep the stock
            // listing (the crash memory and the open guard still apply).
            g_joystick_safe = true;
            g_other_safe = true;
            if (all.started) {
                SaveProbeCache(fingerprint, cache_mode);
            }
            return;
        }
        g_enumeration_unsafe = true;
        Log("input: listing every device failed; listing the controllers and the other devices "
            "separately instead\n");
        const ProbeOutcome controllers = RunProbeRounds("S");
        g_joystick_safe = controllers.enumerated || !controllers.started;
        const ProbeOutcome others = RunProbeRounds("T1");
        g_other_safe = others.enumerated || !others.started;
        if (!g_joystick_safe) {
            Log("input: the controllers cannot be listed safely: the game gets the keyboard and "
                "mouse only; unplug the device that crashes DirectInput and start again\n");
        }
        if (!g_other_safe) {
            Log("input: the other devices cannot be listed safely: they are left out\n");
        }
        if (controllers.started || others.started) {
            SaveProbeCache(fingerprint, cache_mode);
        }
        return;
    }
    // The game is only given the keyboard, the mouse and the controllers, so
    // list the controllers on their own. A headset or receiver that Windows'
    // DirectInput handles badly while walking every HID device then no longer
    // costs the player the joystick (#40).
    const ProbeOutcome controllers = RunProbeRounds("S");
    // If the probe could not run at all there is no evidence of a bad device:
    // rely on the crash memory and the guarded open, as before.
    g_joystick_safe = controllers.enumerated || !controllers.started;
    if (!controllers.enumerated && controllers.started) {
        Log("input: the controllers cannot be listed safely: the game gets the keyboard and mouse "
            "only; unplug the device that crashes DirectInput and start again\n");
    }
    if (controllers.started) {
        SaveProbeCache(fingerprint, cache_mode);
    }
}

bool InputEnumerationUnsafe() { return g_enumeration_unsafe; }

bool InputTypeSafe(BYTE type) {
    switch (type) {
        case kTypeMouse:
        case kTypeKeyboard:
            return true;  // listed by DirectInput itself, no HID walk
        case kTypeJoystick:
            return g_joystick_safe;
        default:
            return g_other_safe;
    }
}

const char* InputDeviceBlocked(const GUID& instance) {
    char guid[40];
    FormatGuid(instance, guid);
    for (int i = 0; i < g_blocked_count; ++i) {
        if (strcmp(g_blocked[i].guid, guid) == 0) {
            return g_blocked[i].reason;
        }
    }
    return nullptr;
}

void InputOpenBegin(const GUID& instance, const char* name) {
    if (!g_memory_path[0]) {
        return;
    }
    char guid[40];
    FormatGuid(instance, guid);
    wchar_t key[40] = {};
    wchar_t value[128] = {};
    if (MultiByteToWideChar(CP_UTF8, 0, guid, -1, key, 40) <= 0 ||
        MultiByteToWideChar(CP_UTF8, 0, name ? name : "", -1, value, 128) <= 0) {
        return;
    }
    WritePrivateProfileStringW(L"opening", key, value, g_memory_path);
}

void InputOpenEnd(const GUID& instance) {
    if (!g_memory_path[0]) {
        return;
    }
    char guid[40];
    FormatGuid(instance, guid);
    wchar_t key[40];
    MultiByteToWideChar(CP_UTF8, 0, guid, -1, key, 40);
    WritePrivateProfileStringW(L"opening", key, nullptr, g_memory_path);
    // Leave no empty section or file behind.
    wchar_t keys[8] = {};
    if (!GetPrivateProfileStringW(L"opening", nullptr, L"", keys, 8, g_memory_path)) {
        WritePrivateProfileStringW(L"opening", nullptr, nullptr, g_memory_path);
    }
    wchar_t probe[8] = {};
    if (!GetPrivateProfileStringW(nullptr, nullptr, L"", probe, 8, g_memory_path)) {
        DeleteFileW(g_memory_path);
    }
}

}  // namespace mw4hook

// rundll32 "<this dll>",ProbeInputDevices <mode>|<skip>|<output file>
extern "C" void CALLBACK ProbeInputDevices(HWND, HINSTANCE, LPSTR command, int) {
    char* mode_end = command ? strchr(command, '|') : nullptr;
    if (!mode_end) {
        return;
    }
    *mode_end = '\0';
    char* skip = mode_end + 1;
    char* skip_end = strchr(skip, '|');
    if (!skip_end || !skip_end[1]) {
        return;
    }
    *skip_end = '\0';
    mw4hook::ResolveDinputExports();
    mw4hook::RunProbe(command, skip, skip_end + 1);
}
