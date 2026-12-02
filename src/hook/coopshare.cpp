// Campaign co-op (#16): the co-op session between host and joiners.
//
// Development only: [debug] coop_ui=1 (the Co-op Campaign screens, coopui.cpp,
// host and join), or [debug] coop_share=host | join for scripted tests
// (join: the first host heard).
//
// The host's campaign is its pilot's newest save (RESOURCE\Pilots\<pilot>\
// Games\*.mw4): the Campaign button resumes the newest save, and MechLab's
// Save and the other campaign writes go straight into that file. A save
// copied into another pilot's Games folder loads there unchanged (tested
// 2026-11-29), and being the newest file, the joiner's Campaign button opens
// it. So the joiner gets the host's company, 'Mechs and inventory by
// receiving that one file.
//
// Finding hosts (UDP port kPort): a host broadcasts every 2 s
//     "MW4COOP2 <tcp port> <size> <fnv1a> <pid> <pilot>\t<save title>"
// Every co-op game listens and keeps the hosts it heard in the last 6 s (the
// Join list).
//
// The session (TCP port kPort): a joiner connects once and stays connected;
// either side sees the other leave when the connection drops. Lines end in
// '\n'; a SAVE line is followed by the file.
//   joiner -> host   HELLO <pid> <pilot>
//                    READY <0|1>
//   host -> joiner   WELCOME <host pid> <host pilot>
//                    SAVE <size> <fnv1a> <host pilot>      (+ the file)
//                    PLAYERS <n> <campaign 0|1>\t<pilot>|<ready>\t...
//                        (the host first; campaign 1: the host has gone on
//                        into its campaign, joiners follow)
//                    LAUNCH <n>        (the host launched a mission: follow, n*8 s on)
//                    START <mission>   END <won 0|1> <end delay ms>
//
// A joiner stores each save as "Co-op <host pilot>.mw4", or "Co-op <host> 2"
// while the game holds the first open (temporary file, then replace).
//
// The joiner's own changes are not sent back yet: a newer host save replaces
// the joiner's copy.
//
// START: a joiner with the host's campaign loaded runs the campaign mission
// setup for it. END: the host leaves the game's network session when its
// mission ends (it stops like a single-player game and opens the campaign's
// debriefing); the joiner ends its own mission a little before the host's
// end delay runs out and leaves first (coop.cpp).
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
constexpr int kMaxPeers = 7;  // joiners per host (a full company with the host)

CRITICAL_SECTION g_lock;  // everything below that is shared between threads
bool g_started = false;

// ---------------------------------------------------------------------------
// Role and state
// ---------------------------------------------------------------------------
volatile bool g_hosting = false;
volatile bool g_host_campaign = false;  // the host went on into its campaign
volatile bool g_joining = false;        // joined or connecting
volatile bool g_connected = false;      // a joiner's session is up
volatile unsigned long g_join_pid = 0;  // the chosen host (0: any, coop_share=join)
char g_join_ip[32] = {};
char g_join_host[64] = {};  // the host's pilot
volatile LONG g_session = 0;  // bumped on every join/leave; a client thread
                              // whose number is old ends
char g_lost[128] = {};        // why the last session ended ("" while fine)
volatile LONG g_ready_request = 0;  // joiner: 1 not ready, 2 ready, sent by the client thread
// A co-op mission launch is under way (host: it launched; joiner: the host's
// LAUNCH arrived), from the campaign's Launch until the mission ends.
volatile bool g_launch = false;
volatile LONG g_launch_follow = 0;  // joiner: the shell has not followed yet
volatile bool g_lost_notice = false;  // joiner: tell the player the host left
volatile LONG g_follow_at = 0;         // joiner: when its turn to follow the launch comes

// The lobby as the joiner last heard it, or as the host has it.
struct Player {
    char pilot[64];
    bool ready;
};
Player g_players[kMaxPeers + 1] = {};
int g_player_count = 0;
bool g_save_stored = false;  // a joiner has stored the host's current save

// The last end notice a joiner received (game thread takes it).
volatile LONG g_end_pending = 0;  // 0 none, 1 lost, 2 won
volatile LONG g_end_delay_ms = 0;
volatile LONG g_end_tick = 0;
char g_start_mission[64] = {};  // the mission the host last started (joiner)

// Hosts heard on the LAN.
struct HostEntry {
    char pilot[64];
    char title[96];
    char ip[32];
    unsigned long pid;
    DWORD seen;
};
HostEntry g_hosts[8] = {};

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------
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
    return false;
}

// ---------------------------------------------------------------------------
// Sockets
// ---------------------------------------------------------------------------
bool SendAll(SOCKET s, const void* data, size_t size) {
    const char* p = static_cast<const char*>(data);
    while (size) {
        const int n = send(s, p, static_cast<int>(size < 65536 ? size : 65536), 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

bool SendLine(SOCKET s, const std::string& line) {
    return SendAll(s, line.data(), line.size()) && SendAll(s, "\n", 1);
}

// Buffered reads with a timeout, so a reader can also do periodic work.
struct Reader {
    SOCKET s;
    std::string buf;
    // 1 a line, 0 timeout, -1 closed.
    int Line(std::string& line) {
        for (;;) {
            const size_t eol = buf.find('\n');
            if (eol != std::string::npos) {
                line.assign(buf, 0, eol);
                buf.erase(0, eol + 1);
                return 1;
            }
            if (buf.size() > 64 * 1024) {
                return -1;
            }
            char chunk[4096];
            const int n = recv(s, chunk, sizeof(chunk), 0);
            if (n > 0) {
                buf.append(chunk, n);
                continue;
            }
            if (n < 0 && WSAGetLastError() == WSAETIMEDOUT) {
                return 0;
            }
            return -1;
        }
    }
    bool Bytes(size_t size, std::vector<unsigned char>& out) {
        out.clear();
        const size_t take = (std::min)(size, buf.size());
        out.insert(out.end(), buf.begin(), buf.begin() + take);
        buf.erase(0, take);
        char chunk[65536];
        while (out.size() < size) {
            const int n = recv(s, chunk,
                               static_cast<int>((std::min)(sizeof(chunk), size - out.size())), 0);
            if (n > 0) {
                out.insert(out.end(), chunk, chunk + n);
            } else if (n < 0 && WSAGetLastError() == WSAETIMEDOUT) {
                continue;
            } else {
                return false;
            }
        }
        return true;
    }
};

void SetTimeout(SOCKET s, DWORD ms) {
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
}

// ---------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------
struct Peer {
    SOCKET s = INVALID_SOCKET;
    char pilot[64] = {};
    unsigned long pid = 0;
    bool ready = false;
    bool hello = false;
    CRITICAL_SECTION send_lock;
};
Peer g_peers[kMaxPeers];
bool g_peer_used[kMaxPeers] = {};

std::vector<unsigned char> g_save;  // the save being offered
unsigned g_save_hash = 0;
char g_save_pilot[64] = {};
char g_save_title[96] = {};
bool g_host_threads = false;

bool PeerSend(int i, const std::string& line, const std::vector<unsigned char>* data = nullptr) {
    Peer& p = g_peers[i];
    EnterCriticalSection(&p.send_lock);
    bool ok = SendLine(p.s, line);
    if (ok && data) {
        ok = SendAll(p.s, data->data(), data->size());
    }
    LeaveCriticalSection(&p.send_lock);
    return ok;
}

// The lobby line, built under g_lock.
std::string PlayersLine() {
    std::string out;
    int n = 1;
    for (int i = 0; i < kMaxPeers; ++i) {
        n += g_peer_used[i] && g_peers[i].hello ? 1 : 0;
    }
    char head[64];
    sprintf_s(head, "PLAYERS %d %d", n, g_host_campaign ? 1 : 0);
    out = head;
    out += "\t";
    out += CurrentPilotName();
    out += "|1";
    for (int i = 0; i < kMaxPeers; ++i) {
        if (g_peer_used[i] && g_peers[i].hello) {
            out += "\t";
            out += g_peers[i].pilot;
            out += g_peers[i].ready ? "|1" : "|0";
        }
    }
    return out;
}

// The host's own copy of the lobby (for its screen).
void UpdateHostPlayers() {
    g_player_count = 0;
    strcpy_s(g_players[g_player_count].pilot, CurrentPilotName());
    g_players[g_player_count++].ready = true;
    for (int i = 0; i < kMaxPeers; ++i) {
        if (g_peer_used[i] && g_peers[i].hello) {
            strcpy_s(g_players[g_player_count].pilot, g_peers[i].pilot);
            g_players[g_player_count++].ready = g_peers[i].ready;
        }
    }
}

void SendToAll(const std::string& line, const std::vector<unsigned char>* data = nullptr) {
    for (int i = 0; i < kMaxPeers; ++i) {
        EnterCriticalSection(&g_lock);
        const bool live = g_peer_used[i] && g_peers[i].hello;
        LeaveCriticalSection(&g_lock);
        if (live) {
            PeerSend(i, line, data);
        }
    }
}

void BroadcastPlayers() {
    EnterCriticalSection(&g_lock);
    UpdateHostPlayers();
    const std::string line = PlayersLine();
    LeaveCriticalSection(&g_lock);
    SendToAll(line);
}

std::string SaveHeader() {
    char line[160];
    sprintf_s(line, "SAVE %u %08X %s", static_cast<unsigned>(g_save.size()), g_save_hash,
              g_save_pilot);
    return line;
}

DWORD WINAPI PeerThread(LPVOID param) {
    const int i = static_cast<int>(reinterpret_cast<INT_PTR>(param));
    Peer& p = g_peers[i];
    SetTimeout(p.s, 1000);
    Reader r{p.s, {}};
    std::string line;
    for (;;) {
        const int got = r.Line(line);
        if (got < 0 || !g_hosting) {
            break;
        }
        if (got == 0) {
            continue;
        }
        unsigned long pid = 0;
        char pilot[64] = {};
        int ready = 0;
        if (sscanf_s(line.c_str(), "HELLO %lu %63[^\n]", &pid, pilot,
                     static_cast<unsigned>(sizeof(pilot))) == 2) {
            char welcome[128];
            sprintf_s(welcome, "WELCOME %lu %s", GetCurrentProcessId(), CurrentPilotName());
            EnterCriticalSection(&g_lock);
            p.pid = pid;
            strcpy_s(p.pilot, pilot);
            p.hello = true;
            std::vector<unsigned char> save = g_save;
            const std::string header = SaveHeader();
            LeaveCriticalSection(&g_lock);
            Log("coop session: %s joined (pid %lu)\n", pilot, pid);
            PeerSend(i, welcome);
            if (!save.empty()) {
                PeerSend(i, header, &save);
            }
            BroadcastPlayers();
        } else if (sscanf_s(line.c_str(), "READY %d", &ready) == 1) {
            EnterCriticalSection(&g_lock);
            p.ready = ready != 0;
            LeaveCriticalSection(&g_lock);
            Log("coop session: %s %s\n", p.pilot, ready ? "ready" : "not ready");
            BroadcastPlayers();
        }
    }
    Log("coop session: %s left\n", p.pilot[0] ? p.pilot : "a joiner");
    EnterCriticalSection(&p.send_lock);
    closesocket(p.s);
    p.s = INVALID_SOCKET;
    LeaveCriticalSection(&p.send_lock);
    EnterCriticalSection(&g_lock);
    g_peer_used[i] = false;
    p.hello = false;
    LeaveCriticalSection(&g_lock);
    BroadcastPlayers();
    return 0;
}

DWORD WINAPI AcceptThread(LPVOID param) {
    SOCKET listener = static_cast<SOCKET>(reinterpret_cast<UINT_PTR>(param));
    for (;;) {
        SOCKET s = accept(listener, nullptr, nullptr);
        if (s == INVALID_SOCKET) {
            Sleep(500);
            continue;
        }
        if (!g_hosting) {
            closesocket(s);
            continue;
        }
        int slot = -1;
        EnterCriticalSection(&g_lock);
        for (int i = 0; i < kMaxPeers && slot < 0; ++i) {
            if (!g_peer_used[i]) {
                slot = i;
                g_peer_used[i] = true;
                g_peers[i].s = s;
                g_peers[i].pilot[0] = '\0';
                g_peers[i].pid = 0;
                g_peers[i].ready = false;
                g_peers[i].hello = false;
            }
        }
        LeaveCriticalSection(&g_lock);
        if (slot < 0) {
            closesocket(s);  // full
            continue;
        }
        if (HANDLE t = CreateThread(nullptr, 0, PeerThread,
                                    reinterpret_cast<LPVOID>(static_cast<INT_PTR>(slot)), 0,
                                    nullptr)) {
            CloseHandle(t);
        }
    }
}

// Beacon, and the save: re-read when the newest save changes, then sent to
// every joiner.
DWORD WINAPI HostThread(LPVOID) {
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (listener == INVALID_SOCKET ||
        bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listener, 4) != 0) {
        Log("coop session: host cannot listen on TCP %u (error %d)\n", kPort, WSAGetLastError());
        return 0;
    }
    if (HANDLE t = CreateThread(nullptr, 0, AcceptThread,
                                reinterpret_cast<LPVOID>(static_cast<UINT_PTR>(listener)), 0,
                                nullptr)) {
        CloseHandle(t);
    }
    SOCKET beacon = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL yes = TRUE;
    setsockopt(beacon, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(kPort);
    to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    Log("coop session: host on TCP/UDP %u\n", kPort);
    std::wstring last_path;
    FILETIME last_time = {};
    for (;;) {
        Sleep(kBeaconMs);
        if (!g_hosting) {
            last_path.clear();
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
            char name[MAX_PATH];
            WideCharToMultiByte(CP_ACP, 0, path.c_str() + path.rfind(L'\\') + 1, -1, name,
                                MAX_PATH, nullptr, nullptr);
            EnterCriticalSection(&g_lock);
            const bool changed = hash != g_save_hash || data.size() != g_save.size();
            g_save.swap(data);
            g_save_hash = hash;
            strcpy_s(g_save_pilot, pilot);
            strncpy_s(g_save_title, name, _TRUNCATE);
            if (char* dot = strrchr(g_save_title, '.')) {
                *dot = '\0';
            }
            for (char* c = g_save_title; *c; ++c) {
                if (*c == '\t' || *c == '\n') {
                    *c = ' ';
                }
            }
            std::vector<unsigned char> copy = g_save;
            const std::string header = SaveHeader();
            LeaveCriticalSection(&g_lock);
            last_path = path;
            last_time = fa.ftLastWriteTime;
            Log("coop session: offering %s's save \"%s\" (%u bytes, %08X)\n", pilot, name,
                static_cast<unsigned>(copy.size()), hash);
            if (changed) {
                SendToAll(header, &copy);
            }
        }
        char msg[256];
        EnterCriticalSection(&g_lock);
        const int n = sprintf_s(msg, "MW4COOP2 %u %u %08X %lu %s\t%s", kPort,
                                static_cast<unsigned>(g_save.size()), g_save_hash,
                                GetCurrentProcessId(), g_save_pilot, g_save_title);
        LeaveCriticalSection(&g_lock);
        sendto(beacon, msg, n, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
    }
}

// ---------------------------------------------------------------------------
// Joiner
// ---------------------------------------------------------------------------
void SetLost(const char* why) {
    EnterCriticalSection(&g_lock);
    strcpy_s(g_lost, why);
    LeaveCriticalSection(&g_lock);
}

void ParsePlayers(const std::string& line) {
    int n = 0;
    int campaign = 0;
    if (sscanf_s(line.c_str(), "PLAYERS %d %d", &n, &campaign) != 2) {
        return;
    }
    EnterCriticalSection(&g_lock);
    g_host_campaign = campaign != 0;
    g_player_count = 0;
    size_t at = line.find('\t');
    while (at != std::string::npos && g_player_count <= kMaxPeers) {
        const size_t next = line.find('\t', at + 1);
        const std::string item =
            line.substr(at + 1, next == std::string::npos ? std::string::npos : next - at - 1);
        const size_t bar = item.rfind('|');
        Player& p = g_players[g_player_count++];
        strncpy_s(p.pilot, item.substr(0, bar).c_str(), _TRUNCATE);
        p.ready = bar != std::string::npos && item.compare(bar + 1, 1, "1") == 0;
        at = next;
    }
    LeaveCriticalSection(&g_lock);
}

struct ClientArgs {
    char ip[32];
    LONG session;
};

DWORD WINAPI ClientThread(LPVOID param) {
    ClientArgs args = *static_cast<ClientArgs*>(param);
    delete static_cast<ClientArgs*>(param);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(kPort);
    inet_pton(AF_INET, args.ip, &to.sin_addr);
    if (s == INVALID_SOCKET || connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) != 0) {
        Log("coop session: cannot connect to %s (error %d)\n", args.ip, WSAGetLastError());
        if (s != INVALID_SOCKET) {
            closesocket(s);
        }
        if (g_session == args.session) {
            SetLost("Could not connect to the host.");
            g_joining = false;
        }
        return 0;
    }
    SetTimeout(s, 1000);
    char hello[128];
    sprintf_s(hello, "HELLO %lu %s", GetCurrentProcessId(), CurrentPilotName());
    SendLine(s, hello);
    g_connected = true;
    Log("coop session: connected to %s\n", args.ip);
    Reader r{s, {}};
    std::string line;
    std::vector<unsigned char> pending;  // a save not stored yet (the game holds the file)
    std::string pending_pilot;
    while (g_session == args.session) {
        // The Ready choice (the client thread owns the socket).
        if (const LONG ready = InterlockedExchange(&g_ready_request, 0)) {
            SendLine(s, ready == 2 ? "READY 1" : "READY 0");
        }
        if (!pending.empty()) {
            std::wstring stored;
            if (StoreSave(CurrentPilotName(), pending_pilot, pending, stored)) {
                char name[MAX_PATH];
                WideCharToMultiByte(CP_ACP, 0, stored.c_str(), -1, name, MAX_PATH, nullptr,
                                    nullptr);
                Log("coop session: stored %s's save for %s as \"%s\" (%u bytes)\n",
                    pending_pilot.c_str(), CurrentPilotName(), name,
                    static_cast<unsigned>(pending.size()));
                pending.clear();
                g_save_stored = true;
            }
        }
        const int got = r.Line(line);
        if (got < 0) {
            break;
        }
        if (got == 0) {
            continue;
        }
        unsigned size = 0, hash = 0, ms = 0;
        unsigned long pid = 0;
        int won = 0;
        char text[96] = {};
        if (sscanf_s(line.c_str(), "SAVE %u %X %63[^\n]", &size, &hash, text,
                     static_cast<unsigned>(sizeof(text))) == 3) {
            std::vector<unsigned char> data;
            if (size > kMaxSave || !r.Bytes(size, data)) {
                break;
            }
            if (Fnv1a(data) != hash) {
                Log("coop session: save from the host failed its check\n");
                continue;
            }
            pending.swap(data);
            pending_pilot = text;
            g_save_stored = false;
        } else if (sscanf_s(line.c_str(), "WELCOME %lu %63[^\n]", &pid, text,
                            static_cast<unsigned>(sizeof(text))) == 2) {
            EnterCriticalSection(&g_lock);
            strcpy_s(g_join_host, text);
            LeaveCriticalSection(&g_lock);
            Log("coop session: welcomed by %s\n", text);
        } else if (line.compare(0, 8, "PLAYERS ") == 0) {
            ParsePlayers(line);
        } else if (line == "CANCEL") {
            g_launch = false;
            g_launch_follow = 0;
            Log("coop session: the host cancelled the launch\n");
        } else if (line.compare(0, 6, "LAUNCH") == 0) {
            int order = 0;
            sscanf_s(line.c_str(), "LAUNCH %d", &order);
            order = order < 0 ? 0 : order > kMaxPeers ? kMaxPeers : order;
            g_follow_at = static_cast<LONG>(GetTickCount() + order * 8000u);
            g_launch = true;
            InterlockedExchange(&g_launch_follow, 1);
            Log("coop session: the host launched a mission (turn %d)\n", order);
        } else if (sscanf_s(line.c_str(), "START %63s", text, static_cast<unsigned>(sizeof(text))) ==
                   1) {
            EnterCriticalSection(&g_lock);
            strcpy_s(g_start_mission, text);
            LeaveCriticalSection(&g_lock);
            Log("coop session: host started mission %s\n", text);
        } else if (sscanf_s(line.c_str(), "END %d %u", &won, &ms) == 2) {
            g_end_delay_ms = static_cast<LONG>(ms);
            g_end_tick = static_cast<LONG>(GetTickCount());
            InterlockedExchange(&g_end_pending, won ? 2 : 1);
            Log("coop session: host ended the mission (%s, %u ms)\n", won ? "won" : "lost", ms);
        }
    }
    closesocket(s);
    g_connected = false;
    if (g_session == args.session) {
        Log("coop session: the host closed the session\n");
        SetLost("The host has left.");
        g_lost_notice = true;  // the joiner is told (CoopShareTakeNotice)
        g_joining = false;
        g_host_campaign = false;
    } else {
        Log("coop session: left\n");
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Finding hosts
// ---------------------------------------------------------------------------
DWORD WINAPI ListenThread(LPVOID param) {
    const bool auto_join = param != nullptr;  // coop_share=join: the first host heard
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (s == INVALID_SOCKET || bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        Log("coop session: cannot listen on UDP %u (error %d)\n", kPort, WSAGetLastError());
        return 0;
    }
    Log("coop session: listening for hosts on UDP %u\n", kPort);
    for (;;) {
        char msg[256];
        sockaddr_in from = {};
        int from_len = sizeof(from);
        const int n =
            recvfrom(s, msg, sizeof(msg) - 1, 0, reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n <= 0) {
            Sleep(500);
            continue;
        }
        msg[n] = '\0';
        unsigned port = 0, size = 0, hash = 0;
        unsigned long pid = 0;
        char pilot[64] = {};
        char title[96] = {};
        const int fields = sscanf_s(msg, "MW4COOP2 %u %u %X %lu %63[^\t]\t%95[^\n]", &port, &size,
                                    &hash, &pid, pilot, static_cast<unsigned>(sizeof(pilot)),
                                    title, static_cast<unsigned>(sizeof(title)));
        if (fields < 5 || pid == GetCurrentProcessId()) {
            continue;
        }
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
            strcpy_s(e.pilot, pilot);
            strcpy_s(e.title, title);
        }
        LeaveCriticalSection(&g_lock);
        if (auto_join && !g_joining && !g_hosting && CurrentPilotName()[0]) {
            Log("coop session: coop_share=join: joining %s\n", pilot);
            CoopShareJoin(pid);
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Interface
// ---------------------------------------------------------------------------
void CoopShareAnnounceEnd(bool won, float delay) {
    if (!g_started || !g_hosting) {
        return;
    }
    const unsigned ms = delay > 0 && delay < 3600 ? static_cast<unsigned>(delay * 1000) : 0;
    char line[64];
    sprintf_s(line, "END %d %u", won ? 1 : 0, ms);
    SendToAll(line);
    Log("coop session: mission end sent to joiners (%s, %u ms)\n", won ? "won" : "lost", ms);
}

void CoopShareAnnounceStart(const char* mission) {
    if (!g_started || !g_hosting || !mission || !mission[0]) {
        return;
    }
    char line[96];
    sprintf_s(line, "START %.63s", mission);
    SendToAll(line);
    Log("coop session: mission start sent to joiners (%s)\n", mission);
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
    CoopShareLeave();
    g_hosting = true;
    g_host_campaign = false;
    EnterCriticalSection(&g_lock);
    g_lost[0] = '\0';
    UpdateHostPlayers();
    LeaveCriticalSection(&g_lock);
    if (!g_host_threads) {
        g_host_threads = true;
        if (HANDLE t = CreateThread(nullptr, 0, HostThread, nullptr, 0, nullptr)) {
            CloseHandle(t);
        }
    }
    Log("coop session: hosting\n");
}

bool CoopShareJoin(unsigned long pid) {
    if (!g_started || !pid) {
        return false;
    }
    char ip[32] = {};
    char pilot[64] = {};
    EnterCriticalSection(&g_lock);
    for (const HostEntry& e : g_hosts) {
        if (e.pid == pid) {
            strcpy_s(ip, e.ip);
            strcpy_s(pilot, e.pilot);
        }
    }
    LeaveCriticalSection(&g_lock);
    if (!ip[0]) {
        return false;
    }
    CoopShareLeave();
    EnterCriticalSection(&g_lock);
    g_lost[0] = '\0';
    strcpy_s(g_join_ip, ip);
    strcpy_s(g_join_host, pilot);
    g_player_count = 0;
    g_start_mission[0] = '\0';
    LeaveCriticalSection(&g_lock);
    g_join_pid = pid;
    g_save_stored = false;
    g_lost_notice = false;
    g_host_campaign = false;
    g_joining = true;
    ClientArgs* args = new ClientArgs{};
    strcpy_s(args->ip, ip);
    args->session = InterlockedIncrement(&g_session);
    if (HANDLE t = CreateThread(nullptr, 0, ClientThread, args, 0, nullptr)) {
        CloseHandle(t);
    } else {
        delete args;
        g_joining = false;
        return false;
    }
    Log("coop session: joining %s at %s (pid %lu)\n", pilot, ip, pid);
    return true;
}

void CoopShareLeave() {
    if (!g_started) {
        return;
    }
    if (g_hosting) {
        g_hosting = false;  // peer threads see it within a second and close
        Log("coop session: stopped hosting\n");
    }
    if (g_joining) {
        g_joining = false;
        InterlockedIncrement(&g_session);  // the client thread ends
    }
    g_join_pid = 0;
    g_host_campaign = false;
    g_launch = false;
    g_launch_follow = 0;
    EnterCriticalSection(&g_lock);
    g_player_count = 0;
    LeaveCriticalSection(&g_lock);
}

int CoopShareJoinerCount() {
    if (!g_started || !g_hosting) {
        return 0;
    }
    int n = 0;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < kMaxPeers; ++i) {
        n += g_peer_used[i] && g_peers[i].hello ? 1 : 0;
    }
    LeaveCriticalSection(&g_lock);
    return n;
}

bool CoopShareLaunch() {
    if (!g_started || !g_hosting || CoopShareJoinerCount() == 0) {
        return false;
    }
    g_launch = true;
    // Each joiner gets its turn (LAUNCH <n>): joiners follow 8 s apart, so
    // their game browsers do not search the network at the same moment (two
    // at once on one PC: one of them never saw the host's game).
    int order = 0;
    for (int i = 0; i < kMaxPeers; ++i) {
        EnterCriticalSection(&g_lock);
        const bool live = g_peer_used[i] && g_peers[i].hello;
        LeaveCriticalSection(&g_lock);
        if (live) {
            char line[32];
            sprintf_s(line, "LAUNCH %d", order++);
            PeerSend(i, line);
        }
    }
    Log("coop session: launch sent to %d joiner(s)\n", order);
    return true;
}

bool CoopShareLaunchActive() {
    return g_started && g_launch && (g_hosting || g_joining);
}

void CoopShareLaunchDone() {
    if (g_launch) {
        Log("coop session: launch over\n");
    }
    g_launch = false;
    g_launch_follow = 0;
}

void CoopShareCancelLaunch() {
    if (!g_launch) {
        return;
    }
    if (g_hosting) {
        SendToAll("CANCEL");
    }
    Log("coop session: launch cancelled\n");
    g_launch = false;
    g_launch_follow = 0;
}

bool CoopShareNoticePending() {
    return g_lost_notice;
}

bool CoopShareTakeNotice(char* line1, size_t cch1, char* line2, size_t cch2) {
    if (!g_lost_notice) {
        return false;
    }
    g_lost_notice = false;
    EnterCriticalSection(&g_lock);
    sprintf_s(line1, cch1, "%s has left the co-op session.",
              g_join_host[0] ? g_join_host : "The host");
    LeaveCriticalSection(&g_lock);
    strcpy_s(line2, cch2,
             "You are back in your own copy of the campaign. Co-op Campaign on the Main Menu "
             "joins again.");
    return true;
}

bool CoopShareTakeFollow() {
    if (!g_joining || !g_launch || !g_launch_follow ||
        static_cast<int>(GetTickCount() - static_cast<DWORD>(g_follow_at)) < 0) {
        return false;  // not launched, or not this joiner's turn yet
    }
    return InterlockedExchange(&g_launch_follow, 0) != 0;
}

// Whether a game in the network browser is the co-op host's: its address
// (DirectPlay may add a port), else its name holding the host's pilot.
bool CoopShareIsHostGame(const char* name, const char* address) {
    if (!g_started || !g_joining) {
        return false;
    }
    char ip[32];
    char pilot[64];
    EnterCriticalSection(&g_lock);
    strcpy_s(ip, g_join_ip);
    strcpy_s(pilot, g_join_host);
    LeaveCriticalSection(&g_lock);
    if (address && ip[0]) {
        const char* at = strstr(address, ip);
        if (at) {
            const char next = at[strlen(ip)];
            if (!(next >= '0' && next <= '9')) {
                return true;
            }
        }
    }
    return name && pilot[0] && strstr(name, pilot) != nullptr;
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

int CoopShareLobby(CoopPlayerView* out, int max, CoopLobbyState* state) {
    if (!g_started) {
        return 0;
    }
    EnterCriticalSection(&g_lock);
    if (g_hosting) {
        UpdateHostPlayers();
    }
    int n = 0;
    for (int i = 0; i < g_player_count && n < max; ++i) {
        strcpy_s(out[n].pilot, g_players[i].pilot);
        out[n].ready = g_players[i].ready;
        out[n].host = i == 0;
        ++n;
    }
    if (state) {
        state->role = g_hosting ? 1 : g_joining ? 2 : 0;
        state->connected = g_hosting || g_connected;
        state->host_campaign = g_host_campaign;
        state->save_stored = g_save_stored;
        strcpy_s(state->host, g_hosting ? CurrentPilotName() : g_join_host);
        strcpy_s(state->title, g_hosting ? g_save_title : "");
        strcpy_s(state->lost, g_lost);
    }
    LeaveCriticalSection(&g_lock);
    return n;
}

void CoopShareSetReady(bool ready) {
    if (!g_started || !g_joining) {
        return;
    }
    // The client thread owns the socket and sends it within a second.
    InterlockedExchange(&g_ready_request, ready ? 2 : 1);
}

void CoopShareEnterCampaign() {
    if (!g_started || !g_hosting) {
        return;
    }
    g_host_campaign = true;
    BroadcastPlayers();
    Log("coop session: host went on into its campaign\n");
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
        Log("coop session: WSAStartup failed\n");
        return;
    }
    InitializeCriticalSection(&g_lock);
    for (Peer& p : g_peers) {
        InitializeCriticalSection(&p.send_lock);
    }
    g_started = true;
    if (HANDLE t = CreateThread(nullptr, 0, ListenThread, join ? reinterpret_cast<LPVOID>(1) : nullptr,
                                0, nullptr)) {
        CloseHandle(t);
    }
    if (host) {
        CoopShareHost();
    }
}

}  // namespace mw4hook
