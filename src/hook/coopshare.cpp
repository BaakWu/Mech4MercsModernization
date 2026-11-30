// Campaign co-op (#16): the host's campaign save, shared with joiners.
//
// Development only: [debug] coop_share=host | join, or [debug] coop_ui=1
// (the Co-op Campaign screen, coopui.cpp, starts hosting or joining).
//
// The host's campaign is its pilot's newest save (RESOURCE\Pilots\<pilot>\
// Games\*.mw4): the Campaign button resumes the newest save, and MechLab's
// Save and the other campaign writes go straight into that file. A save
// copied into another pilot's Games folder loads there unchanged (tested
// 2026-11-29), and being the newest file, the joiner's Campaign button opens
// it. So the joiner gets the host's company, 'Mechs and inventory in its
// MechLab by receiving that one file.
//
// Transport, on the LAN:
// - The host broadcasts a beacon every 2 s on UDP port kPort:
//     "MW4COOP2 <tcp port> <size> <fnv1a> <pid> <pilot>\t<save title>"
//   Every co-op game listens and keeps the hosts it heard in the last 6 s
//   (the Co-op Campaign screen's Join list).
//   and serves the file on TCP port kPort: one connection gets
//     "MW4COOPSAVE <size> <fnv1a> <pilot>\n" followed by the file.
// - A joiner listens for beacons. For a save it has not stored yet it
//   downloads the file from the beacon's sender, checks size and hash, and
//   writes it to its own pilot's Games folder as "Co-op <host pilot>.mw4"
//   (temporary file, then replace). A refused replace (the joiner's game has
//   that save open) is retried on the next beacon.
//
// The joiner's own changes are not sent back yet: a newer host save replaces
// the joiner's copy.
//
// The same UDP port carries the start and the end of a co-op mission:
// - "MW4COOPSTART <mission> <pid>" when the host starts one: a joiner with
//   the host's campaign loaded runs the campaign mission setup for it.
// - "MW4COOPEND <won 0/1> <end delay ms> <pid>" when the host's mission gets
//   its result. The host leaves the network session when its mission ends
//   (it stops like a single-player game and opens the campaign's
//   debriefing), which a joiner would see as a lost connection; the joiner
//   ends its own mission a little before the host's end delay runs out and
//   leaves the session first.
// Each is broadcast three times.
#include "hook.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace mw4hook {
namespace {

constexpr unsigned short kPort = 28779;
constexpr DWORD kBeaconMs = 2000;
constexpr size_t kMaxSave = 16 * 1024 * 1024;

bool g_started = false;
bool g_host_threads = false;      // the host's server and beacon threads run
volatile bool g_hosting = false;  // beacon on, saves served (Host, or coop_share=host)
volatile bool g_joining = false;  // take the chosen host's saves and notices
volatile unsigned long g_join_pid = 0;  // the chosen host (0: any, coop_share=join)

// Hosts heard on the LAN (under g_lock).
struct HostEntry {
    char pilot[64];
    char title[96];
    char ip[32];
    unsigned long pid;
    DWORD seen;
};
HostEntry g_hosts[8] = {};
// The last end notice a joiner received (game thread takes it).
volatile LONG g_end_pending = 0;  // 0 none, 1 lost, 2 won
volatile LONG g_end_delay_ms = 0;
volatile LONG g_end_tick = 0;
CRITICAL_SECTION g_lock;
// The mission the host last started (joiner).
char g_start_mission[64] = {};

void Broadcast(const char* msg, int n) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        return;
    }
    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(kPort);
    to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    for (int i = 0; i < 3; ++i) {
        sendto(s, msg, n, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
    }
    closesocket(s);
}

unsigned Fnv1a(const std::vector<unsigned char>& data) {
    unsigned h = 2166136261u;
    for (unsigned char c : data) {
        h = (h ^ c) * 16777619u;
    }
    return h;
}

std::wstring GameDir() {
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
    wchar_t* slash = len ? wcsrchr(path, L'\\') : nullptr;
    if (!slash) {
        return L"";
    }
    slash[1] = L'\0';
    return path;
}

std::wstring Widen(const char* s) {
    wchar_t out[128];
    MultiByteToWideChar(CP_ACP, 0, s, -1, out, 128);
    return out;
}

std::wstring GamesDir(const char* pilot) {
    return GameDir() + L"RESOURCE\\Pilots\\" + Widen(pilot) + L"\\Games\\";
}

bool ReadFileBytes(const std::wstring& path, std::vector<unsigned char>& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size;
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart <= kMaxSave;
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) &&
             got == out.size();
    }
    CloseHandle(f);
    return ok;
}

// The pilot's newest save, the one its Campaign button resumes.
bool NewestSave(const char* pilot, std::wstring& path) {
    const std::wstring dir = GamesDir(pilot);
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((dir + L"*.mw4").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) {
        return false;
    }
    FILETIME best = {};
    bool any = false;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            (!any || CompareFileTime(&fd.ftLastWriteTime, &best) > 0)) {
            best = fd.ftLastWriteTime;
            path = dir + fd.cFileName;
            any = true;
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return any;
}

// ---------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------
std::vector<unsigned char> g_save;  // the save being offered (under g_lock)
unsigned g_save_hash = 0;
char g_save_pilot[64] = {};

void Serve(SOCKET client) {
    std::vector<unsigned char> data;
    unsigned hash;
    char pilot[64];
    EnterCriticalSection(&g_lock);
    data = g_save;
    hash = g_save_hash;
    strcpy_s(pilot, g_save_pilot);
    LeaveCriticalSection(&g_lock);
    if (data.empty()) {
        closesocket(client);
        return;
    }
    char header[160];
    const int n = sprintf_s(header, "MW4COOPSAVE %u %08X %s\n",
                            static_cast<unsigned>(data.size()), hash, pilot);
    bool ok = send(client, header, n, 0) == n;
    for (size_t off = 0; ok && off < data.size();) {
        const size_t left = data.size() - off;
        const int chunk = static_cast<int>(left < 65536 ? left : 65536);
        const int sent = send(client, reinterpret_cast<const char*>(data.data() + off), chunk, 0);
        ok = sent > 0;
        off += ok ? sent : 0;
    }
    shutdown(client, SD_SEND);
    closesocket(client);
    Log("coop share: sent %s's save (%u bytes, %08X): %s\n", pilot,
        static_cast<unsigned>(data.size()), hash, ok ? "ok" : "FAILED");
}

DWORD WINAPI ServerThread(LPVOID param) {
    SOCKET listener = static_cast<SOCKET>(reinterpret_cast<UINT_PTR>(param));
    for (;;) {
        SOCKET client = accept(listener, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            Sleep(500);
            continue;
        }
        Serve(client);
    }
}

DWORD WINAPI HostThread(LPVOID) {
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (listener == INVALID_SOCKET || bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listener, 4) != 0) {
        Log("coop share: host cannot listen on TCP %u (error %d)\n", kPort, WSAGetLastError());
        return 0;
    }
    if (HANDLE t = CreateThread(nullptr, 0, ServerThread,
                                reinterpret_cast<LPVOID>(static_cast<UINT_PTR>(listener)), 0, nullptr)) {
        CloseHandle(t);
    }
    SOCKET beacon = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL yes = TRUE;
    setsockopt(beacon, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(kPort);
    to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    Log("coop share: host on TCP/UDP %u\n", kPort);
    std::wstring last_path;
    FILETIME last_time = {};
    char title[96] = {};
    for (;;) {
        Sleep(kBeaconMs);
        if (!g_hosting) {
            continue;
        }
        const char* pilot = CurrentPilotName();
        std::wstring path;
        if (!pilot[0] || !NewestSave(pilot, path)) {
            continue;
        }
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) {
            continue;
        }
        if (path != last_path || CompareFileTime(&fa.ftLastWriteTime, &last_time) != 0) {
            std::vector<unsigned char> data;
            if (!ReadFileBytes(path, data)) {
                continue;
            }
            const unsigned hash = Fnv1a(data);
            EnterCriticalSection(&g_lock);
            g_save.swap(data);
            g_save_hash = hash;
            strcpy_s(g_save_pilot, pilot);
            LeaveCriticalSection(&g_lock);
            last_path = path;
            last_time = fa.ftLastWriteTime;
            char name[MAX_PATH];
            WideCharToMultiByte(CP_ACP, 0, path.c_str() + path.rfind(L'\\') + 1, -1, name,
                                MAX_PATH, nullptr, nullptr);
            Log("coop share: offering %s's save \"%s\" (%u bytes, %08X)\n", pilot, name,
                static_cast<unsigned>(g_save.size()), hash);
            // The title shown in the Join list: the save's name without .mw4.
            strncpy_s(title, name, _TRUNCATE);
            if (char* dot = strrchr(title, '.')) {
                *dot = '\0';
            }
            for (char* c = title; *c; ++c) {
                if (*c == '\t' || *c == '\n') {
                    *c = ' ';
                }
            }
        }
        char msg[256];
        EnterCriticalSection(&g_lock);
        const int n = sprintf_s(msg, "MW4COOP2 %u %u %08X %lu %s\t%s", kPort,
                                static_cast<unsigned>(g_save.size()), g_save_hash,
                                GetCurrentProcessId(), g_save_pilot, title);
        LeaveCriticalSection(&g_lock);
        sendto(beacon, msg, n, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
    }
}

// ---------------------------------------------------------------------------
// Joiner
// ---------------------------------------------------------------------------
bool Download(const sockaddr_in& from, unsigned port, std::vector<unsigned char>& data,
              unsigned& hash, std::string& pilot) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        return false;
    }
    DWORD timeout = 10000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    sockaddr_in to = from;
    to.sin_port = htons(static_cast<unsigned short>(port));
    if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) != 0) {
        closesocket(s);
        return false;
    }
    std::vector<unsigned char> raw;
    char buf[65536];
    for (;;) {
        const int got = recv(s, buf, sizeof(buf), 0);
        if (got <= 0) {
            break;
        }
        raw.insert(raw.end(), buf, buf + got);
        if (raw.size() > kMaxSave + 256) {
            break;
        }
    }
    closesocket(s);
    auto eol = std::find(raw.begin(), raw.end(), '\n');
    if (eol == raw.end()) {
        return false;
    }
    std::string header(raw.begin(), eol);
    unsigned size = 0;
    char name[64] = {};
    if (sscanf_s(header.c_str(), "MW4COOPSAVE %u %X %63[^\n]", &size, &hash, name,
                 static_cast<unsigned>(sizeof(name))) != 3) {
        return false;
    }
    data.assign(eol + 1, raw.end());
    pilot = name;
    return data.size() == size && Fnv1a(data) == hash;
}

bool WriteReplace(const std::wstring& path, const std::vector<unsigned char>& data) {
    const std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const bool ok = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
                    written == data.size();
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

// Stores the host's save as "Co-op <host>.mw4", or "Co-op <host> 2.mw4" when
// the game holds the first one open: a campaign keeps its save open until
// another is loaded, even at the main menu, and re-entering the campaign does
// not reload it. The game's Load then switches to the new file (tested
// 2026-11-29). The other name is removed once the game has let go of it.
bool StoreSave(const char* own_pilot, const std::string& host_pilot,
               const std::vector<unsigned char>& data, std::wstring& stored) {
    const std::wstring dir = GamesDir(own_pilot);
    std::wstring base = L"Co-op " + Widen(host_pilot.c_str());
    for (wchar_t& c : base) {
        if (wcschr(L"\\/:*?\"<>|", c)) {
            c = L'_';
        }
    }
    const std::wstring names[2] = {base + L".mw4", base + L" 2.mw4"};
    for (int i = 0; i < 2; ++i) {
        if (WriteReplace(dir + names[i], data)) {
            DeleteFileW((dir + names[1 - i]).c_str());  // fails while it is open
            stored = names[i];
            return true;
        }
    }
    const DWORD error = GetLastError();
    static unsigned long last_error = 0;
    if (error != last_error) {
        last_error = error;
        Log("coop share: could not store the host's save yet (error %lu); retrying\n", error);
    }
    return false;
}

DWORD WINAPI JoinThread(LPVOID) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (s == INVALID_SOCKET || bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        Log("coop share: joiner cannot listen on UDP %u (error %d)\n", kPort, WSAGetLastError());
        return 0;
    }
    Log("coop share: joiner listening on UDP %u\n", kPort);
    unsigned stored_hash = 0;
    char stored_for[64] = {};  // the joiner pilot it was stored for
    bool announced = false;
    std::vector<unsigned char> pending;  // downloaded, not stored yet
    unsigned pending_hash = 0;
    std::string pending_pilot;
    for (;;) {
        char msg[256];
        sockaddr_in from = {};
        int from_len = sizeof(from);
        const int n = recvfrom(s, msg, sizeof(msg) - 1, 0, reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n <= 0) {
            Sleep(500);
            continue;
        }
        msg[n] = '\0';
        unsigned port = 0, size = 0, hash = 0;
        unsigned long pid = 0;
        int won = 0;
        unsigned delay_ms = 0;
        char start[64] = {};
        if (sscanf_s(msg, "MW4COOPSTART %63s %lu", start, static_cast<unsigned>(sizeof(start)),
                     &pid) == 2) {
            if (g_joining && (!g_join_pid || pid == g_join_pid) && pid != GetCurrentProcessId() &&
                strcmp(start, g_start_mission) != 0) {
                EnterCriticalSection(&g_lock);
                strcpy_s(g_start_mission, start);
                LeaveCriticalSection(&g_lock);
                Log("coop share: host started mission %s\n", start);
            }
            continue;
        }
        if (sscanf_s(msg, "MW4COOPEND %d %u %lu", &won, &delay_ms, &pid) == 3) {
            if (g_joining && (!g_join_pid || pid == g_join_pid) && pid != GetCurrentProcessId() &&
                (!g_end_pending || GetTickCount() - static_cast<DWORD>(g_end_tick) > 5000)) {
                g_end_delay_ms = static_cast<LONG>(delay_ms);
                g_end_tick = static_cast<LONG>(GetTickCount());
                InterlockedExchange(&g_end_pending, won ? 2 : 1);
                Log("coop share: host ended the mission (%s, %u ms)\n", won ? "won" : "lost",
                    delay_ms);
            }
            continue;
        }
        char host_pilot[64] = {};
        char host_title[96] = {};
        const int fields = sscanf_s(msg, "MW4COOP2 %u %u %X %lu %63[^\t]\t%95[^\n]", &port, &size,
                                    &hash, &pid, host_pilot,
                                    static_cast<unsigned>(sizeof(host_pilot)), host_title,
                                    static_cast<unsigned>(sizeof(host_title)));
        if (fields < 5 || pid == GetCurrentProcessId() || size == 0) {
            continue;
        }
        {
            char ip[32];
            inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
            EnterCriticalSection(&g_lock);
            int slot = -1;
            for (int i = 0; i < 8 && slot < 0; ++i) {
                if (g_hosts[i].pid == pid && strcmp(g_hosts[i].ip, ip) == 0) {
                    slot = i;
                }
            }
            for (int i = 0; i < 8 && slot < 0; ++i) {
                if (!g_hosts[i].pid || GetTickCount() - g_hosts[i].seen > 6000) {
                    slot = i;
                }
            }
            if (slot >= 0) {
                HostEntry& e = g_hosts[slot];
                e.pid = pid;
                e.seen = GetTickCount();
                strcpy_s(e.ip, ip);
                strcpy_s(e.pilot, host_pilot);
                strcpy_s(e.title, host_title);
            }
            LeaveCriticalSection(&g_lock);
        }
        if (!g_joining || (g_join_pid && pid != g_join_pid)) {
            continue;
        }
        if (!announced) {
            char ip[32];
            inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
            Log("coop share: host %s (%s) found\n", host_pilot, ip);
            announced = true;
        }
        const char* own = CurrentPilotName();
        if (!own[0] || (hash == stored_hash && _stricmp(own, stored_for) == 0)) {
            continue;
        }
        // A download that could not be stored yet is kept and stored again.
        if (pending_hash != hash) {
            pending.clear();
            if (!Download(from, port, pending, pending_hash, pending_pilot) || pending_hash != hash) {
                Log("coop share: download from %s failed\n", host_pilot);
                pending.clear();
                pending_hash = 0;
                continue;
            }
        }
        const std::vector<unsigned char>& data = pending;
        const unsigned got_hash = pending_hash;
        const std::string& got_pilot = pending_pilot;
        std::wstring stored;
        if (StoreSave(own, got_pilot, data, stored)) {
            stored_hash = got_hash;
            strcpy_s(stored_for, own);
            char name[MAX_PATH];
            WideCharToMultiByte(CP_ACP, 0, stored.c_str(), -1, name, MAX_PATH, nullptr, nullptr);
            Log("coop share: stored %s's save for %s as \"%s\" (%u bytes, %08X)\n",
                got_pilot.c_str(), own, name, static_cast<unsigned>(data.size()), got_hash);
        }
    }
}

}  // namespace

void CoopShareAnnounceEnd(bool won, float delay) {
    if (!g_started || !g_hosting) {
        return;
    }
    const unsigned ms = delay > 0 && delay < 3600 ? static_cast<unsigned>(delay * 1000) : 0;
    char msg[64];
    const int n = sprintf_s(msg, "MW4COOPEND %d %u %lu", won ? 1 : 0, ms, GetCurrentProcessId());
    Broadcast(msg, n);
    Log("coop share: mission end sent to joiners (%s, %u ms)\n", won ? "won" : "lost", ms);
}

void CoopShareAnnounceStart(const char* mission) {
    if (!g_started || !g_hosting || !mission || !mission[0]) {
        return;
    }
    char msg[128];
    const int n = sprintf_s(msg, "MW4COOPSTART %.63s %lu", mission, GetCurrentProcessId());
    Broadcast(msg, n);
    Log("coop share: mission start sent to joiners (%s)\n", mission);
}

bool CoopShareStartMission(char* out, size_t cch) {
    if (!g_started || !g_joining) {
        return false;
    }
    EnterCriticalSection(&g_lock);
    const bool ok = g_start_mission[0] && strcpy_s(out, cch, g_start_mission) == 0;
    LeaveCriticalSection(&g_lock);
    return ok;
}

bool CoopShareTakeEnd(bool* won, unsigned* delay_ms) {
    const LONG pending = InterlockedExchange(&g_end_pending, 0);
    if (!pending || GetTickCount() - static_cast<DWORD>(g_end_tick) > 10000) {
        return false;  // none, or a stale one (the mission it was for is over)
    }
    *won = pending == 2;
    *delay_ms = static_cast<unsigned>(g_end_delay_ms);
    return true;
}

void CoopShareHost() {
    if (!g_started) {
        return;
    }
    g_joining = false;
    g_join_pid = 0;
    g_hosting = true;
    if (!g_host_threads) {
        g_host_threads = true;
        if (HANDLE t = CreateThread(nullptr, 0, HostThread, nullptr, 0, nullptr)) {
            CloseHandle(t);
        }
    }
    Log("coop share: hosting\n");
}

bool CoopShareJoin(unsigned long pid) {
    if (!g_started || !pid) {
        return false;
    }
    g_hosting = false;
    g_join_pid = pid;
    g_joining = true;
    Log("coop share: joining host pid %lu\n", pid);
    return true;
}

void CoopShareLeave() {
    g_hosting = false;
    g_joining = false;
    g_join_pid = 0;
    Log("coop share: left\n");
}

int CoopShareRole() {
    return g_hosting ? 1 : g_joining ? 2 : 0;
}

unsigned long CoopShareJoinedPid() {
    return g_join_pid;
}

int CoopShareListHosts(CoopHostView* out, int max) {
    if (!g_started) {
        return 0;
    }
    int n = 0;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < 8 && n < max; ++i) {
        const HostEntry& e = g_hosts[i];
        if (!e.pid || GetTickCount() - e.seen > 6000) {
            continue;
        }
        CoopHostView& v = out[n++];
        v.pid = e.pid;
        strcpy_s(v.pilot, e.pilot);
        strcpy_s(v.title, e.title);
        strcpy_s(v.ip, e.ip);
    }
    LeaveCriticalSection(&g_lock);
    return n;
}

void StartCoopShare() {
    const wchar_t* role = GetConfig().debug_coop_share;
    const bool host = _wcsicmp(role, L"host") == 0;
    const bool join = _wcsicmp(role, L"join") == 0;
    if (!host && !join && !GetConfig().debug_coop_ui) {
        return;
    }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        Log("coop share: WSAStartup failed\n");
        return;
    }
    InitializeCriticalSection(&g_lock);
    g_started = true;
    if (HANDLE t = CreateThread(nullptr, 0, JoinThread, nullptr, 0, nullptr)) {
        CloseHandle(t);
    }
    if (host) {
        CoopShareHost();
    } else if (join) {
        g_joining = true;  // any host
    }
}

}  // namespace mw4hook
