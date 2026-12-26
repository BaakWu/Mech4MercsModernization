#include "hook.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace mw4hook {
namespace {

HANDLE g_log_file = INVALID_HANDLE_VALUE;
CRITICAL_SECTION g_log_lock;
INIT_ONCE g_log_init_once = INIT_ONCE_STATIC_INIT;
Config g_config;
INIT_ONCE g_config_once = INIT_ONCE_STATIC_INIT;

bool LogFolder(wchar_t* out, size_t cch) {
    DWORD len = GetModuleFileNameW(nullptr, out, static_cast<DWORD>(cch));
    if (len == 0 || len >= cch) {
        out[0] = L'\0';
        return false;
    }
    wchar_t* slash = wcsrchr(out, L'\\');
    if (!slash) {
        out[0] = L'\0';
        return false;
    }
    const size_t dir = static_cast<size_t>(slash - out) + 1;
    static const wchar_t kLogs[] = L"mw4hook-logs\\";
    const size_t need = sizeof(kLogs) / sizeof(kLogs[0]);
    if (dir + need > cch) {
        out[0] = L'\0';
        return false;
    }
    memcpy(slash + 1, kLogs, need * sizeof(wchar_t));
    CreateDirectoryW(out, nullptr);
    return true;
}

void BuildLogPath(wchar_t* out, size_t cch) {
    if (!LogFolder(out, cch)) {
        out[0] = L'\0';
        return;
    }
    wchar_t name[64];
    wsprintfW(name, L"mw4hook-%lu.log", GetCurrentProcessId());
    wcscat_s(out, cch, name);
}

// The logs of a process: mw4hook-<pid>.log (this hook) and
// mw4hook-ddraw-<pid>.log (the ddraw proxy).
bool LogPid(const wchar_t* name, DWORD* pid, bool* ddraw) {
    const wchar_t* p = name;
    if (_wcsnicmp(p, L"mw4hook-", 8) != 0) {
        return false;
    }
    p += 8;
    *ddraw = _wcsnicmp(p, L"ddraw-", 6) == 0;
    if (*ddraw) {
        p += 6;
    }
    if (*p < L'0' || *p > L'9') {
        return false;
    }
    wchar_t* end = nullptr;
    *pid = wcstoul(p, &end, 10);
    return end && _wcsicmp(end, L".log") == 0;
}

// Owner, 2026-12-09: the logs in a folder of their own, and only the last
// three sessions kept. Logs left in the game folder by older builds are
// moved in first. A session is a process that ran the game (it has a ddraw
// log; the short process that only relaunches with -window does not count),
// or this one. Logs of processes older than the third newest session are
// deleted.
void TidyLogs() {
    wchar_t folder[MAX_PATH];
    if (!LogFolder(folder, MAX_PATH)) {
        return;
    }
    wchar_t game[MAX_PATH];
    wcscpy_s(game, folder);
    game[wcslen(game) - wcslen(L"mw4hook-logs\\")] = L'\0';
    WIN32_FIND_DATAW fd;
    std::wstring pattern = std::wstring(game) + L"mw4hook-*.log";
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            DWORD pid = 0;
            bool ddraw = false;
            if (LogPid(fd.cFileName, &pid, &ddraw) && pid != GetCurrentProcessId()) {
                MoveFileExW((std::wstring(game) + fd.cFileName).c_str(),
                            (std::wstring(folder) + fd.cFileName).c_str(), MOVEFILE_REPLACE_EXISTING);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    struct Proc {
        DWORD pid;
        ULONGLONG first, last;
        bool session;
    };
    std::vector<Proc> procs;
    h = FindFirstFileW((std::wstring(folder) + L"mw4hook-*.log").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        DWORD pid = 0;
        bool ddraw = false;
        if (!LogPid(fd.cFileName, &pid, &ddraw)) {
            continue;
        }
        const ULONGLONG created = (static_cast<ULONGLONG>(fd.ftCreationTime.dwHighDateTime) << 32) |
                                  fd.ftCreationTime.dwLowDateTime;
        const ULONGLONG written = (static_cast<ULONGLONG>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                                  fd.ftLastWriteTime.dwLowDateTime;
        Proc* p = nullptr;
        for (Proc& q : procs) {
            if (q.pid == pid) {
                p = &q;
            }
        }
        if (!p) {
            procs.push_back({pid, created, written, false});
            p = &procs.back();
        }
        p->first = (std::min)(p->first, created);
        p->last = (std::max)(p->last, written);
        p->session = p->session || ddraw || pid == GetCurrentProcessId();
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::vector<Proc> sessions;
    for (const Proc& p : procs) {
        if (p.session) {
            sessions.push_back(p);
        }
    }
    if (sessions.size() <= 3) {
        return;
    }
    std::sort(sessions.begin(), sessions.end(), [](const Proc& a, const Proc& b) { return a.first > b.first; });
    // Kept: the three newest sessions and anything started since a minute
    // before the oldest of them (its relaunch process).
    const ULONGLONG keep_from = sessions[2].first - 60ull * 10000000ull;
    for (const Proc& p : procs) {
        if (p.pid == GetCurrentProcessId() || p.last >= keep_from || p.first >= keep_from) {
            continue;
        }
        wchar_t name[64];
        wsprintfW(name, L"mw4hook-%lu.log", p.pid);
        DeleteFileW((std::wstring(folder) + name).c_str());
        wsprintfW(name, L"mw4hook-ddraw-%lu.log", p.pid);
        DeleteFileW((std::wstring(folder) + name).c_str());
    }
}

bool BuildGameDirPath(wchar_t* out, size_t cch) {
    if (!out || cch < 2) {
        return false;
    }
    DWORD len = GetModuleFileNameW(nullptr, out, static_cast<DWORD>(cch));
    if (len == 0 || len >= cch) {
        out[0] = L'\0';
        return false;
    }
    wchar_t* slash = wcsrchr(out, L'\\');
    if (!slash) {
        out[0] = L'\0';
        return false;
    }
    slash[1] = L'\0';
    return true;
}

bool BuildGameFilePath(wchar_t* out, size_t cch, const wchar_t* leaf) {
    if (!BuildGameDirPath(out, cch) || !leaf) {
        return false;
    }
    const size_t dir = wcslen(out);
    const size_t n = wcslen(leaf);
    if (dir + n >= cch) {
        out[0] = L'\0';
        return false;
    }
    memcpy(out + dir, leaf, (n + 1) * sizeof(wchar_t));
    return true;
}

void LoadConfig() {
    wchar_t path[MAX_PATH];
    if (!BuildGameFilePath(path, MAX_PATH, L"mw4hook.ini")) {
        return;
    }

    g_config.window_enabled =
        GetPrivateProfileIntW(L"window", L"enabled", 1, path) != 0;
    g_config.relaunch =
        GetPrivateProfileIntW(L"window", L"relaunch", 1, path) != 0;
    g_config.hooks_enabled =
        GetPrivateProfileIntW(L"hook", L"enabled", 1, path) != 0;
    g_config.display_enabled =
        GetPrivateProfileIntW(L"display", L"enabled", 1, path) != 0;
    g_config.checkbox_enabled =
        GetPrivateProfileIntW(L"display", L"checkbox", 1, path) != 0;
    g_config.log_enabled = GetPrivateProfileIntW(L"log", L"enabled", 1, path) != 0;
    g_config.debug_dump_image =
        GetPrivateProfileIntW(L"debug", L"dump_image", 0, path) != 0;
    g_config.debug_automation =
        GetPrivateProfileIntW(L"debug", L"automation", 0, path) != 0;
    g_config.debug_script_diag =
        GetPrivateProfileIntW(L"debug", L"script_diag", 0, path) != 0;
    g_config.controls_mw5 = GetPrivateProfileIntW(L"controls", L"mw5", 0, path) != 0;
    g_config.throttle_decay = GetPrivateProfileIntW(L"controls", L"decay", 0, path) != 0;
    g_config.aim_track_pointer = GetPrivateProfileIntW(L"aim", L"track_pointer", 0, path) != 0;
    wchar_t value[32] = {};
    GetPrivateProfileStringW(L"aim", L"sensitivity", L"1.0", value, 32, path);
    const float sensitivity = static_cast<float>(_wtof(value));
    g_config.aim_sensitivity = (sensitivity > 0.05f && sensitivity < 20.0f) ? sensitivity : 1.0f;
    g_config.aim_marker = GetPrivateProfileIntW(L"aim", L"marker", 1, path) != 0;
    g_config.aim_gyro = GetPrivateProfileIntW(L"aim", L"gyro", 0, path) != 0;
    g_config.aim_gyro_carry = GetPrivateProfileIntW(L"aim", L"gyro_carry", 1, path) != 0;
    g_config.aim_auto_center = GetPrivateProfileIntW(L"aim", L"auto_center", 0, path) != 0;
    g_config.full_company = GetPrivateProfileIntW(L"campaign", L"full_company", 0, path) != 0;
    g_config.solaris_full_strength =
        GetPrivateProfileIntW(L"campaign", L"solaris_full_strength", 0, path) != 0;
    g_config.vanilla_campaign = GetPrivateProfileIntW(L"campaign", L"vanilla", 1, path) != 0;
    g_config.ia_all_missions = GetPrivateProfileIntW(L"instant_action", L"all_missions", 1, path) != 0;
    g_config.hud_sharp = GetPrivateProfileIntW(L"hud", L"sharp", 1, path) != 0;
    g_config.mechlab_filter = GetPrivateProfileIntW(L"mechlab", L"class_filter", 1, path) != 0;
    g_config.mechlab_text = GetPrivateProfileIntW(L"mechlab", L"text_bounds", 1, path) != 0;
    g_config.mechlab_rotation_seconds =
        GetPrivateProfileIntW(L"mechlab", L"rotation_seconds", 10, path);
    g_config.menu_badge = GetPrivateProfileIntW(L"frontend", L"badge", 1, path) != 0;
    g_config.hud_names = GetPrivateProfileIntW(L"hud", L"names", 1, path) != 0;
    g_config.hud_aspect = GetPrivateProfileIntW(L"hud", L"aspect", 1, path) != 0;
    g_config.hud_smooth = GetPrivateProfileIntW(L"hud", L"smooth", 1, path) != 0;
    g_config.debug_hud_trace =
        GetPrivateProfileIntW(L"debug", L"hud_trace", 0, path) != 0;
    g_config.debug_hud_dump = GetPrivateProfileIntW(L"debug", L"hud_dump", 0, path) != 0;
    g_config.debug_hud_factor =
        static_cast<int>(GetPrivateProfileIntW(L"debug", L"hud_factor", 0, path));
    g_config.sound_background = GetPrivateProfileIntW(L"sound", L"background", 1, path) != 0;
    g_config.sound_recover = GetPrivateProfileIntW(L"sound", L"recover", 1, path) != 0;
    g_config.gameos_heap_fallback =
        GetPrivateProfileIntW(L"gameos", L"heap_fallback", 1, path) != 0;
    g_config.debug_sound_lost =
        static_cast<int>(GetPrivateProfileIntW(L"debug", L"sound_lost", 0, path));
    g_config.debug_sound_lost_all =
        GetPrivateProfileIntW(L"debug", L"sound_lost_all", 0, path) != 0;
    g_config.debug_sound_lost_play =
        static_cast<int>(GetPrivateProfileIntW(L"debug", L"sound_lost_play", 0, path));
    g_config.debug_abl_crash =
        static_cast<int>(GetPrivateProfileIntW(L"debug", L"abl_crash", 0, path));
    g_config.input_controllers = GetPrivateProfileIntW(L"input", L"controllers", 1, path) != 0;
    g_config.input_other_devices =
        GetPrivateProfileIntW(L"input", L"other_devices", 0, path) != 0;
    g_config.input_gamepad_layout =
        GetPrivateProfileIntW(L"input", L"gamepad_layout", 1, path) != 0;
    g_config.input_joystick_none =
        GetPrivateProfileIntW(L"input", L"joystick_none", 0, path) != 0;
    // "None" (or "_") = no camouflage; otherwise the camouflage's code, the
    // first character of its MechLab name (e.g. "a" for "a-Snow - SnowBall").
    wchar_t camo[64] = {};
    GetPrivateProfileStringW(L"mechlab", L"default_camo", L"None", camo, 64, path);
    if (_wcsicmp(camo, L"None") == 0) {
        g_config.default_camo = '_';
    } else {
        g_config.default_camo =
            (camo[0] > 0x20 && camo[0] < 0x7F) ? static_cast<char>(camo[0]) : '\0';
    }
}

void EnsureConfig() {
    InitOnceExecuteOnce(&g_config_once, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
        LoadConfig();
        return TRUE;
    }, nullptr, nullptr);
}

BOOL CALLBACK LogInitOnce(PINIT_ONCE, PVOID, PVOID*) {
    InitializeCriticalSection(&g_log_lock);
    EnsureConfig();

    if (!g_config.log_enabled) {
        return TRUE;
    }

    wchar_t path[MAX_PATH];
    BuildLogPath(path, MAX_PATH);
    if (!path[0]) {
        return TRUE;
    }

    g_log_file = CreateFileW(path, FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_log_file == INVALID_HANDLE_VALUE) {
        return TRUE;
    }

    SYSTEMTIME now;
    GetLocalTime(&now);
    char header[128];
    int n = wsprintfA(header, "mw4hook log %04u-%02u-%02u %02u:%02u:%02u pid=%lu\r\n",
                      now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute,
                      now.wSecond, GetCurrentProcessId());
    DWORD written = 0;
    WriteFile(g_log_file, header, static_cast<DWORD>(n), &written, nullptr);

    wchar_t exe_path[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH)) {
        Log("exe: %ls\n", exe_path);
    }
    Log("cmdline: %ls\n", GetCommandLineW());
    TidyLogs();
    return TRUE;
}

}  // namespace

bool GameDirPath(wchar_t* out, size_t cch) { return BuildGameDirPath(out, cch); }

bool GameFilePath(wchar_t* out, size_t cch, const wchar_t* leaf) {
    return BuildGameFilePath(out, cch, leaf);
}

void LogInit(HINSTANCE /*self*/) {
    // Called from the hook worker, never DllMain: profile I/O and log file
    // creation must run outside the loader lock (issue #204).
    InitOnceExecuteOnce(&g_log_init_once, LogInitOnce, nullptr, nullptr);
}

void Log(const char* fmt, ...) {
    if (g_log_file == INVALID_HANDLE_VALUE) {
        return;
    }

    char buffer[2048];
    va_list args;
    va_start(args, fmt);
    int n = _vsnprintf_s(buffer, sizeof(buffer), _TRUNCATE, fmt, args);
    va_end(args);
    if (n <= 0) {
        return;
    }

    EnterCriticalSection(&g_log_lock);
    DWORD written = 0;
    WriteFile(g_log_file, buffer, static_cast<DWORD>(n), &written, nullptr);
    LeaveCriticalSection(&g_log_lock);
}

const Config& GetConfig() {
    EnsureConfig();
    return g_config;
}

}  // namespace mw4hook
