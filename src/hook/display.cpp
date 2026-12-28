// Display controller: windowed/fullscreen setting, frontend resolution, and
// the Video Options "Windowed" checkbox backend.
//
// GameOS keeps every display change behind one entry point,
// gos_SetScreenMode (12 stdcall arguments). It only records the request and
// sets a pending flag; the main loop applies it on the next frame through the
// windowed or the fullscreen setup routine. Argument 8 requests fullscreen and
// argument 10 requests windowed. The game never sets either flag itself.
//
// The game always runs on GameOS' windowed path. The Windowed setting only
// decides the window (window.cpp): a framed window at the selected
// resolution, or a borderless window over the whole monitor ("fullscreen"
// without changing the display mode). Exclusive fullscreen is never used: on
// current Windows/drivers its 800x600/640x480 mode switches fail and GameOS
// falls back to a window anyway.
//
// The hook wraps gos_SetScreenMode and:
//   - leaves the shell's 800x600 requests alone, so the frontend, MechLab and
//     movies render exactly as designed (the ddraw proxy scales the picture
//     into the window),
//   - replaces mission requests with the selected resolution (3.1c's own
//     index-to-size map disagrees with its dropdown for some entries),
//   - raises 16-bit requests to 32-bit,
//   - never requests exclusive fullscreen.
//
// Only the player changes the Windowed setting (checkbox, or Alt+Enter, which
// window.cpp routes here).
//
// The Shell_CallbackHandler is wrapped to answer a new option id
// (kMwoWindowed) for ShellGetOptionValue/ShellSetOptionValue, to apply a
// Resolution change immediately, and to persist both on ShellSaveOptions.
//
// options.ini [graphics options]:
//   windowed=true|false      new key; missing means true
//   screenwidth/screenheight the selected resolution (existing keys)
#include "hook.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace mw4hook {
namespace {

constexpr int kMwoScreenResolution = 7;
constexpr int kMwoUseExtendedVisibility = 34;
constexpr int kShellSetOptionValue = 49;
constexpr int kShellGetOptionValue = 50;
constexpr int kShellSaveOptions = 51;
constexpr int kShellCreateNewPilot = 18;
constexpr int kShellSelectPilot = 19;
constexpr int kShellRenamePilot = 21;
constexpr int kShellGetSupportedResolutions = 124;
constexpr int kShellGetJoyStickNames = 200;
constexpr int kShellGetJoyListSelected = 207;
constexpr int kShellSetJoyListSelected = 218;

int g_joystick_count = 0;

void SaveJoystickNone(bool disabled) {
    wchar_t path[MAX_PATH];
    if (!GameFilePath(path, MAX_PATH, L"mw4hook.ini")) {
        return;
    }
    WritePrivateProfileStringW(L"input", L"joystick_none", disabled ? L"1" : L"0", path);
}
constexpr int kResolutionCount = 29;
constexpr int kTextTypeNormal = 0;    // listboxes.script TEXT_TYPE_NORMAL (white)
constexpr int kTextTypeSpecial2 = 5;  // TEXT_TYPE_SPECIAL2 (red), the game's "unsupported"

// Options > Video > Screen Resolution (issue #38). The game fills the list
// from a fixed table of 29 sizes (0x0081DCC0) and the 29 labels built from it
// at startup. Its large sizes used to crash or hang at the next mission:
//   - 2560x1600, 3840x2400, 3072x768, 4320x900, 5040x1050: Direct3D 7's
//     CreateDevice (d3dim700.dll, Windows' own runtime) refuses a render
//     target wider or taller than 2048 (mov eax,800h; cmp; ja ->
//     DDERR_INVALIDOBJECT), whatever the card reports (16384 here); GameOS
//     then crashes. The ddraw proxy removes that check in memory
//     (Mw4D3DLimitRemoved), so this list also offers sizes above 2048.
//   - 1440p/4K are not in the game's table at all: HUDNumberText::GetIndex
//     (0x00563A70) has no 1440 or 2160 text set, and its error dialog never
//     shows, so the mission load waited forever. The display hook maps them
//     to the 1600/2400 sets (Hook_HudNumberIndex); without that hook the list
//     omits them.
//   - 2048x1536: the device is made, but the mission load stops on the
//     loading screen (cause not found; still left out).
// The hook writes its own list, so it can also offer sizes the game's table
// lacks (1440p, 4K). The list is the same on every monitor; sizes larger than
// the screen are shown in red, and with Windowed off (borderless) they are
// scaled to fill the screen.
constexpr int kListCount = 29;
constexpr DWORD kResolutions[kListCount * 2] = {
    640,  480,  800,  600,  960,  600,  1024, 768,  1152, 768,  1152, 864,
    1280, 720,  1280, 768,  1280, 800,  1280, 854,  1280, 960,  1280, 1024,
    1360, 768,  1366, 768,  1400, 1050, 1440, 900,  1440, 960,  1600, 900,
    1600, 1024, 1600, 1200, 1680, 1050, 1920, 1080, 1920, 1200, 2560, 1080,
    2560, 1200, 2560, 1440, 2560, 1600, 3440, 1440, 3840, 2160,
};

using SetScreenMode_t = void(__stdcall*)(DWORD, DWORD, DWORD, DWORD, DWORD, DWORD,
                                         DWORD, DWORD, DWORD, DWORD, DWORD, DWORD);
using ShellCallback_t = int(__stdcall*)(DWORD, DWORD, int*);

SetScreenMode_t g_set_screen_mode = nullptr;   // trampoline
ShellCallback_t g_shell_callback = nullptr;    // trampoline

// Game globals (located from the gos_SetScreenMode and mode-handler code).
volatile DWORD* g_bpp = nullptr;
volatile DWORD* g_device = nullptr;
volatile BYTE* g_arg5 = nullptr;
volatile BYTE* g_arg6 = nullptr;
volatile BYTE* g_arg7 = nullptr;
volatile BYTE* g_fullscreen = nullptr;
volatile DWORD* g_mission_width = nullptr;    // the game's own selected size
volatile DWORD* g_mission_height = nullptr;
// The (width, height) pairs behind the dropdown's rows: the game's table (29),
// or kResolutions (kListCount) once the hook has written the list
// (ListResolutions).
const DWORD* g_resolutions = nullptr;
int g_resolution_count = kResolutionCount;
DWORD g_list[kListCount * 2] = {};
int g_list_count = 0;

// The ddraw proxy removes Direct3D 7's 2048 width/height check in memory
// (issue #38). Without it, the sizes above 2048 would fail at device
// creation; keep them out of the list then.
bool D3DLimitRemoved() {
    static int cached = -1;
    if (cached < 0) {
        HMODULE ddraw = GetModuleHandleW(L"ddraw.dll");
        if (!ddraw) {
            // ddraw, and with it the d3dim700 patch, loads when the game
            // first renders. Accept the size for now; the list is built
            // later, when the patch result is known.
            return true;
        }
        auto fn = reinterpret_cast<int (*)()>(
            GetProcAddress(ddraw, "Mw4D3DLimitRemoved"));
        cached = fn && fn() ? 1 : 0;
    }
    return cached == 1;
}

bool BigSizeAllowed(int w, int h) {
    return (w <= 2048 && h <= 2048) || D3DLimitRemoved();
}

// HUDNumberText::GetIndex (0x00563A70) only has text sets for the heights
// 480, 600, 720, 768, 800, 854, 864, 900, 960, 1024, 1050, 1080, 1200, 1536,
// 1600 and 2400. Any other height takes its error path (0x563D01), whose
// dialog never appears, and the mission load waits forever. Give 1440p and 4K
// the nearest set for the duration of the call; the real height is restored
// immediately. Issue #38.
volatile DWORD* g_screen_height = nullptr;  // 0x124066C
using HudIndex_t = int(__stdcall*)(int);
HudIndex_t g_hud_index = nullptr;
bool g_hud_height_fix = false;

int __stdcall Hook_HudNumberIndex(int kind) {
    if (!g_hud_index) {
        return 0;
    }
    const DWORD height = g_screen_height ? *g_screen_height : 0;
    DWORD mapped = height;
    if (height == 1440) {
        mapped = 1600;
    } else if (height == 2160) {
        mapped = 2400;
    }
    static DWORD logged[16] = {};
    static int logged_count = 0;
    bool seen = false;
    for (int i = 0; i < logged_count; ++i) {
        if (logged[i] == height) {
            seen = true;
        }
    }
    if (!seen && logged_count < 16) {
        logged[logged_count++] = height;
        Log("display: HUD text height %lu (kind %d)\n", height, kind);
    }
    if (mapped != height && g_screen_height) {
        *g_screen_height = mapped;
    }
    const int result = g_hud_index(kind);
    if (mapped != height && g_screen_height) {
        *g_screen_height = height;
    }
    return result;
}

// 1440 and 2160 need the HUD-number height hook above. Checked only once the
// hooks are in place (the list is built and missions start later).
bool HudHeightAllowed(int h) {
    return (h != 1440 && h != 2160) || g_hud_height_fix;
}

// The dropdown is general, not limited to the current monitor: every curated
// size is written, larger ones in red. Only sizes one of the two fixes above
// cannot play are omitted.
void BuildResolutionList() {
    static bool built = false;
    if (built) {
        return;
    }
    built = true;
    g_list_count = 0;
    for (int i = 0; i < kListCount; ++i) {
        const int w = static_cast<int>(kResolutions[i * 2]);
        const int h = static_cast<int>(kResolutions[i * 2 + 1]);
        if (!BigSizeAllowed(w, h) || !HudHeightAllowed(h)) {
            continue;
        }
        g_list[g_list_count * 2] = static_cast<DWORD>(w);
        g_list[g_list_count * 2 + 1] = static_cast<DWORD>(h);
        ++g_list_count;
    }
    g_resolutions = g_list;
    g_resolution_count = g_list_count;
    Log("display: resolution list %d of %d sizes (D3D 2048 check %s)\n",
        g_list_count, kListCount, D3DLimitRemoved() ? "removed" : "present");
}

bool g_windowed = true;
int g_sel_width = 1024;
int g_sel_height = 768;

// The size the game last asked for. 800x600 means the shell (frontend or the
// in-mission options overlay); anything else is the mission.
DWORD g_req_width = 800;
DWORD g_req_height = 600;
wchar_t g_options_path[MAX_PATH] = {};
bool g_installed = false;

bool SaneSize(int w, int h) { return w >= 640 && h >= 480 && w <= 16384 && h <= 16384; }

void OptionsPath() {
    if (!GameFilePath(g_options_path, MAX_PATH, L"options.ini")) {
        g_options_path[0] = L'\0';
    }
}

void PersistWindowed() {
    if (g_options_path[0]) {
        WritePrivateProfileStringW(L"graphics options", L"windowed",
                                   g_windowed ? L"true" : L"false", g_options_path);
    }
}

void PersistResolution() {
    if (!g_options_path[0]) {
        return;
    }
    wchar_t value[16];
    swprintf_s(value, L"%d", g_sel_width);
    WritePrivateProfileStringW(L"graphics options", L"screenwidth", value, g_options_path);
    swprintf_s(value, L"%d", g_sel_height);
    WritePrivateProfileStringW(L"graphics options", L"screenheight", value, g_options_path);
}

int ResolutionIndex(int w, int h) {
    if (!g_resolutions) {
        return -1;
    }
    for (int i = 0; i < g_resolution_count; ++i) {
        if (static_cast<int>(g_resolutions[i * 2]) == w &&
            static_cast<int>(g_resolutions[i * 2 + 1]) == h) {
            return i;
        }
    }
    return -1;
}

bool Playable(int w, int h) {
    if (!BigSizeAllowed(w, h)) {
        return false;
    }
    for (int i = 0; i < kListCount; ++i) {
        if (static_cast<int>(kResolutions[i * 2]) == w &&
            static_cast<int>(kResolutions[i * 2 + 1]) == h) {
            return true;
        }
    }
    return false;
}

// A size the game cannot play (2048x1536, one of the game's other removed
// sizes, or a large size when the D3D patch is missing, from an older
// options.ini) is replaced by the listed size of the closest shape that fits
// inside it, the largest of those (2048x1536 -> 1600x1200,
// 3840x2400 -> 1920x1200, 5040x1050 -> 1600x900).
void PlayableSize(int* w, int* h) {
    if (Playable(*w, *h)) {
        return;
    }
    const double aspect = static_cast<double>(*w) / *h;
    int best = -1;
    double best_diff = 0.0;
    for (int i = 0; i < kListCount; ++i) {
        const int cw = static_cast<int>(kResolutions[i * 2]);
        const int ch = static_cast<int>(kResolutions[i * 2 + 1]);
        if (cw > *w || ch > *h || !BigSizeAllowed(cw, ch)) {
            continue;
        }
        const double diff = std::fabs(static_cast<double>(cw) / ch - aspect);
        const bool closer = best < 0 || diff < best_diff - 0.01;
        const bool same_but_larger =
            best >= 0 && std::fabs(diff - best_diff) <= 0.01 &&
            cw * ch > static_cast<int>(kResolutions[best * 2] * kResolutions[best * 2 + 1]);
        if (closer || same_but_larger) {
            best = i;
            best_diff = diff;
        }
    }
    if (best < 0) {
        best = 3;  // 1024x768
    }
    Log("display: %dx%d cannot be played (see display.cpp); using %lux%lu\n", *w, *h,
        kResolutions[best * 2], kResolutions[best * 2 + 1]);
    *w = static_cast<int>(kResolutions[best * 2]);
    *h = static_cast<int>(kResolutions[best * 2 + 1]);
}

// Runs after the game's ShellGetSupportedResolutions (0x0051CD50) has filled
// the Video tab's list: args[1] = list_item[] (one char* per row; the
// handler gives each row a private 128-byte string), args[2] =
// list_item_type[], args[3] = the row count (29; the script sets the list's
// length from it). Writes kResolutions' labels, in the game's "W x H" form,
// their types and their count into it. The game shows a row in red unless
// GameOS reports it as a fullscreen display mode, which under the patch
// failed for every row; the patch never changes the display mode, so a row
// is white when it fits on the primary monitor and red when the picture is
// scaled down to fit (any row can still be chosen, as before).
bool ListResolutions(const int* args) {
    __try {
        char** items = reinterpret_cast<char**>(args[1]);
        int* types = reinterpret_cast<int*>(args[2]);
        int* count = reinterpret_cast<int*>(args[3]);
        if (!items || !types || !count || *count != kResolutionCount) {
            return false;
        }
        BuildResolutionList();
        for (int i = 0; i < g_resolution_count; ++i) {
            if (!items[i] || IsBadWritePtr(items[i], 16)) {
                return false;
            }
        }
        const DWORD screen_w = static_cast<DWORD>(GetSystemMetrics(SM_CXSCREEN));
        const DWORD screen_h = static_cast<DWORD>(GetSystemMetrics(SM_CYSCREEN));
        int fit = 0;
        for (int i = 0; i < g_resolution_count; ++i) {
            const DWORD w = g_resolutions[i * 2];
            const DWORD h = g_resolutions[i * 2 + 1];
            sprintf_s(items[i], 16, "%lu x %lu", w, h);
            const bool fits = w <= screen_w && h <= screen_h;
            types[i] = fits ? kTextTypeNormal : kTextTypeSpecial2;
            fit += fits ? 1 : 0;
        }
        *count = g_resolution_count;
        static bool logged = false;
        if (!logged) {
            logged = true;
            Log("display: resolution list written (%d sizes, %d fit the %lux%lu monitor)\n",
                g_resolution_count, fit, screen_w, screen_h);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void SyncGameSelectedSize() {
    if (g_mission_width && g_mission_height) {
        *g_mission_width = static_cast<DWORD>(g_sel_width);
        *g_mission_height = static_cast<DWORD>(g_sel_height);
    }
}

void __stdcall Hook_SetScreenMode(DWORD width, DWORD height, DWORD bpp, DWORD device,
                                  DWORD a5, DWORD a6, DWORD a7, DWORD goto_full,
                                  DWORD a9, DWORD goto_window, DWORD a11,
                                  DWORD renderer) {
    const DWORD req_w = width;
    const DWORD req_h = height;
    g_req_width = req_w;
    g_req_height = req_h;
    SyncGameSelectedSize();
    const bool shell = req_w == 800 && req_h == 600;
    if (!shell) {
        if (!BigSizeAllowed(g_sel_width, g_sel_height) ||
            !HudHeightAllowed(g_sel_height)) {
            // One of the issue #38 fixes failed, so a size saved by an older
            // run may not be playable; fall back to the nearest listed size.
            PlayableSize(&g_sel_width, &g_sel_height);
            if (!HudHeightAllowed(g_sel_height)) {
                g_sel_width = 1920;
                g_sel_height = 1200;
                Log("display: HUD height fallback missing; using 1920x1200\n");
            }
        }
        width = static_cast<DWORD>(g_sel_width);
        height = static_cast<DWORD>(g_sel_height);
    }
    if (bpp == 16) {
        bpp = 32;
    }
    // Never GameOS' exclusive fullscreen: Windowed off is a borderless window
    // (window.cpp). If GameOS is somehow in exclusive mode, bring it back.
    const bool fullscreen_now = g_fullscreen && *g_fullscreen != 0;
    goto_full = 0;
    goto_window = fullscreen_now ? 1 : 0;
    Log("gos_SetScreenMode %lux%lu -> %lux%lux%lu %s%s%s\n", req_w, req_h, width,
        height, bpp, fullscreen_now ? "[fullscreen]" : "[windowed]",
        goto_full ? " goto-fullscreen" : "", goto_window ? " goto-windowed" : "");
    g_set_screen_mode(width, height, bpp, device, a5, a6, a7, goto_full, a9,
                      goto_window, a11, renderer);
}

// Re-issue the current mode with the hook's size/flags. Runs on the game
// thread (from a script callback); the switch itself happens next frame.
void ApplyDisplay() {
    if (!g_set_screen_mode || !g_bpp) {
        return;
    }
    SyncGameSelectedSize();
    // Re-issue the game's last request so shell/mission state is preserved.
    Hook_SetScreenMode(g_req_width, g_req_height, *g_bpp, *g_device, *g_arg5, *g_arg6,
                       *g_arg7, 0, 0, 0, 0, 0);
}


// Pilot callbacks (18, 19, 21) and the lance 'Mech name (56) pass a
// pointer to a string pointer. Its address bytes can themselves look like
// a printable name. Never try the direct interpretation for these slots.
const char* ScriptString(int arg, bool indirectOnly = false) {
    auto printable = [](const char* s) {
        if (!s || IsBadReadPtr(s, 1)) {
            return false;
        }
        for (int i = 0; i < 64; ++i) {
            if (IsBadReadPtr(s + i, 1)) {
                return false;
            }
            if (s[i] == '\0') {
                return i > 0;
            }
            if (static_cast<unsigned char>(s[i]) < 0x20) {
                return false;
            }
        }
        return false;
    };
    const char* direct = reinterpret_cast<const char*>(arg);
    if (!indirectOnly && printable(direct)) {
        return direct;
    }
    if (reinterpret_cast<UINT_PTR>(direct) >= 0x10000 && !IsBadReadPtr(direct, sizeof(char*))) {
        const char* indirect = *reinterpret_cast<const char* const*>(direct);
        if (printable(indirect)) {
            return indirect;
        }
    }
    return nullptr;
}

int CallOriginal(DWORD a1, DWORD a2, int cmd, int option, int* value) {
    int args[3] = {cmd, option, reinterpret_cast<int>(value)};
    return g_shell_callback(a1, a2, args);
}

int __stdcall ShellCallbackBody(DWORD a1, DWORD a2, int* args);

// Test aid ([debug] automation=1): the shell calls a regression test reads
// back from the log (tools/Test-Mw4Regression.ps1) - pilot selection, the
// Instant Action lance, 'Mech, map, difficulty and time, and the mission
// result. Returns the number of arguments to show, or -1 for other calls.
int TracedShellArgs(int cmd) {
    switch (cmd) {
    case 1:   // ShellInitIAScreen
        return 0;
    case 5:   // ShellSetMech: index, name, skin
        return 3;
    case 7:   // ShellSetTime
    case 70:  // ShellGetTimeOfDay (Instant Action screen opens; set only on change)
    case 73:  // ShellIAGetDifficulty (same)
    case 54:  // ShellIASetMissionType
    case 74:  // ShellIASetDifficulty
        return 1;
    case 49:  // ShellSetOptionValue: option, value
        return 2;
    case 18:  // ShellCreateNewPilot
    case 19:  // ShellSelectPilot
        return 1;
    case 55:  // ShellIASetLancemate: slot, pilot index
        return 2;
    case 56:  // ShellIASetLancemateMech: slot, index, name
        return 3;
    case 71:  // ShellSetIAMissionName: name, index, id
        return 3;
    case 88:  // ShellIAGetResults: mission, pilot, deaths, kills, result, type, difficulty
        return 7;
    default:
        return -1;
    }
}

void TraceShellCall(int cmd, const int* args, int count, int result) {
    char line[512];
    int used = sprintf_s(line, "shell: %d ->%d", cmd, result);
    for (int i = 1; i <= count && used > 0 && used < 400; ++i) {
        if (IsBadReadPtr(args + i, sizeof(int))) {
            break;
        }
        const int v = args[i];
        const bool pilot = (cmd == kShellCreateNewPilot || cmd == kShellSelectPilot) && i == 1;
        const char* text = ScriptString(v, pilot || (cmd == 56 && i == 3));
        if (text) {
            used += sprintf_s(line + used, sizeof(line) - used, " '%.48s'", text);
        } else if (v > 0x10000 && !IsBadReadPtr(reinterpret_cast<void*>(v), 4)) {
            used += sprintf_s(line + used, sizeof(line) - used, " %d",
                              *reinterpret_cast<const int*>(v));
        } else {
            used += sprintf_s(line + used, sizeof(line) - used, " #%d", v);
        }
    }
    Log("%s\n", line);
}

// Test aid: the Instant Action 'Mech lists (ShellDataGetMechs 4 for the lance
// commander, ShellIAGetMechsWithEmpty 114 for the lancemates). The droplists
// show only the stock entries, in this order, so the test can find a
// chassis' row by name. Logged once per list.
void TraceMechList(int cmd, const int* args) {
    static bool logged[2] = {};
    bool& done = logged[cmd == 4 ? 0 : 1];
    if (done || IsBadReadPtr(args + 1, 2 * sizeof(int))) {
        return;
    }
    char* const* names = reinterpret_cast<char* const*>(args[1]);
    const int* stock = reinterpret_cast<const int*>(args[2]);
    if (!names || !stock) {
        return;
    }
    done = true;
    int row = 0;
    __try {
        for (int i = 0; i < 1024; ++i) {
            if (IsBadReadPtr(names + i, sizeof(char*)) || IsBadReadPtr(stock + i, sizeof(int))) {
                break;
            }
            const char* name = names[i];
            if (!name || IsBadReadPtr(name, 1)) {
                break;
            }
            if (stock[i] != 1) {
                continue;
            }
            const char* text = ScriptString(reinterpret_cast<int>(name));
            Log("shell: %d row %d '%.48s'\n", cmd, row++, text ? text : "");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("shell: %d list read failed\n", cmd);
    }
    Log("shell: %d rows %d\n", cmd, row);
}

// ShellClearMechLabScreen destroys the MechLab data object and unregisters
// its 4 $$ variables (ML_CallbackHandler, m_isCampaign, m_chassisCount,
// m_mechLabCount). Scripts call it while switching away from the MechLab
// (e.g. to the Free Market), but GameOS can still deliver a queued message to
// the dying MechLab screen afterwards; its GUI blocks need those variables
// and fail with a script error at MechBay_main.script(649) (or another line).
// Destroy the object only after the screen has actually changed (when the next
// screen script is fetched, or before a new MechLab data init).
using ClearMechLab_t = int(__cdecl*)();
ClearMechLab_t g_clear_mechlab = nullptr;
// Only the shell thread which requested the clear may run it. Archive
// callbacks on other threads are not screen transitions.
volatile LONG g_pending_mechlab_thread = 0;

int __stdcall Hook_ShellCallback(DWORD a1, DWORD a2, int* args) {
    const int cmd = args ? args[0] : -1;
    if (GetConfig().debug_script_diag && (cmd == 2 || cmd == 3 || cmd == 12)) {
        Log("scriptdiag: ShellCallback cmd=%d (%s)\n", cmd,
            cmd == 2 ? "InitMechLabScreen"
                     : (cmd == 3 ? "ClearMechLabScreen" : "InitCampaignMechLab"));
        LogScriptLocation("ShellCallback");
    }
    int traced = GetConfig().debug_automation ? TracedShellArgs(cmd) : -1;
    if (cmd == kShellSetOptionValue && (args[1] == 207 || args[1] == 208)) {
        traced = -1;  // logged as mechlab: lines
    }
    const int result = ShellCallbackBody(a1, a2, args);
    // InstantAction.script resubmits the mission row (71) at launch only
    // for Mission Play. Reset on a change of mode, results or campaign.
    if (cmd == 54 || cmd == 88 || cmd == 30) {
        SetLanceDrop(cmd == 30 && GetConfig().full_company);
    } else if (cmd == 71 && result > 0) {
        const auto* row = reinterpret_cast<const int*>(args[2]);
        if (!IsBadReadPtr(row, sizeof(*row))) {
            SetLanceDrop(true, SoloMissionPlayMap(*row));
        }
    }
    if (traced >= 0) {
        TraceShellCall(cmd, args, traced, result);
    }
    if (GetConfig().debug_automation && (cmd == 4 || cmd == 114)) {
        TraceMechList(cmd, args);
    }
    return result;
}

int __stdcall ShellCallbackBody(DWORD a1, DWORD a2, int* args) {
    const int cmd = args ? args[0] : -1;
    if (cmd == 30) {  // ShellCampaignGetMissionRegionData
        return CampaignMissionRegion(g_shell_callback, a1, a2, args);
    }
    if (cmd == 3 && g_clear_mechlab && ShellScriptHookActive()) {
        InterlockedExchange(&g_pending_mechlab_thread, static_cast<LONG>(GetCurrentThreadId()));
        if (GetConfig().debug_script_diag) {
            Log("scriptdiag: ClearMechLabScreen deferred until the screen changes\n");
        }
        return 1;
    }
    if (cmd == 2 || cmd == 12) {  // ShellInitMechLabScreen / ShellInitCampaignMechLab
        FlushDeferredMechLabClear();
    }
    // Joystick list (issue #40 follow-up): the script adds a "None" item at
    // index = device count. Remember the count, show None when selected, and
    // stop passing input when None is picked.
    if (cmd == kShellGetJoyStickNames && args && args[1]) {
        const int result = g_shell_callback(a1, a2, args);
        g_joystick_count = *reinterpret_cast<int*>(args[1]);
        return result;
    }
    if (cmd == kShellGetJoyListSelected && args && args[1]) {
        const int result = g_shell_callback(a1, a2, args);
        if (JoystickDisabled() && g_joystick_count > 0) {
            *reinterpret_cast<int*>(args[1]) = g_joystick_count;
        }
        return result;
    }
    if (cmd == kShellSetJoyListSelected && args && args[1]) {
        const int value = *reinterpret_cast<int*>(args[1]);
        if (g_joystick_count > 0) {
            const bool none = value >= g_joystick_count;
            SetJoystickDisabled(none);
            SaveJoystickNone(none);
            if (none) {
                return 0;  // keep the game's previous index; input is off
            }
        }
        return g_shell_callback(a1, a2, args);
    }
    if (GetConfig().debug_automation && (cmd == 100 || cmd == 101)) {
        // Test aid: how the Controls screen passes a key binding.
        auto show = [](int v) {
            static char text[4][48];
            static int slot = 0;
            char* out = text[slot++ & 3];
            if (v > 0x10000 && !IsBadReadPtr(reinterpret_cast<void*>(v), 4)) {
                sprintf_s(out, 48, "%08X->%d", v, *reinterpret_cast<int*>(v));
            } else {
                sprintf_s(out, 48, "%d", v);
            }
            return out;
        };
        Log("controls: callback %d args %s %s %s %s\n", cmd, show(args[1]), show(args[2]),
            show(args[3]), show(args[4]));
    }
    if (cmd == kShellGetSupportedResolutions && args) {
        // The tab asks for the list before it reads the selection, so the
        // index below already maps onto these rows.
        const int result = g_shell_callback(a1, a2, args);
        if (ListResolutions(args)) {
            // BuildResolutionList set g_resolutions/g_resolution_count.
        } else {
            Log("display: resolution list not as expected; the game's list is kept\n");
        }
        return result;
    }
    if (cmd == kShellSetOptionValue && args && args[1] == kMwoVanillaTrace) {
        // FreeMarket.script reports what the vanilla filter left of a market
        // page (shellscript.cpp): items before, items after.
        auto int_arg = [](int v) {
            return v > 0x10000 && !IsBadReadPtr(reinterpret_cast<void*>(v), 4)
                       ? *reinterpret_cast<const int*>(v)
                       : v;
        };
        static int logged = 0;
        if (logged < 200) {
            ++logged;
            Log("vanilla: free market page %d items -> %d (original-game only)\n",
                int_arg(args[2]), int_arg(args[3]));
        }
        return 1;
    }
    if (cmd == kShellSetOptionValue && args && (args[1] == 207 || args[1] == 208)) {
        // Test aid: the MechLab class filter's visible rows (shellscript.cpp,
        // only sent with [debug] automation=1). Not passed to the game.
        auto int_arg = [](int v) {
            return v > 0x10000 && !IsBadReadPtr(reinterpret_cast<void*>(v), 4)
                       ? *reinterpret_cast<const int*>(v)
                       : v;
        };
        if (args[1] == 208) {
            Log("mechlab: filter %d, %d rows\n", int_arg(args[2]), int_arg(args[3]));
        } else {
            const char* name = ScriptString(args[2]);
            Log("mechlab: row '%.48s' class %d\n", name ? name : "?", int_arg(args[3]));
        }
        return 1;
    }
    if ((cmd == kShellGetOptionValue || cmd == kShellSetOptionValue) && args[2]) {
        const int option = args[1];
        int* value = reinterpret_cast<int*>(args[2]);
        if (option == kMwoThrottleDecay) {
            if (cmd == kShellGetOptionValue) {
                *value = ThrottleDecayEnabled() ? 1 : 0;
            } else {
                SetThrottleDecay(*value != 0);
            }
            return 1;
        }
        if (option == kMwoNewPilotCamo || option == kMwoPilotCamo) {
            // Join Regiment's Camouflage list: 204 = new pilot (starts at the
            // default), 205 = Update of the selected pilot (starts at its
            // last choice).
            const bool update = option == kMwoPilotCamo;
            if (cmd == kShellSetOptionValue) {
                ChoosePilotCamo(*value);
            } else {
                *value = update ? CurrentPilotCamoIndex() : CamoIndex(GetConfig().default_camo);
            }
            return 1;
        }
        if (option == kMwoNewPilotVanilla) {
            // Join Regiment's Vanilla Campaign box (s_checkbox state, 2 = ticked).
            if (cmd == kShellSetOptionValue) {
                ChoosePilotVanilla(*value == 2);
            } else {
                *value = 0;
            }
            return 1;
        }
        if (option == kMwoPilotVanilla) {
            // Command Center indicator and Free Market filter for this pilot.
            if (cmd == kShellGetOptionValue) {
                *value = GetConfig().vanilla_campaign && CurrentPilotVanilla() ? 1 : 0;
            }
            return 1;
        }
        if (option == kMwoMechClass) {
            // MechLab weight-class filter (shellscript.cpp), kept per session.
            static int s_class = 0;
            if (cmd == kShellGetOptionValue) {
                *value = s_class;
            } else {
                s_class = (*value >= 0 && *value <= 5) ? *value : 0;
            }
            return 1;
        }
        if (option == kMwoGyroAim) {
            if (cmd == kShellGetOptionValue) {
                *value = GyroAimEnabled() ? 1 : 0;
            } else {
                SetGyroAim(*value != 0);
            }
            return 1;
        }
        if (option == kMwoWindowed) {
            if (cmd == kShellGetOptionValue) {
                *value = g_windowed ? 1 : 0;
            } else {
                Log("display: script sets Windowed = %d\n", *value);
                SetWindowedMode(*value != 0);
            }
            return 1;
        }
        if (option == kMwoScreenResolution && g_resolutions) {
            if (cmd == kShellGetOptionValue) {
                int result = g_shell_callback(a1, a2, args);
                int index = ResolutionIndex(g_sel_width, g_sel_height);
                if (index >= 0) {
                    *value = index;
                }
                return result;
            }
            // 3.1c's SetOptionValue(7) falls through into the
            // UseExtendedVisibility case and stores the resolution index
            // there too. Preserve that option across the call.
            int extended = 0;
            CallOriginal(a1, a2, kShellGetOptionValue, kMwoUseExtendedVisibility, &extended);
            int result = g_shell_callback(a1, a2, args);
            CallOriginal(a1, a2, kShellSetOptionValue, kMwoUseExtendedVisibility, &extended);
            const int index = *value;
            Log("display: script sets Resolution = index %d\n", index);
            if (index >= 0 && index < g_resolution_count) {
                int w = static_cast<int>(g_resolutions[index * 2]);
                int h = static_cast<int>(g_resolutions[index * 2 + 1]);
                PlayableSize(&w, &h);  // the game's own list, if the hook's is not in use
                if (SaneSize(w, h) && (w != g_sel_width || h != g_sel_height)) {
                    g_sel_width = w;
                    g_sel_height = h;
                    Log("display: resolution -> %dx%d (index %d)\n", w, h, index);
                    ApplyWindowLayout();  // the window size, now
                    ApplyDisplay();       // the mission size, if in a mission
                }
            }
            return result;
        }
    }
    // Copy the script-owned names before the shell can refresh the roster.
    char pilot[64] = {}, renamed[64] = {};
    if (cmd == kShellCreateNewPilot || cmd == kShellSelectPilot || cmd == kShellRenamePilot) {
        if (const char* name = ScriptString(args[1], true)) {
            strcpy_s(pilot, name);
        }
        if (cmd == kShellRenamePilot) {
            if (const char* name = ScriptString(args[2], true)) {
                strcpy_s(renamed, name);
            }
        }
    }
    int result = g_shell_callback(a1, a2, args);
    if (cmd == 100) {
        // ShellControlSetDefault (Controls screen DEFAULT): MW4's layout has
        // just been restored; with [controls] mw5=1 apply the MW5 layout.
        ApplyMw5Layout(g_shell_callback, a1, a2);
    }
    if (cmd == kShellSaveOptions) {
        // The game rewrites screenwidth/screenheight from its own index map,
        // which disagrees with the dropdown for some entries. Write ours last.
        PersistResolution();
        PersistWindowed();
    }
    if (cmd == kShellCreateNewPilot && result >= 0) {
        // A new pilot starts from MekTek's template profile: its control list
        // shows a WASD layout that is not what loads for play (the mission
        // uses MW4's factory keys), and its skin is Pink. Record the pilot
        // (mw4hook-pilots.ini, so it survives a restart); when it is selected
        // (START / the roster list) it gets a real layout below, and its
        // camouflage when its first 'Mech is created (camo.cpp). Applying the
        // layout here, while the pilot is being created, hangs the game.
        if (pilot[0]) {
            QueueNewPilot(pilot);
            Log("controls: new pilot '%s' created\n", pilot);
        }
    }
    if (cmd == kShellRenamePilot && result >= 0) {
        // Roster > Update: the pilot may have a new name, and the
        // Camouflage list sets its default for 'Mechs it gets from now on.
        if (pilot[0] && renamed[0]) {
            RenamePilotRecords(pilot, renamed);
            QueueUpdatedPilotCamo(renamed);
        }
    }
    if (cmd == kShellSelectPilot) {
        SetCurrentPilot(pilot);
        if (pilot[0] && TakeNewPilotControls(pilot)) {
            // As DEFAULT + OK in Options > Controls: MW4's layout, or with
            // [controls] mw5=1 the MW5 layout with the mouse on the torso;
            // then save the pilot's options.
            int set_default[1] = {100};
            g_shell_callback(a1, a2, set_default);
            ApplyMw5Layout(g_shell_callback, a1, a2, false);
            int save[1] = {kShellSaveOptions};
            Hook_ShellCallback(a1, a2, save);
            Log("controls: new pilot '%s': %s layout applied and saved\n", pilot,
                GetConfig().controls_mw5 ? "MW5" : "MW4");
        }
    }
    return result;
}

// The MechLab extracts the preview's angles from its current transform
// every update. Keep that orientation and change only the automatic yaw.
float __fastcall PreviewYaw(const float* angles) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point previous;
    const auto now = Clock::now();
    const double dt = std::chrono::duration<double>(now - previous).count();
    previous = now;
    // Don't catch up on time spent outside the bay or loading a chassis.
    if (dt > 0.5) {
        return angles[0];
    }
    const auto& config = GetConfig();
    if (config.debug_automation) {
        static Clock::time_point last_log;
        static unsigned updates = 0;
        ++updates;
        if (now - last_log >= std::chrono::seconds(1)) {
            Log("mechlab: preview %.6f s yaw %.6f rad (%u updates)\n",
                std::chrono::duration<double>(now.time_since_epoch()).count(), angles[0], updates);
            last_log = now;
            updates = 0;
        }
    }
    constexpr double turn = 6.283185307179586;
    return static_cast<float>(angles[0] + dt * turn / config.mechlab_rotation_seconds);
}

void PatchPreviewRotation() {
    const UINT seconds = GetConfig().mechlab_rotation_seconds;
    if (!seconds) {
        return;
    }
    // 3.1c MechLab update, between matrix extraction and angle normalization.
    // Replace fld [esp+0Ch] / fadd [0.02f] with lea ecx,[esp+0Ch] / call / nop.
    // The original fstp consumes the result in ST(0). No shared constant changes.
    unsigned char* site = FindUnique("mechlab_preview_yaw",
        "D9 44 24 0C D8 05 D8 67 78 00 8D 4C 24 0C D9 5C 24 0C "
        "E8 8A 9D E0 FF 8D 44 24 0C 8D 4C 24 18 50 E8 2C 97 E0 FF");
    if (!site) {
        return;
    }
    unsigned char code[] = {0x8D, 0x4C, 0x24, 0x0C, 0xE8, 0, 0, 0, 0, 0x90};
    const LONG rel = static_cast<LONG>(reinterpret_cast<unsigned char*>(&PreviewYaw) - (site + 9));
    memcpy(code + 5, &rel, sizeof(rel));
    Log("mechlab: preview rotation %u seconds per turn (%s)\n", seconds,
        WriteCode(site, code, sizeof(code)) ? "ok" : "failed");
}

void Patch16BitFallbacks() {
    static const unsigned char k32[4] = {0x20, 0, 0, 0};
    unsigned char* renderer = FindUnique(
        "bpp16_renderer",
        "7D 08 39 1D ?? ?? ?? ?? 75 0A C7 05 ?? ?? ?? ?? 10 00 00 00 8B 15");
    if (renderer) {
        WriteCode(renderer + 16, k32, 4);
    }
    unsigned char* fallback = FindUnique(
        "bpp16_fallback", "53 53 6A 10 51 52 50 C7 05 ?? ?? ?? ?? 10 00 00 00 C6 05");
    if (fallback) {
        static const unsigned char push32 = 0x20;
        WriteCode(fallback + 3, &push32, 1);
        WriteCode(fallback + 13, k32, 4);
    }
    Log("display: 16-bit fallbacks raised to 32-bit (%s/%s)\n",
        renderer ? "ok" : "missing", fallback ? "ok" : "missing");
}

// Texture memory test. GameOS' hardware device setup (0x00710790) rejects a
// card whose local + AGP video memory is below the game's minimum (0x1400
// KB, set at 0x0040B3BC) and the game then runs its software renderer and
// shows "Hardware Error":
//   mov ecx,[minimum]; cmp ecx,ebx; je skip; shl ecx,0Ah; cmp eax,ecx;
//   jb <reject>
// The total is a 32-bit byte count of DirectDraw's figures (+ doubled with
// VideoCard.txt AllowLowMemoryCard), which current cards report in
// gigabytes, so it can wrap below the minimum. Every current card has far
// more than 5 MB; the jb is removed.
void SkipTextureMemoryTest() {
    unsigned char* site = FindUnique(
        "texture_memory_test", "8B 0D ?? ?? ?? ?? 3B CB 74 0B C1 E1 0A 3B C1 0F 82");
    bool ok = false;
    if (site) {
        static const unsigned char kNops[6] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
        ok = WriteCode(site + 15, kNops, sizeof(kNops));
    }
    Log("display: texture memory minimum %s\n",
        ok ? "skipped" : (site ? "patch FAILED" : "not found"));
}

// Device caps test. After the memory test the hardware setup rejects the
// card unless the VideoCard.txt LowEndCard flag is clear and the device's
// triangle caps (GetCaps into the D3DDEVICEDESC7 at 0x01242078, dpcTriCaps
// at +0x3C) have CULLNONE, SRCALPHA / INVSRCALPHA blending, perspective
// textures, NEAREST filtering, MODULATE in the DX5-era dwTextureBlendCaps
// and WRAP addressing (0x007111CF..0x0071123F). Every GPU of the last 25
// years does all of that, but a current driver does not have to advertise
// the legacy bits; an RTX 5080 got the Hardware Error with the device
// created (#35). The hook logs the caps and accepts the device:
//   test dh,8; jne <reject>   ->   jmp CapsAccepted (logs, then success)
const DWORD* g_device_desc = nullptr;  // the D3DDEVICEDESC7 (0x01242078)
void* g_caps_success = nullptr;        // call 0x007432A0; mov al,1; ... ret 8

void __cdecl LogDeviceCaps() {
    static int logged = 0;
    if (logged >= 4 || !g_device_desc) {
        return;
    }
    ++logged;
    const DWORD* tri = g_device_desc + 0x3C / 4;  // D3DPRIMCAPS: dwSize, dwMiscCaps, ...
    struct Check {
        const char* name;
        int field;  // dword index in D3DPRIMCAPS
        DWORD bit;
    };
    static const Check kChecks[] = {
        {"MiscCaps CULLNONE", 1, 0x10},          {"SrcBlendCaps SRCALPHA", 4, 0x10},
        {"DestBlendCaps INVSRCALPHA", 5, 0x20}, {"TextureCaps PERSPECTIVE", 8, 0x1},
        {"TextureFilterCaps NEAREST", 9, 0x1},  {"TextureBlendCaps MODULATE", 10, 0x2},
        {"TextureAddressCaps WRAP", 11, 0x1},
    };
    char missing[256] = {};
    for (const Check& c : kChecks) {
        if (!(tri[c.field] & c.bit)) {
            if (missing[0]) {
                strcat_s(missing, ", ");
            }
            strcat_s(missing, c.name);
        }
    }
    Log("renderer: hardware device caps: dev 0x%08lX misc 0x%08lX src 0x%08lX dest 0x%08lX tex "
        "0x%08lX filter 0x%08lX blend 0x%08lX address 0x%08lX%s%s\n",
        g_device_desc[0], tri[1], tri[4], tri[5], tri[8], tri[9], tri[10], tri[11],
        missing[0] ? "; the game would reject it for missing " : "; all the game checks",
        missing);
}

__declspec(naked) void CapsAccepted() {
    __asm {
        pushad
        pushfd
        call LogDeviceCaps
        popfd
        popad
        jmp dword ptr [g_caps_success]
    }
}

void AcceptDeviceCaps() {
    unsigned char* site = FindUnique(
        "device_caps_test",
        "F6 C6 08 75 7D 39 1D ?? ?? ?? ?? 74 0C A1 ?? ?? ?? ?? 83 E0 02 84 C0 75");
    // The success path, 0x72 bytes on: call rel32; pop edi; pop esi; mov al,1
    static const unsigned char kSuccess[] = {0x5F, 0x5E, 0xB0, 0x01};
    bool ok = false;
    if (site && site[0x72] == 0xE8 && memcmp(site + 0x77, kSuccess, sizeof(kSuccess)) == 0) {
        // The caps block: mov ecx,[0x012420D8] (the NEAREST check) at +0x19.
        const DWORD nearest = *reinterpret_cast<const DWORD*>(site + 0x1B);
        if (site[0x19] == 0x8B && site[0x1A] == 0x0D && nearest == 0x012420D8) {
            g_device_desc = reinterpret_cast<const DWORD*>(0x01242078);
            g_caps_success = site + 0x72;
            unsigned char code[5] = {0xE9};
            const int rel = static_cast<int>(reinterpret_cast<unsigned char*>(&CapsAccepted) -
                                             (site + 5));
            memcpy(code + 1, &rel, 4);
            ok = WriteCode(site, code, sizeof(code));  // test dh,8 (3) + jne rel8 (2)
        }
    }
    Log("display: device caps test %s\n",
        ok ? "logged and accepted" : (site ? "patch FAILED (bytes differ)" : "not found"));
}

// Renderer choice (diagnostics for the "Hardware Error" dialog). GameOS'
// renderer setup (3.1c 0x00711620, cdecl, no arguments) tries the hardware
// Direct3D device when the renderer option is 0, at least one enumerated
// device has hardware rasterization (D3DDEVCAPS_HWRASTERIZATION, checked
// by the IDirect3D7::EnumDevices callback 0x0073C710) and the mode is
// windowed or 16/32-bit; otherwise, or when the hardware device cannot be
// made, it falls back to the software renderer (3). Its device setup
// (0x00710790) sets the "hardware" flag 0x012423A4 only for the hardware
// renderer, and the startup check after it (0x0040AC4E,
// gos_GetMachineInformation 0x33) shows "Your current hardware or driver
// setup is not compatible with MechWarrior 4" when the flag is 0. The hook
// logs the inputs to that choice and the result after every setup.
using InitRenderer_t = int(__cdecl*)();
InitRenderer_t g_init_renderer = nullptr;  // trampoline
const DWORD* g_renderer_option = nullptr;  // options.ini renderer
const DWORD* g_hw_devices = nullptr;       // devices with hardware rasterization
const BYTE* g_renderer_fullscreen = nullptr;
const DWORD* g_renderer_bpp = nullptr;

int __cdecl Hook_InitRenderer() {
    const int result = g_init_renderer();
    static int logged = 0;
    if (logged >= 8) {
        return result;
    }
    ++logged;
    const DWORD hardware = *reinterpret_cast<const DWORD*>(0x012423A4);
    const DWORD devices = g_hw_devices[1];
    const DWORD selected = g_renderer_option[-1];
    Log("renderer: option %lu, %lu device(s), %lu with hardware 3D, selected %ld, %s, %lu-bit "
        "-> %s\n",
        *g_renderer_option, devices, *g_hw_devices, static_cast<long>(selected),
        *g_renderer_fullscreen ? "fullscreen" : "windowed", *g_renderer_bpp,
        hardware ? "hardware Direct3D"
                 : "software renderer (the game reports a Hardware Error)");
    // Device records: g_hw_devices + 0x10, 0x11D8 bytes each; the
    // D3DDEVICEDESC7 copy (dwDevCaps first) at +0x5BC.
    const unsigned char* records = reinterpret_cast<const unsigned char*>(g_hw_devices) + 0x10;
    for (DWORD i = 0; i < devices && i < 8; ++i) {
        const unsigned char* record = records + i * 0x11D8;
        if (IsBadReadPtr(record, 0x5C0)) {
            break;
        }
        const DWORD caps = *reinterpret_cast<const DWORD*>(record + 0x5BC);
        // The first readable name in the record (the DirectDraw description).
        char name[64] = {};
        for (int o = 0x10; o < 0x5BC && !name[0]; ++o) {
            int n = 0;
            while (o + n < 0x5BC && record[o + n] >= 0x20 && record[o + n] < 0x7F && n < 63) {
                ++n;
            }
            if (n >= 6 && record[o + n] == 0) {
                memcpy(name, record + o, n);
            }
            o += n;
        }
        Log("renderer:   device %lu \"%s\" devcaps 0x%08lX%s\n", i, name, caps,
            (caps & 0x80000) ? " (hardware rasterization)" : " (no hardware rasterization)");
    }
    return result;
}

void InstallRendererTrace() {
    // push ebp; mov ebp,esp; sub esp,30h; mov eax,[renderer]; push ebx;
    // xor ebx,ebx; push esi; cmp eax,ebx; jne +30h; cmp [hw devices],ebx;
    // je; mov cl,[fullscreen]; cmp cl,bl; jne; mov eax,[bpp]
    unsigned char* init = FindUnique(
        "renderer_init",
        "55 8B EC 83 EC 30 A1 ?? ?? ?? ?? 53 33 DB 56 3B C3 75 30 39 1D ?? ?? ?? ?? 74 28 8A "
        "0D ?? ?? ?? ?? 3A CB 75 0F A1");
    if (!init) {
        return;
    }
    auto addr = [](unsigned char* p) { return *reinterpret_cast<DWORD*>(p); };
    g_renderer_option = reinterpret_cast<const DWORD*>(addr(init + 7));
    g_hw_devices = reinterpret_cast<const DWORD*>(addr(init + 0x15));
    g_renderer_fullscreen = reinterpret_cast<const BYTE*>(addr(init + 0x1D));
    g_renderer_bpp = reinterpret_cast<const DWORD*>(addr(init + 0x26));
    // push ebp; mov ebp,esp; sub esp,30h (6 bytes) is position independent.
    InstallDetour(init, 6, reinterpret_cast<void*>(&Hook_InitRenderer),
                  reinterpret_cast<void**>(&g_init_renderer));
    Log("display: renderer trace %s\n", g_init_renderer ? "ok" : "failed");
}

}  // namespace

void FlushDeferredMechLabClear() {
    const LONG tid = static_cast<LONG>(GetCurrentThreadId());
    if (InterlockedCompareExchange(&g_pending_mechlab_thread, 0, tid) != tid) {
        return;
    }
    if (GetConfig().debug_script_diag) {
        Log("scriptdiag: deferred ClearMechLabScreen running\n");
    }
    g_clear_mechlab();
}

INIT_ONCE g_display_init_once = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK DisplayInitOnce(PINIT_ONCE, PVOID, PVOID*) {
    OptionsPath();
    if (!g_options_path[0]) {
        return TRUE;
    }
    wchar_t value[32] = {};
    GetPrivateProfileStringW(L"graphics options", L"windowed", L"true", value, 32,
                             g_options_path);
    g_windowed = !(_wcsicmp(value, L"false") == 0 || wcscmp(value, L"0") == 0);
    int w = static_cast<int>(GetPrivateProfileIntW(L"graphics options", L"screenwidth",
                                                   1024, g_options_path));
    int h = static_cast<int>(GetPrivateProfileIntW(L"graphics options", L"screenheight",
                                                   768, g_options_path));
    if (SaneSize(w, h)) {
        PlayableSize(&w, &h);  // saved on the next OK in Options
        g_sel_width = w;
        g_sel_height = h;
    }
    Log("display: windowed=%d selected=%dx%d\n", g_windowed ? 1 : 0, g_sel_width,
        g_sel_height);
    return TRUE;
}

void DisplayInit() {
    InitOnceExecuteOnce(&g_display_init_once, DisplayInitOnce, nullptr, nullptr);
}

bool DesiredWindowed() {
    DisplayInit();
    return g_windowed;
}

int ShellMode() {
    if (!g_set_screen_mode) {
        return -1;  // display hooks not active: unknown
    }
    return g_req_width == 800 && g_req_height == 600 ? 1 : 0;
}

void SelectedSize(int* width, int* height) {
    DisplayInit();
    *width = g_sel_width;
    *height = g_sel_height;
}

bool GameFullscreen() { return g_fullscreen && *g_fullscreen != 0; }

void SetWindowedMode(bool windowed) {
    DisplayInit();
    if (windowed == g_windowed) {
        return;
    }
    g_windowed = windowed;
    Log("display: windowed -> %d (%s)\n", windowed ? 1 : 0,
        windowed ? "framed window" : "borderless fullscreen");
    PersistWindowed();
    ApplyWindowLayout();
}

// Installs the display hooks once the unpacked code is present. Returns true
// when done (successfully or not) so the caller stops retrying.
bool InstallDisplayHooks() {
    if (g_installed) {
        return true;
    }
    unsigned char* ssm = FindUnique(
        "gos_SetScreenMode",
        "8B 4C 24 04 A1 ?? ?? ?? ?? 8B 54 24 20 53 55 8B 6C 24 14 56 8B 74 24 3C "
        "57 8B 7C 24 18 3B C8 8B 44 24 28");
    if (!ssm) {
        return false;  // not unpacked yet; retry
    }
    g_installed = true;
    unsigned char* handler = FindUnique(
        "mode_handler",
        "A0 ?? ?? ?? ?? 84 C0 74 0C A0 ?? ?? ?? ?? 84 C0 75 03 32 C0 C3 A1 ?? ?? ?? ?? 50 FF 15");
    unsigned char* sel = FindUnique("selected_res_switch",
                                    "8B 46 30 83 F8 1C 0F 87 ?? ?? ?? ?? FF 24 85 ?? ?? ?? ??");
    unsigned char* table = FindUnique(
        "resolution_table", "BF ?? ?? ?? ?? 8B F1 2B F9 2B F3 89 44 24 14 BD ?? ?? ?? ??");
    unsigned char* callback = FindUnique("shell_callback",
                                         "8B 44 24 0C 8B 08 41 81 F9 E8 00 00 00 0F 87");
    if (!handler) {
        Log("display: mode handler not found; display hooks disabled\n");
        return true;
    }

    auto addr = [](unsigned char* p) { return *reinterpret_cast<DWORD*>(p); };
    g_bpp = reinterpret_cast<DWORD*>(addr(ssm + 0x2F));
    g_device = reinterpret_cast<DWORD*>(addr(ssm + 0x43));
    g_arg5 = reinterpret_cast<BYTE*>(addr(ssm + 0x4F));
    g_arg6 = reinterpret_cast<BYTE*>(addr(ssm + 0x57));
    g_arg7 = reinterpret_cast<BYTE*>(addr(ssm + 0x63));
    g_fullscreen = reinterpret_cast<BYTE*>(addr(handler + 1));

    if (sel) {
        // First case: C7 05 <width global> <w> C7 05 <height global> <h>
        auto* cases = reinterpret_cast<DWORD*>(addr(sel + 0x0F));
        auto* first = reinterpret_cast<unsigned char*>(cases[0]);
        if (first[0] == 0xC7 && first[1] == 0x05 && first[10] == 0xC7 && first[11] == 0x05) {
            g_mission_width = reinterpret_cast<DWORD*>(addr(first + 2));
            g_mission_height = reinterpret_cast<DWORD*>(addr(first + 12));
        }
    }
    if (table) {
        auto* entries = reinterpret_cast<const DWORD*>(addr(table + 0x10));
        bool ok = true;
        for (int i = 0; i < kResolutionCount; ++i) {
            ok = ok && SaneSize(static_cast<int>(entries[i * 2]),
                                static_cast<int>(entries[i * 2 + 1]));
        }
        g_resolutions = ok ? entries : nullptr;
    }
    Log("display: globals bpp=%p fullscreen=%p mission=%p/%p table=%p\n", g_bpp,
        g_fullscreen, g_mission_width, g_mission_height, g_resolutions);

    SyncGameSelectedSize();
    PatchPreviewRotation();
    Patch16BitFallbacks();
    SkipTextureMemoryTest();
    AcceptDeviceCaps();
    InstallRendererTrace();

    if (unsigned char* hud = FindUnique(
            "hud_number_index", "55 8B EC 56 8B 75 08 83 FE F8 0F 85")) {
        g_screen_height = reinterpret_cast<volatile DWORD*>(0x124066C);
        g_hud_height_fix =
            InstallDetour(hud, 7, reinterpret_cast<void*>(&Hook_HudNumberIndex),
                          reinterpret_cast<void**>(&g_hud_index)) != nullptr;
    }
    Log("display: HUD height fallback %s\n", g_hud_height_fix ? "ok" : "failed");

    InstallDetour(ssm, 9, reinterpret_cast<void*>(&Hook_SetScreenMode),
                  reinterpret_cast<void**>(&g_set_screen_mode));
    if (callback) {
        if (GetConfig().checkbox_enabled) {
            g_clear_mechlab = reinterpret_cast<ClearMechLab_t>(FindUnique(
                "ShellClearMechLabScreen",
                "8B 0D ?? ?? ?? ?? 85 C9 0F 84 9C 00 00 00 A1 ?? ?? ?? ?? "
                "8B 15 ?? ?? ?? ?? 53 56 8B 00 33 C2 8B 50 14 8B F2"));
        }
        InstallDetour(callback, 6, reinterpret_cast<void*>(&Hook_ShellCallback),
                      reinterpret_cast<void**>(&g_shell_callback));
    }
    Log("display: hooks %s / %s\n", g_set_screen_mode ? "ok" : "failed",
        g_shell_callback ? "ok" : "failed");
    return true;
}

}  // namespace mw4hook

// For the ddraw proxy: 1 while the game shows its 800x600 shell (frontend,
// loading screens, in-mission options overlay), 0 in a mission, -1 unknown.
extern "C" int WINAPI Mw4ShellMode() { return mw4hook::ShellMode(); }
