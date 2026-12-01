// Campaign co-op (#16): the Co-op Campaign screen's callbacks.
//
// Development only: [debug] coop_ui=1 adds "Co-op Campaign" to the Main Menu
// (shellscript.cpp). Two screens, new script files in
// Content\MercsShellScripts, run in the shell's unused screen slots:
//   MW4Coop.script       MODEM_SCREEN   host or join
//   MW4CoopLobby.script  DIRECT_SCREEN  the players, Ready, Enter Campaign
// They talk to the hook through Shell_CallbackHandler commands the game does
// not use (900..):
//
//   900 CoopGetInfo(string info[3], int role, int hosts)
//       info[0] own pilot, info[1] own campaign (newest save), info[2] status
//       role 0 none, 1 hosting, 2 joined; hosts = hosts in the Join list
//   901 CoopGetHosts(string name[6], string detail[6], int count)
//   902 CoopHost()
//   903 CoopJoin(int row)       a row of the last CoopGetHosts list
//   904 CoopLeave()
//   905 CoopGetLobby(string name[8], string detail[8], int count, int role,
//                    int go, string info[2])
//       role 0 none (session ended), 1 host, 2 joiner; go 1: a joiner
//       follows the host into the campaign (the host went on and the host's
//       save is stored); info[0] the campaign, info[1] the status
//   906 CoopSetReady(int ready)   joiner
//   907 CoopEnterCampaign()       host: joiners follow
//
// The co-op launch: the campaign's Launch (preMission.script) and the game's
// own network screens get small in-memory additions (shellscript.cpp) that
// do what their buttons do while a co-op launch is under way:
//   908 CoopLaunch() -> 1        host's Launch: arm the launch, tell the
//                                joiners; the screen then starts the network
//                                screens instead of the single-player game
//   909 CoopFollow() -> 1        Shell.script watcher, joiner: once, when the
//                                host launched (start the network screens)
//   910 CoopNetRole(int role)    1 host / 2 joiner while a launch is under way
//   911 CoopIsHostGame(name, address) -> 1   browser row is the host's game
//   912 CoopLobbyGo() -> 1       lobby: host - every joiner is in and ready;
//                                joiner - always (it readies at once)
//   913 CoopGameName(string name[1])  host settings: the game's name
//   914 CoopIsJoiner() -> 1      a joiner's Launch explains that the host launches
//   915 CoopLaunchStatus(string status[2])  MW4CoopWait.script's lines
//   916 CoopCancelLaunch()       its Cancel
//
// Strings are written into the script's own buffers, never past the length
// the script gave them (the script fills them with spaces first).
#include "hook.h"

#include <cstdio>
#include <cstring>

namespace mw4hook {
namespace {

constexpr int kCoopGetInfo = 900;
constexpr int kCoopGetHosts = 901;
constexpr int kCoopHost = 902;
constexpr int kCoopJoin = 903;
constexpr int kCoopLeave = 904;
constexpr int kCoopGetLobby = 905;
constexpr int kCoopSetReady = 906;
constexpr int kCoopEnterCampaign = 907;
constexpr int kCoopLaunch = 908;
constexpr int kCoopFollow = 909;
constexpr int kCoopNetRole = 910;
constexpr int kCoopIsHostGame = 911;
constexpr int kCoopLobbyGo = 912;
constexpr int kCoopGameName = 913;
constexpr int kCoopIsJoiner = 914;  // -> 1: this game joined a co-op session (its Launch waits)
constexpr int kCoopLaunchStatus = 915;  // (string status[2]): the launch overlay's lines
constexpr int kCoopCancelLaunch = 916;  // the overlay's Cancel
constexpr int kCoopJoinRetry = 917;     // (int n): the browser retries a failed join (log)
constexpr int kCoopTakeNotice = 918;    // (string text[2]) -> 1: a notice for the overlay
constexpr int kCoopNoticePending = 919;  // -> 1: Shell.script's watcher opens the overlay
constexpr int kLobbyRows = 8;
constexpr int kRows = 6;

CoopHostView g_rows[kRows] = {};  // the list the screen shows
int g_row_count = 0;

// An int argument: a script variable arrives as a pointer to it, a constant
// as its value.
int* IntRef(int arg) {
    if (arg > 0x10000 && !IsBadWritePtr(reinterpret_cast<void*>(arg), sizeof(int))) {
        return reinterpret_cast<int*>(arg);
    }
    return nullptr;
}

// A script string argument: the characters, or a pointer to them.
const char* ScriptText(int arg) {
    auto ok = [](const char* p) {
        if (!p || IsBadReadPtr(p, 1)) {
            return false;
        }
        for (int i = 0; i < 128; ++i) {
            if (IsBadReadPtr(p + i, 1)) {
                return false;
            }
            if (!p[i]) {
                return true;
            }
        }
        return false;
    };
    const char* direct = reinterpret_cast<const char*>(arg);
    if (arg > 0x10000 && ok(direct) && static_cast<unsigned char>(direct[0]) >= 0x20) {
        return direct;
    }
    if (arg > 0x10000 && !IsBadReadPtr(direct, 4)) {
        const char* indirect = *reinterpret_cast<const char* const*>(direct);
        if (ok(indirect)) {
            return indirect;
        }
    }
    return nullptr;
}

// Element i of a script string array (an array of char pointers).
const char* ArrayText(int arg, int i) {
    char* const* items = reinterpret_cast<char* const*>(arg);
    if (!items || IsBadReadPtr(items + i, sizeof(char*))) {
        return nullptr;
    }
    const char* p = items[i];
    if (!p || IsBadReadPtr(p, 1)) {
        return nullptr;
    }
    for (int k = 0; k < 128; ++k) {
        if (IsBadReadPtr(p + k, 1)) {
            return nullptr;
        }
        if (!p[k]) {
            return p;
        }
    }
    return nullptr;
}

int IntValue(int arg) {
    const int* p = IntRef(arg);
    return p ? *p : arg;
}

// Writes text into element i of a script string array, within its length.
void PutString(int arg, int i, const char* text) {
    char** items = reinterpret_cast<char**>(arg);
    if (!items || IsBadReadPtr(items + i, sizeof(char*))) {
        return;
    }
    char* buffer = items[i];
    if (!buffer || IsBadReadPtr(buffer, 1)) {
        return;
    }
    const size_t room = strnlen(buffer, 256);
    if (!room || IsBadWritePtr(buffer, room + 1)) {
        return;
    }
    // Padded with spaces to the full length, so the buffer keeps its room
    // for the next refresh (the text is drawn left-aligned).
    const size_t n = strnlen(text, room);
    memcpy(buffer, text, n);
    memset(buffer + n, ' ', room - n);
    buffer[room] = '\0';
}

// The pilot's campaign as the Campaign button would resume it: the newest
// save's name.
void CampaignTitle(char* out, size_t cch) {
    out[0] = '\0';
    const char* pilot = CurrentPilotName();
    if (!pilot[0]) {
        return;
    }
    char pattern[MAX_PATH];
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    if (char* slash = strrchr(exe, '\\')) {
        slash[1] = '\0';
    }
    sprintf_s(pattern, "%sRESOURCE\\Pilots\\%s\\Games\\*.mw4", exe, pilot);
    WIN32_FIND_DATAA fd;
    HANDLE find = FindFirstFileA(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    FILETIME best = {};
    bool any = false;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            (!any || CompareFileTime(&fd.ftLastWriteTime, &best) > 0)) {
            best = fd.ftLastWriteTime;
            strncpy_s(out, cch, fd.cFileName, _TRUNCATE);
            any = true;
        }
    } while (FindNextFileA(find, &fd));
    FindClose(find);
    if (char* dot = strrchr(out, '.')) {
        *dot = '\0';
    }
}

void RefreshRows() {
    g_row_count = CoopShareListHosts(g_rows, kRows);
}

}  // namespace

// Returns the callback's result, or -1 when the command is not a co-op one.
int CoopShellCommand(int* args) {
    const int cmd = args ? args[0] : -1;
    if (cmd < 900 || cmd > 949) {
        return -1;
    }
    __try {
        switch (cmd) {
        case kCoopGetInfo: {
            const char* pilot = CurrentPilotName();
            char title[96];
            CampaignTitle(title, sizeof(title));
            char status[128] = "";
            const int role = CoopShareRole();
            if (role == 1) {
                sprintf_s(status, "Hosting %s's campaign - waiting for players", pilot);
            } else if (role == 2) {
                const unsigned long pid = CoopShareJoinedPid();
                const char* host = "the host";
                for (int i = 0; i < g_row_count; ++i) {
                    if (g_rows[i].pid == pid) {
                        host = g_rows[i].pilot;
                    }
                }
                sprintf_s(status, "Joined %s's campaign", host);
            }
            RefreshRows();
            PutString(args[1], 0, pilot[0] ? pilot : "-");
            PutString(args[1], 1, title[0] ? title : "No campaign yet");
            PutString(args[1], 2, status);
            if (int* p = IntRef(args[2])) {
                *p = role;
            }
            if (int* p = IntRef(args[3])) {
                *p = g_row_count;
            }
            return 1;
        }
        case kCoopGetHosts: {
            for (int i = 0; i < kRows; ++i) {
                char detail[160] = "";
                if (i < g_row_count) {
                    sprintf_s(detail, "%s  (%s)", g_rows[i].title, g_rows[i].ip);
                }
                PutString(args[1], i, i < g_row_count ? g_rows[i].pilot : "");
                PutString(args[2], i, detail);
            }
            if (int* p = IntRef(args[3])) {
                *p = g_row_count;
            }
            return 1;
        }
        case kCoopHost:
            CoopShareHost();
            return 1;
        case kCoopJoin: {
            const int row = IntValue(args[1]);
            if (row < 0 || row >= g_row_count) {
                Log("coop ui: join row %d not in the list (%d rows)\n", row, g_row_count);
                return 0;
            }
            Log("coop ui: join %s (%s, pid %lu)\n", g_rows[row].pilot, g_rows[row].ip,
                g_rows[row].pid);
            return CoopShareJoin(g_rows[row].pid) ? 1 : 0;
        }
        case kCoopLeave:
            CoopShareLeave();
            return 1;
        case kCoopGetLobby: {
            CoopPlayerView players[kLobbyRows];
            CoopLobbyState st = {};
            const int n = CoopShareLobby(players, kLobbyRows, &st);
            for (int i = 0; i < kLobbyRows; ++i) {
                char name[96] = "";
                char detail[96] = "";
                if (i < n) {
                    sprintf_s(name, "%s%s", players[i].pilot, players[i].host ? "  (host)" : "");
                    if (players[i].host) {
                        strcpy_s(detail, "Lance Commander");
                    } else {
                        sprintf_s(detail, "Lancemate %d - %s", i,
                                  players[i].ready ? "READY" : "not ready");
                    }
                }
                PutString(args[1], i, name);
                PutString(args[2], i, detail);
            }
            char title[160];
            char status[160];
            if (st.role == 1) {
                char campaign[96];
                CampaignTitle(campaign, sizeof(campaign));
                sprintf_s(title, "%s's campaign: %s", st.host, campaign[0] ? campaign : "-");
                int waiting = 0;
                for (int i = 1; i < n; ++i) {
                    waiting += players[i].ready ? 0 : 1;
                }
                if (n <= 1) {
                    strcpy_s(status, "Waiting for players to join...");
                } else if (waiting) {
                    sprintf_s(status, "%d player%s not ready yet", waiting, waiting == 1 ? "" : "s");
                } else {
                    strcpy_s(status, "Everyone is ready");
                }
            } else if (st.role == 2) {
                sprintf_s(title, "%s's campaign", st.host[0] ? st.host : "the host");
                if (!st.connected) {
                    strcpy_s(status, "Connecting to the host...");
                } else if (st.host_campaign && !st.save_stored) {
                    strcpy_s(status, "The host is in the campaign - receiving the save...");
                } else if (st.host_campaign) {
                    strcpy_s(status, "Following the host into the campaign...");
                } else {
                    strcpy_s(status, "Waiting for the host to enter the campaign");
                }
            } else {
                strcpy_s(title, "Co-op session ended");
                strcpy_s(status, st.lost[0] ? st.lost : "You left the co-op session.");
            }
            if (int* p = IntRef(args[3])) {
                *p = n;
            }
            if (int* p = IntRef(args[4])) {
                *p = st.role;
            }
            if (int* p = IntRef(args[5])) {
                *p = st.role == 2 && st.connected && st.host_campaign && st.save_stored ? 1 : 0;
            }
            PutString(args[6], 0, title);
            PutString(args[6], 1, status);
            return 1;
        }
        case kCoopSetReady:
            CoopShareSetReady(IntValue(args[1]) != 0);
            return 1;
        case kCoopEnterCampaign:
            CoopShareEnterCampaign();
            return 1;
        case kCoopLaunch: {
            if (CoopShareRole() != 1 || CoopShareJoinerCount() == 0) {
                return 0;  // not hosting, or nobody joined: a normal launch
            }
            // The campaign's selected mission (shell+0x40970, a game string
            // whose first field is the text).
            const unsigned char* shell = *reinterpret_cast<unsigned char**>(0x0103D850);
            const char* name =
                shell ? *reinterpret_cast<const char* const*>(shell + 0x40970) : nullptr;
            if (!name || IsBadReadPtr(name, 1)) {
                Log("coop ui: launch: no campaign mission selected\n");
                return 0;
            }
            CoopSetCampaignMission(name);
            return CoopShareLaunch() ? 1 : 0;
        }
        case kCoopFollow:
            if (CoopShareTakeFollow()) {
                Log("coop ui: following the host's launch into the network screens\n");
                return 1;
            }
            return 0;
        case kCoopNetRole: {
            // 0 also once the mission runs (the game loop at 0x01240974 is the
            // mission's, 0x0052EBA0): the launch overlay then ends itself
            // instead of staying on screen in the mission.
            const bool in_mission = *reinterpret_cast<const uintptr_t*>(0x01240974) == 0x0052EBA0;
            const int role = CoopShareLaunchActive() && !in_mission ? CoopShareRole() : 0;
            if (int* p = IntRef(args[1])) {
                *p = role;
            }
            static int last = -1;
            if (role != last) {
                last = role;
                Log("coop ui: network screens see co-op role %d\n", role);
            }
            return role;
        }
        case kCoopIsHostGame: {
            // A string array: [0] the game's name, [1] its address.
            const char* name = ArrayText(args[1], 0);
            const char* address = ArrayText(args[1], 1);
            const bool yes = CoopShareIsHostGame(name, address);
            static int logged = 0;
            if (logged < 20) {
                ++logged;
                Log("coop ui: browser game \"%s\" at \"%s\": %s\n", name ? name : "?",
                    address ? address : "?", yes ? "the co-op host" : "other");
            }
            return yes ? 1 : 0;
        }
        case kCoopIsJoiner:
            return CoopShareRole() == 2 ? 1 : 0;
        case kCoopLaunchStatus: {
            // The overlay's two lines (MW4CoopWait.script).
            CoopPlayerView players[kLobbyRows];
            CoopLobbyState st = {};
            CoopShareLobby(players, kLobbyRows, &st);
            char line1[128] = "";
            char line2[160] = "";
            if (st.role == 1) {
                const int want = CoopShareJoinerCount();
                const int ready = CoopReadyJoiners();
                if (want > 0 && ready >= want) {
                    strcpy_s(line1, "Starting the mission...");
                } else {
                    sprintf_s(line1, "Waiting for %d of %d player%s to connect", want - ready,
                              want, want == 1 ? "" : "s");
                }
                strcpy_s(line2, "Your lancemates' games are joining yours on the network.");
            } else {
                sprintf_s(line1, "Joining %s's mission...", st.host[0] ? st.host : "the host");
                strcpy_s(line2, "You fly a lancemate's 'Mech in the host's campaign mission.");
            }
            PutString(args[1], 0, line1);
            PutString(args[1], 1, line2);
            return 1;
        }
        case kCoopCancelLaunch:
            CoopShareCancelLaunch();
            return 1;
        case kCoopNoticePending:
            return CoopShareNoticePending() ? 1 : 0;
        case kCoopTakeNotice: {
            char line1[128];
            char line2[192];
            if (!CoopShareTakeNotice(line1, sizeof(line1), line2, sizeof(line2))) {
                return 0;
            }
            PutString(args[1], 0, line1);
            PutString(args[1], 1, line2);
            Log("coop ui: notice: %s\n", line1);
            return 1;
        }
        case kCoopJoinRetry:
            Log("coop ui: joining the host's game failed; retry %d\n", IntValue(args[1]));
            return 1;
        case kCoopGameName: {
            // The co-op game's name, "<host pilot> co-op" (at most 24, the
            // host screen's limit), written without padding.
            char name[25];
            sprintf_s(name, "%.17s co-op", CurrentPilotName());
            char** items = reinterpret_cast<char**>(args[1]);
            if (items && !IsBadReadPtr(items, sizeof(char*)) && items[0] &&
                !IsBadReadPtr(items[0], 1)) {
                const size_t room = strnlen(items[0], 256);
                if (room && !IsBadWritePtr(items[0], room + 1)) {
                    strncpy_s(items[0], room + 1, name, _TRUNCATE);
                }
            }
            Log("coop ui: co-op game name \"%s\"\n", name);
            return 1;
        }
        case kCoopLobbyGo: {
            if (!CoopShareLaunchActive()) {
                return 0;
            }
            if (CoopShareRole() == 2) {
                return 1;
            }
            const int want = CoopShareJoinerCount();
            const int ready = CoopReadyJoiners();
            static int last = -1;
            if (ready != last) {
                last = ready;
                Log("coop ui: lobby: %d of %d joiner(s) ready\n", ready, want);
            }
            // Every joiner of the session ready - or none left (they quit
            // during the launch): the host then plays with its AI lance.
            return ready >= want ? 1 : 0;
        }
        default:
            Log("coop ui: unknown command %d\n", cmd);
            return 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("coop ui: command %d failed\n", cmd);
        return 0;
    }
}

}  // namespace mw4hook
