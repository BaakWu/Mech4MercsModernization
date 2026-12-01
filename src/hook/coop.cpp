// Campaign co-op recon (issue #16). Development only, off unless [debug]
// coop_trace=1 or coop_mission=<name> is set; nothing here ships enabled.
//
// Every mission start (single player, campaign, network) ends in
//   game->SetMissionPath(path)   3.1c 0x0053DC50, thiscall, 1 argument
//   game->Start()                3.1c 0x005306E0
// SetMissionPath only copies the path into the game object (+0x20ACB8);
// Start() loads it. The network start (0x005289E0) builds the path from the
// hosted scenario ("Resource\Missions\<name>.mw4").
//
// coop_trace logs every SetMissionPath call with its caller.
// coop_mission=<instance> replaces the mission of a *network* start with
// Missions\<instance>\<instance>.instance (the network start passes the
// hosted map's, e.g. Missions\DefianceHolds\DefianceHolds.instance), to test
// whether a campaign mission (eaton01's is eaton01_mercalley) loads and runs
// its scripts in a network game.
#include "hook.h"

#include <intrin.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace mw4hook {
namespace {

using SetMissionPath_t = void(__thiscall*)(void* game, const char* path);
SetMissionPath_t g_set_path = nullptr;  // trampoline
unsigned char* g_net_return = nullptr;  // return address of the network start's call
bool g_installed = false;
volatile bool g_own_script = false;  // the current network mission keeps its own script
void* g_script_continue = nullptr;   // the network branch of the script choice
void* g_script_load = nullptr;       // the single-player branch (load the mission's script)
char g_mission[64] = {};
char g_path[MAX_PATH] = {};
// coop_mission=campaign: the mission the host last selected in the campaign
// (the shell's selected mission name, shell+0x40970), captured by the watcher
// while the game is not networked (the lobby later sets it to its map).
char g_campaign_mission[64] = {};

void* Campaign();

// The Co-op Campaign menus ([debug] coop_ui): a co-op launch by this game as
// the host (its campaign's Launch; coopui.cpp). Then the network start plays
// the campaign's mission with the lance and the campaign 'Mechs, as the
// debug keys coop_mission=campaign, coop_lance and coop_mech do.
bool CoopLaunchHost() {
    return GetConfig().debug_coop_ui && CoopShareRole() == 1 && CoopShareLaunchActive();
}

const char* CoopMission() {
    if (_stricmp(g_mission, "campaign") == 0 || (!g_mission[0] && CoopLaunchHost())) {
        return g_campaign_mission[0] ? g_campaign_mission : nullptr;
    }
    return g_mission[0] ? g_mission : nullptr;
}

bool CoopLance() {
    return GetConfig().debug_coop_lance || CoopLaunchHost();
}

bool CoopMech() {
    return GetConfig().debug_coop_mech || CoopLaunchHost();
}

// coop_trace: a vehicle request in a player slot is a game stream (data at
// +0x10..+0x14). Log its bytes and, for the 4-byte 'Mech key at its end, the
// 'Mech database entry ([0x0103B630]+0x14 map, find 0x0041C370, node+0x10).
void LogDbEntry(unsigned key);

// 'Mech keys are resource keys: low word the archive (1 = Resource\core.mw4,
// loaded first on every install), high word the entry in its directory. A
// campaign 'Mech is an entry of the pilot's save archive (e.g. "osiris1" in
// Resource\Pilots\<pilot>\Games\<mission>.mw4), which a joined player does
// not have, so a request with that key crashes its 'Mech lookup (0x004C5500).
// The co-op host requests the stock variant of the same chassis instead:
// core.mw4's "mechs\<chassis>\<chassis>.instance" (the lobby's Flea is
// 0x04D90001, mechs\flea\flea.instance). Archive directories are read from
// the files: VBD header 0x14 bytes (+0x0C directory end), then 23-byte
// records plus the name (record +0x16 is the name length).
bool VbdEntryName(const char* path, unsigned index, char* out, size_t cch) {
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool found = false;
    unsigned char header[0x14];
    DWORD got = 0;
    if (ReadFile(file, header, sizeof(header), &got, nullptr) && got == sizeof(header) &&
        memcmp(header, "#VBD", 4) == 0) {
        unsigned end = 0;
        memcpy(&end, header + 12, 4);
        if (end > 0x14 && end < 64u * 1024 * 1024) {
            unsigned char* dir = static_cast<unsigned char*>(malloc(end - 0x14));
            if (dir && ReadFile(file, dir, end - 0x14, &got, nullptr) && got == end - 0x14) {
                unsigned o = 0;
                for (unsigned i = 0; o + 23 <= got; ++i) {
                    const unsigned n = dir[o + 22];
                    if (o + 23 + n > got) {
                        break;
                    }
                    if (i == index && n < cch) {
                        memcpy(out, dir + o + 23, n);
                        out[n] = '\0';
                        found = true;
                        break;
                    }
                    o += 23 + n;
                }
            }
            free(dir);
        }
    }
    CloseHandle(file);
    return found;
}

int VbdFindEntry(const char* path, const char* name) {
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return -1;
    }
    int found = -1;
    unsigned char header[0x14];
    DWORD got = 0;
    const size_t len = strlen(name);
    if (ReadFile(file, header, sizeof(header), &got, nullptr) && got == sizeof(header) &&
        memcmp(header, "#VBD", 4) == 0) {
        unsigned end = 0;
        memcpy(&end, header + 12, 4);
        if (end > 0x14 && end < 64u * 1024 * 1024) {
            unsigned char* dir = static_cast<unsigned char*>(malloc(end - 0x14));
            if (dir && ReadFile(file, dir, end - 0x14, &got, nullptr) && got == end - 0x14) {
                unsigned o = 0;
                for (int i = 0; o + 23 <= got; ++i) {
                    const unsigned n = dir[o + 22];
                    if (o + 23 + n > got) {
                        break;
                    }
                    if (n == len && _strnicmp(reinterpret_cast<const char*>(dir + o + 23), name,
                                              len) == 0) {
                        found = i;
                        break;
                    }
                    o += 23 + n;
                }
            }
            free(dir);
        }
    }
    CloseHandle(file);
    return found;
}

// The archive's file name: the resource table entry for (archive, any entry)
// holds it as a C string at +0x0C ("Resource\Pilots\xcvxc\Games\...mw4").
const char* ArchivePath(unsigned key) {
    unsigned char* db = *reinterpret_cast<unsigned char**>(0x0103B630);
    if (!db) {
        return nullptr;
    }
    using Find_t = unsigned char*(__thiscall*)(void* map, const unsigned* key);
    unsigned char* node = reinterpret_cast<Find_t>(0x0041C370)(db + 0x14, &key);
    if (!node || IsBadReadPtr(node, 0x14)) {
        return nullptr;
    }
    const unsigned char* entry = *reinterpret_cast<unsigned char* const*>(node + 0x10);
    if (!entry || IsBadReadPtr(entry, 0x10)) {
        return nullptr;
    }
    const char* path = *reinterpret_cast<const char* const*>(entry + 0x0C);
    return path && !IsBadReadPtr(path, 8) ? path : nullptr;
}

// A campaign 'Mech is an entry of a pilot's save, Resource\Pilots\<pilot>\...
bool IsCampaignMechKey(unsigned key) {
    if ((key & 0xFFFF) == 1) {
        return false;
    }
    const char* path = ArchivePath(key);
    return path && _strnicmp(path, "Resource\\Pilots\\", 16) == 0;
}

// Returns the core.mw4 key of the stock variant for a campaign 'Mech key, or
// the key itself when it is already a core.mw4 key or cannot be mapped.
unsigned StockMechKey(unsigned key) {
    if ((key & 0xFFFF) == 1) {
        return key;
    }
    const char* archive = ArchivePath(key);
    char name[96] = {};
    if (!archive || !VbdEntryName(archive, key >> 16, name, sizeof(name))) {
        Log("coop: 'Mech key %08X: archive entry not found\n", key);
        return key;
    }
    // "osiris1" -> "osiris": the campaign numbers each 'Mech it owns.
    size_t n = strlen(name);
    while (n > 0 && name[n - 1] >= '0' && name[n - 1] <= '9') {
        name[--n] = '\0';
    }
    char stock[256];
    sprintf_s(stock, "mechs\\%s\\%s.instance", name, name);
    const int index = VbdFindEntry("Resource\\core.mw4", stock);
    if (index <= 0 || index > 0xFFFF) {
        Log("coop: 'Mech key %08X (%s): no %s in core.mw4\n", key, archive, stock);
        return key;
    }
    const unsigned mapped = (static_cast<unsigned>(index) << 16) | 1;
    Log("coop: 'Mech key %08X (%s) -> stock %s %08X\n", key, name, stock, mapped);
    return mapped;
}

// The host's campaign 'Mechs for joined players. A vehicle request ends with
// the 'Mech: [0][4-byte key] (a resource every player has) or [1][archive]:
// a small VBD archive that each receiver registers as a new archive and
// whose entry 1 is the 'Mech (decoder 0x00529C90; the lobby sends custom
// MechLab variants this way, read from Resource\VariantsMTMP3\*.mw4). For a
// campaign 'Mech the co-op host builds that archive from its campaign save:
// entry 0 a name, entry 1 the 'Mech's instance entry ("wolfhound3") and
// entry 2 its "<name>{Subsystem}" entry, both copied byte for byte as the
// game stored them (still in the game's secure format; nothing is decoded
// or changed). VBD: header "#VBD", 4, 63, directory end, count, count; then
// per entry 8 bytes (time), unpacked size, stored size, data offset from
// the directory end, index (16 bits), name length (8 bits), name.
//
// A player's own 'Mech must also be signed: the decoders (0x0052A173 and
// two more) open the archive's entry 3, "icuedbdii", and compare its 16
// bytes with MD5(salt 0xA1252388 as 4 bytes, then entry 1 as the game reads
// it); MechLab writes it when it saves a multiplayer variant (0x006187AC).
// SignMech computes the same digest with the game's own MD5 (0x00712950
// init, 0x00712980 update, 0x00712A20 final, all stdcall) over the 'Mech's
// entry read through the game's resource stream (0x004C5500 open(key, 1),
// data at +0x10, size at +0x1C; 0x004C5800 closes it).
bool SignMech(unsigned key, unsigned char (&digest)[16]) {
    using Open_t = void*(__thiscall*)(void* self, const unsigned short* key, int mode);
    using Close_t = void(__thiscall*)(void* self);
    using Md5Init_t = void(__stdcall*)(void* ctx);
    using Md5Update_t = void(__stdcall*)(void* ctx, const void* data, unsigned size);
    using Md5Final_t = void(__stdcall*)(unsigned char* out, void* ctx);
    alignas(8) unsigned char stream[0x100] = {};
    const unsigned short k[2] = {static_cast<unsigned short>(key & 0xFFFF),
                                 static_cast<unsigned short>(key >> 16)};
    reinterpret_cast<Open_t>(0x004C5500)(stream, k, 1);
    const unsigned char* data = *reinterpret_cast<unsigned char* const*>(stream + 0x10);
    const unsigned size = *reinterpret_cast<const unsigned*>(stream + 0x1C);
    bool ok = false;
    if (data && size && size < 0x100000 && !IsBadReadPtr(data, size)) {
        alignas(8) unsigned char ctx[0x80] = {};
        const unsigned salt = 0xA1252388;
        reinterpret_cast<Md5Init_t>(0x00712950)(ctx);
        reinterpret_cast<Md5Update_t>(0x00712980)(ctx, &salt, 4);
        reinterpret_cast<Md5Update_t>(0x00712980)(ctx, data, size);
        reinterpret_cast<Md5Final_t>(0x00712A20)(digest, ctx);
        ok = true;
    }
    reinterpret_cast<Close_t>(0x004C5800)(stream);
    return ok;
}

bool BuildMechArchive(unsigned key, std::vector<unsigned char>& out) {
    const char* archive = ArchivePath(key);
    if (!archive) {
        return false;
    }
    HANDLE file = CreateFileA(archive, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::vector<unsigned char> data(GetFileSize(file, nullptr));
    DWORD got = 0;
    const bool read = !data.empty() && data.size() < 64u * 1024 * 1024 &&
                      ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &got, nullptr) &&
                      got == data.size();
    CloseHandle(file);
    if (!read || data.size() < 0x14 || memcmp(data.data(), "#VBD", 4) != 0) {
        return false;
    }
    unsigned end = 0;
    memcpy(&end, &data[12], 4);
    if (end > data.size()) {
        return false;
    }
    struct Entry {
        size_t record;  // offset of the directory record
        unsigned stored, offset;
        std::string name;
    };
    std::vector<Entry> entries;
    for (size_t o = 0x14; o + 23 <= end;) {
        const unsigned n = data[o + 22];
        if (o + 23 + n > end) {
            break;
        }
        Entry e{o, 0, 0, std::string(reinterpret_cast<char*>(&data[o + 23]), n)};
        memcpy(&e.stored, &data[o + 12], 4);
        memcpy(&e.offset, &data[o + 16], 4);
        entries.push_back(e);
        o += 23 + n;
    }
    const unsigned index = key >> 16;
    if (index >= entries.size() || entries.empty()) {
        return false;
    }
    const Entry& mech = entries[index];
    const Entry* subsystem = nullptr;
    for (const Entry& e : entries) {
        if (e.name == mech.name + "{Subsystem}") {
            subsystem = &e;
        }
    }
    if (!subsystem) {
        return false;
    }
    // The 'Mech's instance refers to its subsystem entry by index within its
    // archive (wolfhound2 at 0x10 loads 0x11), so the subsystem keeps its
    // save index; empty entries fill the indices between.
    const size_t sub_index = static_cast<size_t>(subsystem - entries.data());
    if (sub_index < 2 || sub_index == 3 || sub_index > 0x400) {
        return false;  // entry 3 is the signature
    }
    unsigned char digest[16];
    if (!SignMech(key, digest)) {
        Log("coop: 'Mech key %08X: could not read it to sign it\n", key);
        return false;
    }
    std::vector<const Entry*> parts(sub_index < 3 ? 4 : sub_index + 1, nullptr);
    parts[0] = &entries[0];
    parts[1] = &mech;
    parts[sub_index] = subsystem;
    static const Entry kSignature{0, 16, 0, "icuedbdii"};
    parts[3] = &kSignature;
    for (const Entry* e : parts) {
        if (e && static_cast<size_t>(end) + e->offset + e->stored > data.size()) {
            return false;
        }
    }
    const std::string label = "Resource\\Coop\\" + mech.name;
    std::vector<unsigned char> dir;
    std::vector<unsigned char> body;
    for (size_t i = 0; i < parts.size(); ++i) {
        const Entry* e = parts[i];
        char filler[16];
        sprintf_s(filler, "{Coop%u}", static_cast<unsigned>(i));
        const std::string name = i == 0 ? label : e ? e->name : std::string(filler);
        unsigned char record[23] = {};
        if (e == &kSignature) {
            memcpy(record, &data[mech.record], 8);  // time
            memcpy(record + 8, &e->stored, 4);      // unpacked size = stored size (raw)
            memcpy(record + 12, &e->stored, 4);
        } else if (e) {
            memcpy(record, &data[e->record], 16);  // time, unpacked and stored size
        } else {
            memcpy(record, &data[mech.record], 8);  // time; sizes 0
        }
        const unsigned offset = static_cast<unsigned>(body.size());
        memcpy(record + 16, &offset, 4);
        const unsigned short idx = static_cast<unsigned short>(i);
        memcpy(record + 20, &idx, 2);
        record[22] = static_cast<unsigned char>(name.size());
        dir.insert(dir.end(), record, record + 23);
        dir.insert(dir.end(), name.begin(), name.end());
        if (e == &kSignature) {
            body.insert(body.end(), digest, digest + 16);
        } else if (e) {
            body.insert(body.end(), data.begin() + end + e->offset,
                        data.begin() + end + e->offset + e->stored);
        }
    }
    unsigned char header[0x14];
    memcpy(header, data.data(), 12);  // "#VBD", version, flags
    const unsigned dir_end = static_cast<unsigned>(0x14 + dir.size());
    memcpy(header + 12, &dir_end, 4);
    const unsigned short count = static_cast<unsigned short>(parts.size());
    memcpy(header + 16, &count, 2);
    memcpy(header + 18, &count, 2);
    out.assign(header, header + 0x14);
    out.insert(out.end(), dir.begin(), dir.end());
    out.insert(out.end(), body.begin(), body.end());
    Log("coop: 'Mech key %08X: %s + %s from %s, %u-byte archive\n", key, mech.name.c_str(),
        subsystem->name.c_str(), archive, static_cast<unsigned>(out.size()));
    return true;
}

// Set while the host starts a co-op mission: the campaign 'Mech key each
// joined player's connection plays (the lancemate it replaces).
unsigned g_joiner_key[16] = {};
unsigned g_slot_key[16] = {};  // last campaign key seen per slot (host)

using SetSlotRequest_t = void(__thiscall*)(void* game, int slot, void* stream);
SetSlotRequest_t g_set_slot_request = nullptr;  // trampoline
using PlayerRequest_t = bool(__thiscall*)(void* game, int slot, void* stream);
PlayerRequest_t g_player_request = nullptr;  // trampoline

// On a co-op host, rewrites a vehicle request that ends in [0][key]: a
// campaign 'Mech key becomes the archive form, and a joined player's 'Mech
// becomes the campaign 'Mech of the lancemate it replaces. Returns false
// when the request stays as it is.
bool RewriteRequest(void* game, int slot, void* stream, std::vector<unsigned char>& bytes) {
    unsigned char* g = static_cast<unsigned char*>(game);
    // Only in the co-op mission. In the lobby a joined player keeps its own
    // pick: answering it with another 'Mech makes it request again and again,
    // and the archive it registers there is stale once the mission loads (the
    // receiver reuses a connection's cached archive, +0x357C; 0x0052A86F).
    if (!g_own_script || !stream || !Campaign() || slot < 0 || slot >= 16 ||
        IsBadReadPtr(g + 0x16, 1) || !g[0x16] || IsBadReadPtr(stream, 0x20)) {
        return false;
    }
    const unsigned char* begin = *reinterpret_cast<unsigned char* const*>(
        static_cast<unsigned char*>(stream) + 0x10);
    const unsigned size = *reinterpret_cast<const unsigned*>(static_cast<unsigned char*>(stream) +
                                                             0x1C);
    // Only the key form, exactly [0][key]: an archive request is left alone,
    // so a request is never converted twice on its way through.
    if (!begin || size != 5 || IsBadReadPtr(begin, size) || begin[0] != 0) {
        return false;
    }
    unsigned key = 0;
    memcpy(&key, begin + 1, 4);
    unsigned want = key;
    if (g_joiner_key[slot]) {
        want = g_joiner_key[slot];
        Log("coop: slot %d is a joined player: 'Mech %08X -> the lancemate's %08X\n", slot, key,
            want);
    } else {
        // Only campaign 'Mechs (entries of a pilot's save); core.mw4 and the
        // other resources every player has stay as they are.
        if (!IsCampaignMechKey(key)) {
            return false;
        }
        g_slot_key[slot] = key;
    }
    if ((want & 0xFFFF) == 1 && want == key) {
        return false;  // a core.mw4 'Mech every player has
    }
    // Every campaign 'Mech, a joined player's included, goes as a signed
    // archive (see BuildMechArchive).
    std::vector<unsigned char> archive;
    if ((want & 0xFFFF) != 1 && BuildMechArchive(want, archive)) {
        bytes.assign(1, 1);
        bytes.insert(bytes.end(), archive.begin(), archive.end());
        Log("coop: slot %d request: 'Mech %08X sent as its campaign variant (%u -> %u bytes)\n",
            slot, want, size, static_cast<unsigned>(bytes.size()));
        return true;
    }
    // No archive: the stock variant of the chassis (a core.mw4 key).
    const unsigned use = (want & 0xFFFF) == 1 ? want : StockMechKey(want);
    bytes.assign(begin, begin + size);
    memcpy(&bytes[size - 4], &use, 4);
    Log("coop: slot %d request: 'Mech %08X sent as %08X\n", slot, want, use);
    return true;
}

// A read view over bytes (the game's stream 0x00421FC0: data, size, 0).
void MakeView(unsigned char (&view)[0x40], const std::vector<unsigned char>& bytes) {
    memset(view, 0, sizeof(view));
    using View_t = void*(__thiscall*)(void* self, const void* data, unsigned size, int);
    reinterpret_cast<View_t>(0x00421FC0)(view, bytes.data(), static_cast<unsigned>(bytes.size()),
                                         0);
}

// game->SetSlotRequest(slot, stream) (0x0053DAA0) copies a vehicle request
// into the player slot (the lance add, the vehicle-create message).
void __fastcall Hook_SetSlotRequest(void* game, void* /*edx*/, int slot, void* stream) {
    std::vector<unsigned char> bytes;
    if (!RewriteRequest(game, slot, stream, bytes)) {
        g_set_slot_request(game, slot, stream);
        return;
    }
    unsigned char view[0x40];
    MakeView(view, bytes);
    g_set_slot_request(game, slot, view);
}

// game->vtable+0x6C (0x005391B0): a player's vehicle request (the host's own
// from 0x00529700, a joined player's from the network); the host then sends
// it to everyone.
bool __fastcall Hook_PlayerRequest(void* game, void* /*edx*/, int slot, void* stream) {
    std::vector<unsigned char> bytes;
    if (!RewriteRequest(game, slot, stream, bytes)) {
        return g_player_request(game, slot, stream);
    }
    unsigned char view[0x40];
    MakeView(view, bytes);
    return g_player_request(game, slot, view);
}

// game->SetConnectionRequest(slot, stream) (0x0053D8E0) stores a player's
// vehicle request in its connection record (+0x54, game+0x3584 + i*0x2098)
// and drops the archive registered for the previous one (+0x4C). The host
// sends that stored request to the other players, and each receiver stores
// and decodes it (0x0052A5D0), so a player's 'Mech is converted here too.
using SetConnectionRequest_t = void(__thiscall*)(void* game, int slot, void* stream);
SetConnectionRequest_t g_set_connection_request = nullptr;  // trampoline

void __fastcall Hook_SetConnectionRequest(void* game, void* /*edx*/, int slot, void* stream) {
    std::vector<unsigned char> bytes;
    if (!RewriteRequest(game, slot, stream, bytes)) {
        g_set_connection_request(game, slot, stream);
        return;
    }
    unsigned char view[0x40];
    MakeView(view, bytes);
    g_set_connection_request(game, slot, view);
}

// coop_trace: a receiver's player-vehicle decoder (0x0052A5D0, thiscall
// game, slot): it reads the request stream at connection +0x54 (+0x3584) and
// reuses the connection's registered archive at +0x4C (+0x357C).
using DecodePlayer_t = void*(__thiscall*)(void* game, int slot);  // the vehicle info (0x7C bytes)
DecodePlayer_t g_decode_player = nullptr;  // trampoline

void* __fastcall Hook_DecodePlayer(void* game, void* /*edx*/, int slot) {
    unsigned char* c = static_cast<unsigned char*>(game) + 0x3530 + slot * 0x2098;
    const unsigned char* archive = *reinterpret_cast<unsigned char**>(c + 0x4C);
    const unsigned char* stream = *reinterpret_cast<unsigned char**>(c + 0x54);
    char hex[3 * 24 + 1] = {};
    unsigned size = 0;
    if (stream && !IsBadReadPtr(stream, 0x20)) {
        const unsigned char* begin = *reinterpret_cast<unsigned char* const*>(stream + 0x10);
        size = *reinterpret_cast<const unsigned*>(stream + 0x1C);
        if (begin && size && !IsBadReadPtr(begin, min(size, 24u))) {
            for (unsigned i = 0; i < min(size, 24u); ++i) {
                sprintf_s(hex + 3 * i, 4, "%02X ", begin[i]);
            }
        }
    }
    Log("coop: decode player %d: cached archive %p (id %d), stream %p, %u bytes: %s\n", slot,
        archive,
        archive && !IsBadReadPtr(archive + 0x1A, 2) ? *reinterpret_cast<const short*>(archive + 0x1A)
                                                     : -1,
        stream, size, hex);
    void* info = g_decode_player(game, slot);
    Log("coop: decode player %d done: info %p, archive %p, unverified %d\n", slot, info,
        *reinterpret_cast<void**>(c + 0x4C), c[0x50]);
    return info;
}

void InstallSlotRequestHook() {
    if (GetConfig().debug_coop_trace) {
        // push ebp; mov ebp,esp; push -1; push 767xxxh; mov eax,fs:[0]; ...
        unsigned char* decode = FindUnique(
            "player_vehicle_decode",
            "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 1C 03 "
            "00 00 53 8B 5D 08 56 57 8B F9 53");
        if (decode) {
            // push ebp; mov ebp,esp; push -1; push imm32 (10 bytes).
            InstallDetour(decode, 10, reinterpret_cast<void*>(&Hook_DecodePlayer),
                          reinterpret_cast<void**>(&g_decode_player));
        }
        Log("coop: player decode trace %s\n", g_decode_player ? "ok" : "FAILED");
    }
    // mov eax,fs:[0]; push -1; push 7683xxh; push eax; mov eax,[esp+10h];
    // mov fs:[0],esp; imul eax,eax,22ACh; push ebx; push esi; lea esi,[eax+ecx];
    // push edi; mov edi,[esi+20BCBCh]
    unsigned char* target = FindUnique(
        "set_slot_request",
        "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 8B 44 24 10 64 89 25 00 00 00 00 69 C0 AC 22 "
        "00 00 53 56 8D 34 08 57 8B BE BC BC 20 00");
    if (!target) {
        Log("coop: slot request hook: pattern not found\n");
        return;
    }
    // mov eax,fs:[0] (6 bytes) is position independent.
    InstallDetour(target, 6, reinterpret_cast<void*>(&Hook_SetSlotRequest),
                  reinterpret_cast<void**>(&g_set_slot_request));
    Log("coop: slot request hook %s\n", g_set_slot_request ? "ok" : "FAILED");
    // mov eax,fs:[0]; push -1; push 7680xxh; push eax; mov fs:[0],esp;
    // sub esp,150h; push ebx; mov ebx,[esp+164h]; push ebp; mov ebp,ecx
    unsigned char* player = FindUnique(
        "player_vehicle_request",
        "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 64 89 25 00 00 00 00 81 EC 50 01 00 00 53 8B "
        "9C 24 64 01 00 00 55 8B E9");
    if (player) {
        InstallDetour(player, 6, reinterpret_cast<void*>(&Hook_PlayerRequest),
                      reinterpret_cast<void**>(&g_player_request));
    }
    Log("coop: player request hook %s\n", g_player_request ? "ok" : "FAILED");
    // mov eax,fs:[0]; push -1; push 7682xxh; push eax; mov eax,[esp+10h];
    // mov fs:[0],esp; mov edx,eax; push ebx; shl edx,6; add edx,eax; push esi;
    // push edi; lea edx,[eax+edx*8]; lea eax,[eax+edx*2];
    // mov edi,[ecx+eax*8+3584h]
    unsigned char* connection = FindUnique(
        "set_connection_request",
        "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 8B 44 24 10 64 89 25 00 00 00 00 8B D0 53 C1 "
        "E2 06 03 D0 56 57 8D 14 D0 8D 04 50 8B BC C1 84 35 00 00");
    if (connection) {
        InstallDetour(connection, 6, reinterpret_cast<void*>(&Hook_SetConnectionRequest),
                      reinterpret_cast<void**>(&g_set_connection_request));
    }
    Log("coop: connection request hook %s\n",
        g_set_connection_request ? "ok" : "FAILED");
}

void LogVehicleRequest(int slot, const void* request) {
    if (!request || IsBadReadPtr(request, 0x28)) {
        return;
    }
    const unsigned char* const* p = static_cast<const unsigned char* const*>(request);
    {
        const unsigned* d = static_cast<const unsigned*>(request);
        Log("coop: request %d object: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X\n", slot,
            d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9]);
        for (int i = 0; i < 10; ++i) {
            const unsigned* t = reinterpret_cast<const unsigned*>(d[i]);
            if (d[i] > 0x10000 && !IsBadReadPtr(t, 0x40)) {
                Log("coop:   +%02X -> %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X "
                    "%08X %08X %08X %08X %08X\n",
                    i * 4, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9], t[10],
                    t[11], t[12], t[13], t[14], t[15]);
            }
        }
    }
    const unsigned char* begin = p[4];
    const unsigned char* end = p[6];
    if (!begin || end < begin || end - begin > 1024 || IsBadReadPtr(begin, end - begin)) {
        Log("coop: request %d: stream %p..%p\n", slot, begin, end);
        return;
    }
    char hex[3 * 256 + 1] = {};
    const int n = static_cast<int>(min(end - begin, 256));
    for (int i = 0; i < n; ++i) {
        sprintf_s(hex + 3 * i, 4, "%02X ", begin[i]);
    }
    Log("coop: request %d (%d bytes): %s\n", slot, static_cast<int>(end - begin), hex);
    if (end - begin < 4) {
        return;
    }
    unsigned key = 0;
    memcpy(&key, end - 4, 4);
    LogDbEntry(key);
}

void LogDbEntry(unsigned key) {
    unsigned char* db = *reinterpret_cast<unsigned char**>(0x0103B630);
    if (!db) {
        return;
    }
    using Find_t = unsigned char*(__thiscall*)(void* map, const unsigned* key);
    unsigned char* node = reinterpret_cast<Find_t>(0x0041C370)(db + 0x14, &key);
    if (!node || IsBadReadPtr(node, 0x14)) {
        Log("coop:   key %08X: not in the 'Mech database\n", key);
        return;
    }
    const unsigned* entry = *reinterpret_cast<const unsigned* const*>(node + 0x10);
    if (!entry || IsBadReadPtr(entry, 0x40)) {
        return;
    }
    Log("coop:   key %08X entry %p: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X\n",
        key, entry, entry[0], entry[1], entry[2], entry[3], entry[4], entry[5], entry[6],
        entry[7], entry[8], entry[9], entry[10], entry[11]);
    for (int i = 0; i < 12; ++i) {
        const char* s = reinterpret_cast<const char*>(entry[i]);
        if (entry[i] > 0x10000 && !IsBadReadPtr(s, 24)) {
            char text[25] = {};
            for (int j = 0; j < 24; ++j) {
                text[j] = (s[j] >= 32 && s[j] < 127) ? s[j] : '.';
            }
            Log("coop:     +%02X -> %s\n", i * 4, text);
        }
    }
}

// The campaign launch's mission setup (shell method 0x00511260, called by the
// campaign start 0x0052B220 with 0): the campaign's begin-mission
// (0x00624CA0), the mission record's data, the drop fee and the pre-mission
// save. Without it the mission end reads a garbage size from the record
// ("Invalid allocation"). It looks the mission up by the shell's selected
// mission name (shell+0x40970, a game string; the lobby sets it to its map),
// so for the call it gets the co-op mission's name: a string built by the
// game's own constructor (0x00417D90) and destroyed by its destructor
// (0x004149D0).
bool RunCampaignSetup(const char* mission) {
    static const unsigned char kPrologue[] = {0x6A, 0xFF, 0x68, 0x8F, 0x60, 0x76, 0x00,
                                              0x64, 0xA1, 0x00, 0x00, 0x00, 0x00};
    void* setup = reinterpret_cast<void*>(0x00511260);
    void* shell = *reinterpret_cast<void**>(0x0103D850);
    if (!shell || !mission || !Campaign() || memcmp(setup, kPrologue, sizeof(kPrologue)) != 0) {
        return false;
    }
    using CampaignSetup_t = void(__thiscall*)(void* shell, int arg);
    using StrCtor_t = void(__thiscall*)(void** self, const char* text);
    using StrDtor_t = void(__thiscall*)(void** self);
    void* name = nullptr;
    reinterpret_cast<StrCtor_t>(0x00417D90)(&name, mission);
    void** slot = reinterpret_cast<void**>(static_cast<unsigned char*>(shell) + 0x40970);
    void* saved = *slot;
    *slot = name;
    Log("coop: campaign mission setup (0x00511260) for \"%s\" ...\n", mission);
    reinterpret_cast<CampaignSetup_t>(setup)(shell, 0);
    Log("coop: campaign mission setup done\n");
    *slot = saved;
    reinterpret_cast<StrDtor_t>(0x004149D0)(&name);
    return true;
}

void __fastcall Hook_SetMissionPath(void* game, void* /*edx*/, const char* path) {
    void* ret = _ReturnAddress();
    const bool network = ret == g_net_return;
    const char* use = path;
    const char* mission = CoopMission();
    if (network && mission && path) {
        // The network start passes the mission's instance inside its archive,
        // "Missions\<name>\<name>.instance"; use the other mission's.
        sprintf_s(g_path, "Missions\\%s\\%s.instance", mission, mission);
        use = g_path;
    }
    g_own_script = use != path;  // the next mission load keeps the mission's own script
    Log("coop: SetMissionPath \"%s\" from %p (%s)%s%s\n", path ? path : "(null)", ret,
        network ? "network start" : "other", use != path ? " -> " : "", use != path ? use : "");
    g_set_path(game, use);
    // After the path is set (the setup below looks the mission up by it).
    if (g_own_script && Campaign()) {
        // A co-op host's campaign: the campaign launch's mission setup, and
        // the mission's name for the joiners (they run the same setup in
        // their copy of the campaign).
        void* shell = *reinterpret_cast<void**>(0x0103D850);
        CoopShareAnnounceStart(mission);
        if (RunCampaignSetup(mission)) {
            // The lancemates: the campaign start adds one vehicle per
            // lancemate in the campaign's lance (campaign+0x40) with
            // game->0x00529A60(); the network start only sends the player's.
            static const unsigned char kLance[] = {0x6A, 0xFF, 0x68, 0xA0, 0x76, 0x76, 0x00,
                                                   0x64, 0xA1, 0x00, 0x00, 0x00, 0x00};
            void* lance = reinterpret_cast<void*>(0x00529A60);
            if (CoopLance() && memcmp(lance, kLance, sizeof(kLance)) == 0) {
                using AddLance_t = void(__thiscall*)(void* game);
                // The local player's index (the campaign start reads it from
                // [0x0103B60C]+0x28 / [0x0103B608]+0x28); the lance add uses
                // roster positions 0.. as slot indices.
                const unsigned char* a = *reinterpret_cast<unsigned char**>(0x0103B60C);
                const unsigned char* b = *reinterpret_cast<unsigned char**>(0x0103B608);
                Log("coop: local player index %d / %d\n", a ? a[0x28] : -1, b ? b[0x28] : -1);
                for (int s = 0; s < 6; ++s) {
                    const unsigned char* slot =
                        static_cast<unsigned char*>(game) + 0x20BCBC + s * 0x22AC;
                    const unsigned* d = reinterpret_cast<const unsigned*>(slot);
                    Log("coop:   slot %d: %08X %08X %08X %08X %08X %08X %08X %08X | +210 %02X %02X "
                        "%02X %02X\n",
                        s, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], slot[0x210],
                        slot[0x211], slot[0x212], slot[0x213]);
                }
                // The lance add uses roster positions as slot indices (player
                // 0, lancemates 1..), but in a network game the host is a
                // connection slot too (index 1 when hosting). Shift lancemates
                // that land on or above the host's slot up by one, and give
                // the host's slot back its contents from before the add.
                const int host = a ? a[0x28] : 0;
                const size_t kSlot = 0x22AC;
                const int kSlots = 16;
                unsigned char* slots = static_cast<unsigned char*>(game) + 0x20BCBC;
                // Snapshot every slot, add the lance, then move each added
                // lancemate (slot+0x210 == 1) to the free slots after the
                // host's, and give the slots it used back their contents.
                static unsigned char before[16][0x22AC];
                static unsigned char moved[16][0x22AC];
                memcpy(before, slots, sizeof(before));
                memset(g_joiner_key, 0, sizeof(g_joiner_key));
                memset(g_slot_key, 0, sizeof(g_slot_key));
                Log("coop: adding the campaign lance (0x00529A60) ...\n");
                reinterpret_cast<AddLance_t>(lance)(game);
                Log("coop: campaign lance added\n");
                int count = 0;
                int from[16];
                for (int s = 0; s < kSlots; ++s) {
                    if (slots[s * kSlot + 0x210] == 1 && before[s][0x210] != 1) {
                        memcpy(moved[count], slots + s * kSlot, kSlot);
                        from[count++] = s;
                        memcpy(slots + s * kSlot, before[s], kSlot);
                    }
                }
                // Joined players replace lancemates: one AI lancemate fewer
                // per player connected besides the host. A connection record
                // is game+0x3530 + i*0x2098 (byte +0 connected, +2 ready; the
                // lobby's GetPlayerConnectionReady 0x00511B20).
                // The last lancemates in the roster make room; each joined
                // player gets the campaign 'Mech of the one it replaces.
                int joined = 0;
                for (int i = 0; i < kSlots; ++i) {
                    const unsigned char* c =
                        static_cast<unsigned char*>(game) + 0x3530 + i * 0x2098;
                    if (c[0] && i != host && joined < count) {
                        const int replaced = count - 1 - joined;
                        g_joiner_key[i] = g_slot_key[from[replaced]];
                        ++joined;
                        Log("coop: player connection %d (ready %d) replaces lancemate %d "
                            "('Mech %08X)\n",
                            i, c[2], replaced, g_joiner_key[i]);
                    }
                }
                if (joined) {
                    Log("coop: %d of %d lancemates stay out for joined players\n", joined, count);
                    count -= joined;
                }
                // Joined players take the connection slots after the host's
                // (and their requests may not have arrived yet), so the
                // lancemates go into the highest slots, from the top down.
                int next = kSlots - 1;
                for (int k = 0; k < count; ++k) {
                    // The next slot that was empty (no request) before the add.
                    while (next > host &&
                           *reinterpret_cast<void* const*>(before[next]) != nullptr) {
                        --next;
                    }
                    if (next <= host) {
                        Log("coop: no free slot for lancemate %d\n", k);
                        break;
                    }
                    memcpy(slots + next * kSlot, moved[k], kSlot);
                    Log("coop: lancemate from slot %d placed in slot %d (host slot %d)\n",
                        from[k], next, host);
                    --next;
                }
                for (int s = 0; s < kSlots; ++s) {
                    void* request = *reinterpret_cast<void* const*>(slots + s * kSlot);
                    if (request) {
                        Log("coop:   slot %d after: request %p flags %02X\n", s, request,
                            slots[s * kSlot + 0x210]);
                        LogVehicleRequest(s, request);
                    }
                }
            }
            // The host's campaign 'Mech: the campaign start sends the player's
            // vehicle with game->0x00529700(), built from the shell's campaign
            // 'Mech (shell+0x4098C name, +0x40990 variant, +0x40994) and the
            // lance commander; the network start sends the lobby's choice
            // (0x005290F0, from the lobby list shell+0x40EF8). 0x00529700
            // submits it for the local player's index ([0x0103B608]+0x28).
            static const unsigned char kPlayer[] = {0x6A, 0xFF, 0x68, 0x80, 0x76, 0x76, 0x00,
                                                    0x64, 0xA1, 0x00, 0x00, 0x00, 0x00};
            void* player = reinterpret_cast<void*>(0x00529700);
            if (CoopMech() && memcmp(player, kPlayer, sizeof(kPlayer)) == 0) {
                unsigned char* sh = static_cast<unsigned char*>(shell);
                Log("coop: lobby 'Mech key (shell+0x4097C) %08X\n",
                    *reinterpret_cast<unsigned*>(sh + 0x4097C));
                LogDbEntry(*reinterpret_cast<unsigned*>(sh + 0x4097C));
                const char* mech = *reinterpret_cast<const char**>(sh + 0x4098C);
                const char* variant = *reinterpret_cast<const char**>(sh + 0x40990);
                const unsigned char* b = *reinterpret_cast<unsigned char**>(0x0103B608);
                const int index = b ? b[0x28] : 0;
                unsigned char* slot =
                    static_cast<unsigned char*>(game) + 0x20BCBC + index * 0x22AC;
                Log("coop: campaign 'Mech \"%s\" variant \"%s\" (+0x40994 %02X), game+0x352C %d, "
                    "slot %d request %p\n",
                    mech && !IsBadReadPtr(mech, 1) ? mech : "?",
                    variant && !IsBadReadPtr(variant, 1) ? variant : "?", sh[0x40994],
                    *reinterpret_cast<int*>(static_cast<unsigned char*>(game) + 0x352C), index,
                    *reinterpret_cast<void**>(slot));
                // Its 'Mech key is the lance commander's campaign 'Mech; the
                // slot request hook sends it in the archive form.
                using SendPlayer_t = void(__thiscall*)(void* game);
                reinterpret_cast<SendPlayer_t>(player)(game);
                // Each joined player gets the 'Mech of the lancemate it
                // replaces, submitted the same way ([0][key], rewritten to
                // the archive form by Hook_PlayerRequest); its lobby choice
                // is replaced.
                for (int i = 0; i < 16; ++i) {
                    if (!g_joiner_key[i] || !g_player_request) {
                        continue;
                    }
                    std::vector<unsigned char> bytes(5, 0);
                    memcpy(&bytes[1], &g_joiner_key[i], 4);
                    unsigned char view[0x40];
                    MakeView(view, bytes);
                    const bool ok = Hook_PlayerRequest(game, nullptr, i, view);
                    Log("coop: joined player %d gets the lancemate's 'Mech %08X: %s\n", i,
                        g_joiner_key[i], ok ? "accepted" : "refused");
                    // The connection record's request, which goes to the
                    // other players (the joined player's own included).
                    if (g_set_connection_request) {
                        unsigned char again[0x40];
                        MakeView(again, bytes);
                        Hook_SetConnectionRequest(game, nullptr, i, again);
                    }
                }
                Log("coop: campaign 'Mech sent: slot %d request %p flags %02X, game+0x352C %d\n",
                    index, *reinterpret_cast<void**>(slot), slot[0x210],
                    *reinterpret_cast<int*>(static_cast<unsigned char*>(game) + 0x352C));
            }
        } else {
            Log("coop: campaign mission setup skipped (no shell or bytes differ)\n");
        }
    }
    Log("coop: campaign %p, shell mode %d\n", Campaign(),
        *reinterpret_cast<unsigned char**>(0x0103D850)
            ? *reinterpret_cast<int*>(*reinterpret_cast<unsigned char**>(0x0103D850) + 0x24)
            : -99);
}

// Mission load (3.1c 0x006099B0) picks the mission's controller script. The
// script named by the mission (e.g. Eaton01_MercAlley.abl: story, dialogue,
// objectives) is used unless the game has network settings (game+0x50); then
// it is replaced by the game type's (<map>_<type>.abl or Stock_<type>.abl):
//   mov esi,[edx+50h]; test esi,esi; je <load script>; ...
// The stub takes the single-player branch while g_own_script is set.
__declspec(naked) void StubScriptChoice() {
    __asm {
        cmp byte ptr [g_own_script], 0
        jne own
        test esi, esi
        je own
        jmp dword ptr [g_script_continue]
    own:
        jmp dword ptr [g_script_load]
    }
}

void InstallScriptChoice() {
    // mov esi,[edx+50h]; test esi,esi; je rel32; mov eax,[eax+0Ch];
    // xor eax,85739531h; mov cl,[eax+17h]
    unsigned char* site = FindUnique(
        "mission_script_choice",
        "8B 72 50 85 F6 0F 84 ?? ?? ?? ?? 8B 40 0C 35 31 95 73 85 8A 48 17");
    if (!site) {
        return;
    }
    unsigned char* test = site + 3;  // test esi,esi (2) + je rel32 (6)
    g_script_continue = test + 8;
    g_script_load = test + 8 + *reinterpret_cast<int*>(test + 4);
    unsigned char code[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const int rel = static_cast<int>(reinterpret_cast<unsigned char*>(&StubScriptChoice) -
                                     (test + 5));
    memcpy(code + 1, &rel, 4);
    const bool ok = WriteCode(test, code, sizeof(code));
    Log("coop: mission script choice %s (load %p)\n", ok ? "patched" : "FAILED", g_script_load);
}

// A 'Mech's AI (vehicle+0x2D4; PlayerAI for the player's) is created at
// mission start (3.1c 0x00554ED0) only when the game is not networked
// (game+0xC -> +0x17 == 0):
//   mov edx,[eax+0Ch]; xor edx,85739531h; cmp [edx+17h],bl; jne <skip>;
//   cmp [ebp+5B8h],bl
// A campaign story script hands the player's 'Mech to its AI (e.g. for the
// intro), and VehicleInterface::ExecutionStateEngine state 6 then calls
// vehicle+0x2D4 -> null. The stub creates the AI while g_own_script is set.
void* g_ai_continue = nullptr;
void* g_ai_skip = nullptr;

__declspec(naked) void StubAiGate() {
    __asm {
        cmp byte ptr [g_own_script], 0
        jne create
        cmp byte ptr [edx+17h], bl
        jne skip
    create:
        jmp dword ptr [g_ai_continue]
    skip:
        jmp dword ptr [g_ai_skip]
    }
}

// MW4Shell::InitMPScreen (3.1c 0x00507FE0), run when the network hosting
// screens open, deletes the loaded campaign (globals+0x44):
//   mov [esi+409A0h],eax; mov eax,[..]; mov edx,[..]; mov ecx,[eax]; xor ecx,edx;
//   mov eax,[ecx+44h]; mov edx,eax; xor edx,85739531h; je <keep>; ... delete
// A co-op game keeps its campaign (the mission result goes to it at the end).
// The teardown's first instruction (mov eax,[imm32]) jumps to a stub that
// skips the teardown while KeepSinglePlayer() holds: coop_mission set, or a
// co-op launch under way. Other network games tear down as before.
bool __cdecl KeepSinglePlayer() {
    return g_mission[0] != 0 || CoopShareLaunchActive();
}

void* g_keep_addr = nullptr;      // the original instruction's operand
void* g_keep_continue = nullptr;  // after it
void* g_keep_end = nullptr;       // the function's end
unsigned char g_keep_now = 0;

__declspec(naked) void StubKeepCampaign() {
    __asm {
        pushad
        call KeepSinglePlayer
        mov byte ptr [g_keep_now], al
        popad
        cmp byte ptr [g_keep_now], 0
        jne keep
        mov eax, dword ptr [g_keep_addr]
        mov eax, dword ptr [eax]
        jmp dword ptr [g_keep_continue]
    keep:
        jmp dword ptr [g_keep_end]
    }
}

void InstallKeepCampaign() {
    unsigned char* site = FindUnique(
        "mp_screen_campaign_delete",
        "89 86 A0 09 04 00 A1 ?? ?? ?? ?? 8B 15 ?? ?? ?? ?? 8B 08 33 CA 8B 41 44 8B D0 81 F2 31 "
        "95 73 85 74");
    if (!site) {
        return;
    }
    // The teardown that follows deletes every single-player object: globals
    // +0x44 (campaign), +0x30, +0x3C, +0x34, +0x38 and the campaign's mission
    // state at 0x011D4840..0x011D484C. Jump from its start (site+6) to the
    // function's end: pop esi; mov eax,1; pop ebx; ret.
    unsigned char* start = site + 6;
    unsigned char* end = nullptr;
    static const unsigned char kEnd[] = {0x5E, 0xB8, 0x01, 0x00, 0x00, 0x00, 0x5B, 0xC3};
    for (unsigned char* p = start; p < start + 0x200; ++p) {
        if (memcmp(p, kEnd, sizeof(kEnd)) == 0) {
            end = p;
            break;
        }
    }
    if (!end) {
        Log("coop: network screens keep the campaign: end not found\n");
        return;
    }
    if (start[0] != 0xA1) {
        Log("coop: network screens keep the campaign: unexpected instruction\n");
        return;
    }
    memcpy(&g_keep_addr, start + 1, 4);
    g_keep_continue = start + 5;
    g_keep_end = end;
    unsigned char code[5] = {0xE9};
    const int rel = static_cast<int>(reinterpret_cast<unsigned char*>(&StubKeepCampaign) -
                                     (start + 5));
    memcpy(code + 1, &rel, 4);
    const bool ok = WriteCode(start, code, sizeof(code));
    Log("coop: network screens keep the single-player state in co-op (%p -> %p): %s\n", start,
        end, ok ? "patched" : "FAILED");
}

// MWMission's update (0x0060AA90) runs the host's network rules when the game
// is networked: cmp byte [edi+17h],1; jne <skip>; cmp [esi+60h],ebp; je ...
// They recycle a game with fewer than 2 players for 60 s, start the round when
// 2 or more players (lancemates count) have been in for 5 s (0x0060DAC0), and
// end the game on its time or frag limit. A co-op mission ends through its own
// script, so the stub skips them while g_own_script is set.
//
// Joined players wait for the round start before they can move: the game's
// 0x0053ECE0 (game) sets the round-started flag, runs the mission's round
// start (vtable +0xAC) and sends message 0x3B to every connection in the
// game (game+0x3534 + i*0x2098) except the host's. The co-op stub calls it
// once, 5 s after a joined player is in the game, and skips the rest (the
// team scoring 0x0060DAC0 crashed with lancemates).
void* g_rules_continue = nullptr;
void* g_rules_skip = nullptr;

void __cdecl CoopRoundStart(unsigned char* game, unsigned char* mission /* game+0x50 */) {
    static unsigned char* s_mission = nullptr;
    static DWORD s_seen = 0;
    static bool s_started = false;
    if (mission != s_mission) {
        s_mission = mission;
        s_seen = 0;
        s_started = false;
    }
    if (s_started || !game || !mission || IsBadReadPtr(mission + 0x60, 4) ||
        *reinterpret_cast<int*>(mission + 0x60) == 0) {
        return;
    }
    const unsigned char* local = *reinterpret_cast<unsigned char**>(0x0103B60C);
    const int host = local ? local[0x28] : -1;
    int joined = 0;
    for (int i = 0; i < 16; ++i) {
        if (i != host && game[0x3534 + i * 0x2098]) {
            ++joined;
        }
    }
    if (!joined) {
        s_seen = 0;
        return;
    }
    const DWORD now = GetTickCount();
    if (!s_seen) {
        s_seen = now;
        Log("coop: %d joined player(s) in the game; round start in 5 s\n", joined);
        return;
    }
    if (now - s_seen < 5000) {
        return;
    }
    s_started = true;
    Log("coop: round start (0x0053ECE0) for %d joined player(s)\n", joined);
    using RoundStart_t = void(__thiscall*)(void* game);
    reinterpret_cast<RoundStart_t>(0x0053ECE0)(game);
    Log("coop: round started; mission+0x60 now %d\n", *reinterpret_cast<int*>(mission + 0x60));
}

// [debug] coop_win=<s> (test aid): the host ends the co-op mission as won
// s seconds after it starts, as the script's EndMission(1, 3) would: the
// script ops (0x005724F5) call mission->SetEndDelay(delay) and then
// mission->SetResult(result == 1). The update's ebx is the mission (this);
// esi is the game's network settings (game+0x50).
//
// The joiner (a client: its mission start does not go through
// SetMissionPath, so this runs for every networked mission):
// - On its first mission frame, with a campaign loaded (its copy of the
//   host's), it runs the campaign mission setup for the mission the host
//   announced, as the host did before loading.
// - When the host's mission ends (the host's end notice, coopshare.cpp), it
//   ends its own as the script's EndMission would, with the host's delay
//   less 2 s (at least 0.5 s), so it leaves the session before the host
//   does. A client's mission never runs the end countdown (the check at
//   0x0060B033 is the host's only); g_joiner_end lets it through, so the
//   joiner's mission end hands the result to its campaign (0x00623FD0) and
//   stops at 0x0060B2A8 like the host's: its own debriefing, or the main
//   menu without a campaign.
volatile bool g_joiner_end = false;

void __cdecl CoopMissionTick(unsigned char* game, unsigned char* mission) {
    if (!game || !mission) {
        return;
    }
    using SetEndDelay_t = void(__thiscall*)(void* mission, float seconds);
    using SetResult_t = void(__thiscall*)(void* mission, bool won);
    // Through the hooks when they are installed (they log).
    SetEndDelay_t delay = reinterpret_cast<SetEndDelay_t>(0x0060F370);
    SetResult_t result = reinterpret_cast<SetResult_t>(0x0060EBD0);
    if (!game[0x16]) {
        static unsigned char* s_joined = nullptr;
        if (mission != s_joined) {
            s_joined = mission;
            g_joiner_end = false;
            char name[64] = {};
            const char* path = reinterpret_cast<const char*>(game + 0x20ACB8);
            Log("coop: joiner mission start: path \"%.80s\", campaign %p\n",
                IsBadReadPtr(path, 1) ? "?" : path, Campaign());
            if (Campaign() && CoopShareStartMission(name, sizeof(name))) {
                RunCampaignSetup(name);
            }
        }
        bool won = false;
        unsigned ms = 0;
        if (!g_joiner_end && CoopShareTakeEnd(&won, &ms)) {
            const float seconds = ms > 2500 ? (ms - 2000) / 1000.0f : 0.5f;
            Log("coop: the host's mission ended (%s): ending this one in %.1f s\n",
                won ? "won" : "lost", seconds);
            g_joiner_end = true;
            delay(mission, seconds);
            result(mission, won);
        }
        return;
    }
    static unsigned char* s_mission = nullptr;
    static DWORD s_start = 0;
    static bool s_done = false;
    const int seconds = GetConfig().debug_coop_win;
    if (seconds <= 0 || !g_own_script) {
        return;  // forced win off, or not a co-op mission
    }
    if (mission != s_mission) {
        s_mission = mission;
        s_start = GetTickCount();
        s_done = false;
        Log("coop: forced win (debug) in %d s\n", seconds);
    }
    if (s_done || GetTickCount() - s_start < static_cast<DWORD>(seconds) * 1000) {
        return;
    }
    s_done = true;
    Log("coop: forced win (debug): EndMission(won, 3 s)\n");
    delay(mission, 3.0f);
    result(mission, true);
}

__declspec(naked) void StubNetworkRules() {
    __asm {
        pushad
        push ebx
        push edi
        call CoopMissionTick
        add esp, 8
        popad
        cmp byte ptr [g_own_script], 0
        jne own
        cmp byte ptr [edi+17h], 1
        jne skip
        jmp dword ptr [g_rules_continue]
    own:
        pushad
        push esi
        push edi
        call CoopRoundStart
        add esp, 8
        popad
    skip:
        jmp dword ptr [g_rules_skip]
    }
}

// The mission end countdown runs on the host only:
//   mov edx,[eax+0Ch]; xor edx,85739531h; mov al,[edx+16h]; test al,al; je <skip>
// The stub also lets a co-op joiner's mission through once it has the host's
// result (g_joiner_end).
void* g_end_continue = nullptr;
void* g_end_skip = nullptr;

__declspec(naked) void StubEndGate() {
    __asm {
        cmp byte ptr [g_joiner_end], 0
        jne go
        cmp byte ptr [edx+16h], 0
        je skip
    go:
        jmp dword ptr [g_end_continue]
    skip:
        jmp dword ptr [g_end_skip]
    }
}

void InstallEndGate() {
    unsigned char* site = FindUnique(
        "mission_end_gate",
        "8A 83 E8 21 00 00 84 C0 0F 84 ?? ?? ?? ?? 8B 0D ?? ?? ?? ?? 8B 15 ?? ?? ?? ?? 8B 01 "
        "33 C2 8B 50 0C 81 F2 31 95 73 85 8A 42 16 84 C0 0F 84");
    if (!site) {
        return;
    }
    unsigned char* gate = site + 39;  // mov al,[edx+16h] (3) test al,al (2) je rel32 (6)
    g_end_continue = gate + 11;
    g_end_skip = gate + 11 + *reinterpret_cast<int*>(gate + 7);
    unsigned char code[11] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    const int rel = static_cast<int>(reinterpret_cast<unsigned char*>(&StubEndGate) - (gate + 5));
    memcpy(code + 1, &rel, 4);
    const bool ok = WriteCode(gate, code, sizeof(code));
    Log("coop: mission end gate %s (skip %p)\n", ok ? "patched" : "FAILED", g_end_skip);
}

void InstallNetworkRulesGate() {
    unsigned char* site = FindUnique("mission_network_rules",
                                     "80 7F 17 01 0F 85 ?? ?? ?? ?? 39 6E 60 0F 84");
    if (!site) {
        return;
    }
    g_rules_continue = site + 10;
    g_rules_skip = site + 10 + *reinterpret_cast<int*>(site + 6);
    unsigned char code[10] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90};
    const int rel = static_cast<int>(reinterpret_cast<unsigned char*>(&StubNetworkRules) -
                                     (site + 5));
    memcpy(code + 1, &rel, 4);
    const bool ok = WriteCode(site, code, sizeof(code));
    Log("coop: mission network rules gate %s (skip %p)\n", ok ? "patched" : "FAILED",
        g_rules_skip);
}

void InstallAiGate() {
    unsigned char* site = FindUnique(
        "mission_ai_gate",
        "8B 50 0C 81 F2 31 95 73 85 38 5A 17 0F 85 ?? ?? ?? ?? 38 9D B8 05 00 00");
    if (!site) {
        return;
    }
    unsigned char* cmp = site + 9;  // cmp [edx+17h],bl (3) + jne rel32 (6)
    g_ai_continue = cmp + 9;
    g_ai_skip = cmp + 9 + *reinterpret_cast<int*>(cmp + 5);
    unsigned char code[9] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
    const int rel = static_cast<int>(reinterpret_cast<unsigned char*>(&StubAiGate) - (cmp + 5));
    memcpy(code + 1, &rel, 4);
    const bool ok = WriteCode(cmp, code, sizeof(code));
    Log("coop: mission AI gate %s (skip %p)\n", ok ? "patched" : "FAILED", g_ai_skip);
}

// Mission end trace (coop_trace). The script's EndMission(won, delay) and the
// engine's own rules end a mission through the mission object:
//   SetEndDelay(float seconds)  3.1c 0x0060F370
//   SetResult(bool won)         3.1c 0x0060EBD0 (mission+0x2254)
using SetEndDelay_t = void(__thiscall*)(void* mission, float seconds);
using SetResult_t = void(__thiscall*)(void* mission, bool won);
SetEndDelay_t g_set_end_delay = nullptr;
SetResult_t g_set_result = nullptr;

float g_last_end_delay = 0;  // the latest SetEndDelay (the script's EndMission delay)

void __fastcall Hook_SetEndDelay(void* mission, void*, float seconds) {
    g_last_end_delay = seconds;
    Log("coop: mission end delay %.1f s from %p\n", seconds, _ReturnAddress());
    g_set_end_delay(mission, seconds);
}

// The loaded campaign (null outside a campaign). The game's globals are
// reached through [[0x103B0BC]] ^ [0x103B0B8]; their +0x44 holds the campaign
// XOR 0x85739531. At a mission's end 0x0060B263 hands the result to it
// (0x00623FD0: pay, salvage, ratings) when it is there.
void* Campaign() {
    const uintptr_t holder = *reinterpret_cast<uintptr_t*>(0x0103B0BC);
    if (!holder) {
        return nullptr;
    }
    const uintptr_t globals =
        *reinterpret_cast<uintptr_t*>(holder) ^ *reinterpret_cast<uintptr_t*>(0x0103B0B8);
    if (!globals || IsBadReadPtr(reinterpret_cast<void*>(globals + 0x44), 4)) {
        return nullptr;
    }
    // No campaign is the key itself (0 ^ key); a game that never had one may
    // also hold a raw 0, which would decode to the key.
    const uintptr_t raw = *reinterpret_cast<uintptr_t*>(globals + 0x44);
    void* campaign = reinterpret_cast<void*>(raw ^ 0x85739531u);
    if (!raw || !campaign || IsBadReadPtr(campaign, 0x50)) {
        return nullptr;
    }
    return campaign;
}

volatile DWORD g_result_thread = 0;  // thread that set the mission result (the game's)
volatile DWORD g_result_tick = 0;

void __fastcall Hook_SetResult(void* mission, void*, bool won) {
    g_result_thread = GetCurrentThreadId();
    g_result_tick = GetTickCount();
    Log("coop: mission result %s from %p (campaign %p)\n", won ? "won" : "lost",
        _ReturnAddress(), Campaign());
    g_set_result(mission, won);
    // A co-op host tells its joiners (they end their missions and leave the
    // session before the host does).
    if (g_own_script && Campaign()) {
        CoopShareAnnounceEnd(won, g_last_end_delay);
    }
}

// MWApplication::EnterStoppingGameState (vtable slot 20) and
// EnterRecyclingGameState (slot 22) leave a mission for the menus. Log the
// code addresses on the stack to find which rule ended it.
using AppState_t = void(__thiscall*)(void* app, int arg);  // all ret 4
AppState_t g_enter_stopping = nullptr;
AppState_t g_enter_recycling = nullptr;

void LogStack(const char* what) {
    void** sp = reinterpret_cast<void**>(_AddressOfReturnAddress());
    char line[512];
    int n = sprintf_s(line, "coop: %s, stack:", what);
    int found = 0;
    for (int i = 0; i < 400 && found < 14; ++i) {
        const uintptr_t v = reinterpret_cast<uintptr_t>(sp[i]);
        if (v >= 0x401000 && v < 0x76A000) {
            n += sprintf_s(line + n, sizeof(line) - n, " %08X", static_cast<unsigned>(v));
            ++found;
        }
    }
    Log("%s\n", line);
}

void __fastcall Hook_EnterStopping(void* app, void*, int arg) {
    LogStack("EnterStoppingGameState");
    g_enter_stopping(app, arg);
}

void __fastcall Hook_EnterRecycling(void* app, void*, int arg) {
    LogStack("EnterRecyclingGameState");
    g_enter_recycling(app, arg);
}

// Slot 11 (0x00524E80) sets app+0x15, the stop request the mission loop
// (0x004C7630) acts on.
AppState_t g_request_stop = nullptr;

// MWMission's update (0x0060AA90) recycles a network game that has had fewer
// than 2 players for 60 s (call at 0x0060ACC2). A co-op host plays alone
// until friends drop in, so the co-op mission skips it.
void __fastcall Hook_RequestStop(void* app, void*, int arg) {
    void* ret = _ReturnAddress();
    if (g_own_script && reinterpret_cast<uintptr_t>(ret) == 0x0060ACC5) {
        static int skipped = 0;
        if (skipped++ < 3) {
            Log("coop: idle recycle skipped\n");
        }
        return;
    }
    LogStack("RequestStop");
    if ((g_own_script || g_joiner_end) && reinterpret_cast<uintptr_t>(ret) == 0x0060B2AB) {
        // The mission's own result ended it (0x0060B2A8, after the campaign
        // got the result). The end-game handler (slot 6, 0x0052F260) recycles
        // a network game to the scoreboard unless the stop argument
        // (app+0xCE) is set; then it stops like a single-player game. The
        // menus then open GetStartScreen's pick (0x00502900): with the shell's
        // mode (shell+0x24; 0 campaign, 2 Instant Action, 3 network) set to
        // campaign, that is the post-mission screen.
        // Without a campaign (a joiner that did not open one) the shell mode
        // stays and GetStartScreen picks MAINMENU.
        unsigned char* shell = *reinterpret_cast<unsigned char**>(0x0103D850);
        if (shell && Campaign()) {
            Log("coop: co-op mission end: stop (not recycle), shell mode %d -> 0\n",
                *reinterpret_cast<int*>(shell + 0x24));
            *reinterpret_cast<int*>(shell + 0x24) = 0;
        }
        CoopShareLaunchDone();
        g_request_stop(app, 1);
        return;
    }
    g_request_stop(app, arg);
}

void InstallStateTrace() {
    // Recon only: MWApplication's 3.1c vtable is at 0x00792AC0 (slots
    // 0x00526140/0x00526340); checked before use.
    void** vt = reinterpret_cast<void**>(0x00792AC0);
    if (reinterpret_cast<uintptr_t>(vt[11]) != 0x00524E80 ||
        reinterpret_cast<uintptr_t>(vt[20]) != 0x00526140 ||
        reinterpret_cast<uintptr_t>(vt[22]) != 0x00526340) {
        Log("coop: state trace skipped (vtable mismatch)\n");
        return;
    }
    g_enter_stopping = reinterpret_cast<AppState_t>(vt[20]);
    g_enter_recycling = reinterpret_cast<AppState_t>(vt[22]);
    void* a = reinterpret_cast<void*>(&Hook_EnterStopping);
    void* b = reinterpret_cast<void*>(&Hook_EnterRecycling);
    g_request_stop = reinterpret_cast<AppState_t>(vt[11]);
    void* c = reinterpret_cast<void*>(&Hook_RequestStop);
    const bool ok = WriteCode(&vt[20], &a, sizeof(a)) && WriteCode(&vt[22], &b, sizeof(b)) &&
                    WriteCode(&vt[11], &c, sizeof(c));
    Log("coop: state trace %s\n", ok ? "ok" : "FAILED");
}

// Exit trace: first-chance exceptions (logged, then passed on) and the
// process exit. A global's destructor runs in DLL_PROCESS_DETACH on the thread
// that called ExitProcess, so its stack shows the caller; TerminateProcess
// skips it.
void LogStackFrom(const char* what, void** sp) {
    char line[512];
    int n = sprintf_s(line, "coop: %s, stack:", what);
    int found = 0;
    for (int i = 0; i < 600 && found < 16; ++i) {
        if (IsBadReadPtr(sp + i, sizeof(void*))) {
            break;
        }
        const uintptr_t v = reinterpret_cast<uintptr_t>(sp[i]);
        if (v >= 0x401000 && v < 0x76A000) {
            n += sprintf_s(line + n, sizeof(line) - n, " %08X", static_cast<unsigned>(v));
            ++found;
        }
    }
    Log("%s\n", line);
}

volatile LONG g_watch_hits = 0;

// gos_Free (3.1c 0x006FAC90, stdcall, 1 argument): log frees of the
// campaign's mission state ([campaign+0x34]) and its current mission record
// ([that+0x48]) with the caller's stack.
using Free_t = void(__stdcall*)(void* p);
Free_t g_free = nullptr;
void* volatile g_watch_free[2] = {};

void __stdcall Hook_Free(void* p) {
    if (p && (p == g_watch_free[0] || p == g_watch_free[1])) {
        char what[96];
        sprintf_s(what, "freed %s %p", p == g_watch_free[0] ? "campaign+0x34 object"
                                                            : "mission record", p);
        LogStackFrom(what, reinterpret_cast<void**>(_AddressOfReturnAddress()));
    }
    g_free(p);
}

LONG CALLBACK CoopExceptionLog(EXCEPTION_POINTERS* info) {
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_SINGLE_STEP && (info->ContextRecord->Dr6 & 1)) {
        // The campaign slot's data breakpoint (CampaignWatch): EIP is the
        // instruction after the write.
        info->ContextRecord->Dr6 = 0;
        if (InterlockedIncrement(&g_watch_hits) <= 10) {
            char what[96];
            sprintf_s(what, "campaign slot written before %08lX -> %p",
                      static_cast<unsigned long>(info->ContextRecord->Eip), Campaign());
            LogStackFrom(what, reinterpret_cast<void**>(info->ContextRecord->Esp));
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && (info->ContextRecord->Dr6 & 4)) {
        info->ContextRecord->Dr6 = 0;
        static volatile LONG hits = 0;
        if (InterlockedIncrement(&hits) <= 20) {
            char what[128];
            sprintf_s(what, "campaign+0x34 = %08X before %08lX",
                      *reinterpret_cast<const unsigned*>(info->ContextRecord->Dr2),
                      static_cast<unsigned long>(info->ContextRecord->Eip));
            LogStackFrom(what, reinterpret_cast<void**>(info->ContextRecord->Esp));
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && (info->ContextRecord->Dr6 & 2)) {
        // DR1: the game's flag dword +0x14..+0x17 (+0x15 stop request,
        // +0x16, +0x17 networked).
        info->ContextRecord->Dr6 = 0;
        static volatile LONG hits = 0;
        if (InterlockedIncrement(&hits) <= 30) {
            const unsigned char* f = reinterpret_cast<const unsigned char*>(info->ContextRecord->Dr1);
            char what[128];
            sprintf_s(what, "game flags +14..17 = %02X %02X %02X %02X before %08lX", f[0], f[1],
                      f[2], f[3], static_cast<unsigned long>(info->ContextRecord->Eip));
            LogStackFrom(what, reinterpret_cast<void**>(info->ContextRecord->Esp));
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code < 0xC0000000 || code == 0xE06D7363) {
        return EXCEPTION_CONTINUE_SEARCH;  // only errors (access violation, ...)
    }
    // Only faults in the game or this DLL: IsBadReadPtr probes fault inside
    // system DLLs and are handled there; they would use up the log budget.
    HMODULE origin = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(info->ExceptionRecord->ExceptionAddress),
                            &origin) ||
        (origin != GetModuleHandleW(nullptr) && origin != reinterpret_cast<HMODULE>(&__ImageBase))) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    static volatile LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 20) {
        char what[96];
        sprintf_s(what, "exception %08lX at %p (thread %lu)", code,
                  info->ExceptionRecord->ExceptionAddress, GetCurrentThreadId());
        LogStackFrom(what, reinterpret_cast<void**>(info->ContextRecord->Esp));
        const CONTEXT* c = info->ContextRecord;
        Log("coop:   eax=%08lX ebx=%08lX ecx=%08lX edx=%08lX esi=%08lX edi=%08lX ebp=%08lX "
            "esp=%08lX\n",
            c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
        const DWORD* sp = reinterpret_cast<const DWORD*>(c->Esp);
        if (!IsBadReadPtr(sp, 32 * 4)) {
            char line[512];
            int n = sprintf_s(line, "coop:   stack:");
            for (int i = 0; i < 32; ++i) {
                n += sprintf_s(line + n, sizeof(line) - n, " %08lX", sp[i]);
            }
            Log("%s\n", line);
        }
        // The EBP chain.
        char line[512];
        int n = sprintf_s(line, "coop:   ebp chain:");
        const uintptr_t* fp = reinterpret_cast<const uintptr_t*>(c->Ebp);
        for (int k = 0; k < 20 && fp && !IsBadReadPtr(fp, 8); ++k) {
            n += sprintf_s(line + n, sizeof(line) - n, " %08X", static_cast<unsigned>(fp[1]));
            const uintptr_t* up = reinterpret_cast<const uintptr_t*>(fp[0]);
            if (up <= fp) {
                break;
            }
            fp = up;
        }
        Log("%s\n", line);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

struct ExitLog {
    bool armed = false;
    ~ExitLog() {
        if (armed) {
            char what[64];
            sprintf_s(what, "process exit (thread %lu)", GetCurrentThreadId());
            LogStackFrom(what, reinterpret_cast<void**>(_AddressOfReturnAddress()));
        }
    }
} g_exit_log;

// Logs when the campaign is loaded/unloaded, the shell's mode changes, or the
// game loop switches (0x01240974: 0x0052B940 menus, 0x0052EBA0 mission).
// A write data breakpoint (DR0) on the campaign slot in every other thread, so
// the exception log names the code that replaces or clears it.
bool ArmCampaignBreakpoint() {
    const uintptr_t holder = *reinterpret_cast<uintptr_t*>(0x0103B0BC);
    if (!holder) {
        return false;
    }
    const uintptr_t globals =
        *reinterpret_cast<uintptr_t*>(holder) ^ *reinterpret_cast<uintptr_t*>(0x0103B0B8);
    const uintptr_t slot = globals + 0x44;
    const uintptr_t game = *reinterpret_cast<uintptr_t*>(globals + 0x0C) ^ 0x85739531u;
    if (!game) {
        return false;
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    int armed = 0;
    THREADENTRY32 te{sizeof(te)};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() ||
            te.th32ThreadID == GetCurrentThreadId()) {
            continue;
        }
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME,
                              FALSE, te.th32ThreadID);
        if (!t) {
            continue;
        }
        if (SuspendThread(t) != static_cast<DWORD>(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &ctx)) {
                ctx.Dr0 = slot;
                ctx.Dr1 = game + 0x14;
                // L0 + L1, both write, 4 bytes.
                ctx.Dr7 = (ctx.Dr7 & ~0x00FF000Fu) | 1u | 4u | (1u << 16) | (3u << 18) |
                          (1u << 20) | (3u << 22);
                if (SetThreadContext(t, &ctx)) {
                    ++armed;
                }
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    Log("coop: campaign slot %08X and game flags %08X watched in %d threads\n",
        static_cast<unsigned>(slot), static_cast<unsigned>(game + 0x14), armed);
    return armed > 0;
}

// DR2 on one more address (write, 4 bytes) in every other thread.
int ArmWatch2(uintptr_t addr) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return 0;
    }
    int armed = 0;
    THREADENTRY32 te{sizeof(te)};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() ||
            te.th32ThreadID == GetCurrentThreadId()) {
            continue;
        }
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME,
                              FALSE, te.th32ThreadID);
        if (!t) {
            continue;
        }
        if (SuspendThread(t) != static_cast<DWORD>(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &ctx)) {
                ctx.Dr2 = addr;
                ctx.Dr7 = (ctx.Dr7 & ~0x0F000030u) | 0x10u | (1u << 24) | (3u << 26);
                if (SetThreadContext(t, &ctx)) {
                    ++armed;
                }
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    return armed;
}

DWORD WINAPI CampaignWatch(LPVOID) {
    bool armed = false;
    uintptr_t watched_record = 0;
    void* last_campaign = reinterpret_cast<void*>(1);
    int last_mode = -100;
    uintptr_t last_loop = 1;
    int samples = 0;
    DWORD next_sample = 0;
    for (;;) {
        Sleep(200);
        // After a mission result, sample the game thread's position a few
        // times (a freeze after the player's death showed no exception).
        if (g_result_thread && samples < 8 && GetTickCount() - g_result_tick > 3000 &&
            static_cast<LONG>(GetTickCount() - next_sample) >= 0) {
            next_sample = GetTickCount() + 2000;
            ++samples;
            if (HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE,
                                      g_result_thread)) {
                if (SuspendThread(t) != static_cast<DWORD>(-1)) {
                    CONTEXT ctx{};
                    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                    if (GetThreadContext(t, &ctx)) {
                        char what[96];
                        sprintf_s(what, "game thread sample %d at %08lX", samples,
                                  static_cast<unsigned long>(ctx.Eip));
                        LogStackFrom(what, reinterpret_cast<void**>(ctx.Esp));
                        // The EBP chain (frames that keep a frame pointer).
                        char line[512];
                        int n = sprintf_s(line, "coop:   ebp chain:");
                        uintptr_t* fp = reinterpret_cast<uintptr_t*>(ctx.Ebp);
                        for (int k = 0; k < 24 && fp && !IsBadReadPtr(fp, 8); ++k) {
                            n += sprintf_s(line + n, sizeof(line) - n, " %08X",
                                           static_cast<unsigned>(fp[1]));
                            uintptr_t* up = reinterpret_cast<uintptr_t*>(fp[0]);
                            if (up <= fp) {
                                break;
                            }
                            fp = up;
                        }
                        Log("%s\n", line);
                    }
                    ResumeThread(t);
                }
                CloseHandle(t);
            }
        }
        void* campaign = Campaign();
        unsigned char* shell = *reinterpret_cast<unsigned char**>(0x0103D850);
        const int mode = shell ? *reinterpret_cast<int*>(shell + 0x24) : -99;
        const uintptr_t loop = *reinterpret_cast<uintptr_t*>(0x01240974);
        // coop_mission=campaign: remember the campaign's selected mission
        // while the game is not networked (game+0x17 == 0).
        if (_stricmp(g_mission, "campaign") == 0 && campaign && shell) {
            const uintptr_t holder = *reinterpret_cast<uintptr_t*>(0x0103B0BC);
            const uintptr_t globals =
                holder ? *reinterpret_cast<uintptr_t*>(holder) ^
                             *reinterpret_cast<uintptr_t*>(0x0103B0B8)
                       : 0;
            const uintptr_t game =
                globals ? *reinterpret_cast<uintptr_t*>(globals + 0x0C) ^ 0x85739531u : 0;
            const char* name = *reinterpret_cast<const char**>(shell + 0x40970);
            if (game && !*reinterpret_cast<unsigned char*>(game + 0x17) && name &&
                !IsBadReadPtr(name, 1) && name[0] && strncmp(name, g_campaign_mission, 63) != 0) {
                bool ok = true;
                for (int i = 0; i < 63 && name[i]; ++i) {
                    const char c = name[i];
                    ok = ok && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '_');
                }
                if (ok) {
                    strncpy_s(g_campaign_mission, name, 63);
                    Log("coop: campaign mission selected: %s\n", g_campaign_mission);
                }
            }
        }
        if (!armed && *reinterpret_cast<uintptr_t*>(0x01240974) == 0x0052B940) {  // menus up
            armed = ArmCampaignBreakpoint();
        }
        // The campaign's mission state pointer, campaign+0x34 (its +0x48 is
        // the current mission record).
        if (campaign) {
            const uintptr_t sub = reinterpret_cast<uintptr_t>(campaign) + 0x34;
            if (sub != watched_record) {
                watched_record = sub;
                const int n = ArmWatch2(watched_record);
                Log("coop: campaign+0x34 at %08X (now %08X) watched in %d threads\n",
                    static_cast<unsigned>(watched_record),
                    *reinterpret_cast<unsigned*>(watched_record), n);
            }
            const uintptr_t obj = *reinterpret_cast<uintptr_t*>(sub);
            if (obj && !IsBadReadPtr(reinterpret_cast<void*>(obj + 0x48), 4)) {
                void* record = *reinterpret_cast<void**>(obj + 0x48);
                if (g_watch_free[0] != reinterpret_cast<void*>(obj) ||
                    g_watch_free[1] != record) {
                    g_watch_free[0] = reinterpret_cast<void*>(obj);
                    g_watch_free[1] = record;
                    Log("coop: watching frees of %p and record %p\n", g_watch_free[0], record);
                }
            }
        }
        if (campaign != last_campaign || mode != last_mode || loop != last_loop) {
            Log("coop: watch campaign %p, shell mode %d, loop %08X\n", campaign, mode,
                static_cast<unsigned>(loop));
            last_campaign = campaign;
            last_mode = mode;
            last_loop = loop;
        }
    }
}

// Shell callback trace: the shell registers each $$Callback$$ with
// 0x006C2F00(name, impl, ...) (cdecl). The detour gives every callback a
// thunk that logs its name (the first 20 calls per name) before running it.
void* g_register_tramp = nullptr;
unsigned char* g_thunks = nullptr;
size_t g_thunk_used = 0;
const size_t kThunkPool = 64 * 1024;

struct CbCount {
    const char* name;
    int count;
};
CbCount g_cb_counts[1024];
int g_cb_used = 0;

void __cdecl LogCallback(const char* name) {
    int* count = nullptr;
    for (int i = 0; i < g_cb_used; ++i) {
        if (g_cb_counts[i].name == name) {
            count = &g_cb_counts[i].count;
            break;
        }
    }
    if (!count && g_cb_used < 1024) {
        g_cb_counts[g_cb_used] = {name, 0};
        count = &g_cb_counts[g_cb_used++].count;
    }
    if (count && (*count)++ < 20) {
        Log("cb: %s\n", name);
    }
}

void* __cdecl MakeCallbackThunk(const char* name, void* impl) {
    if (!g_thunks) {
        g_thunks = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, kThunkPool, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    }
    if (!g_thunks || !name || !impl || g_thunk_used + 32 > kThunkPool) {
        return impl;
    }
    unsigned char* t = g_thunks + g_thunk_used;
    g_thunk_used += 32;
    unsigned char* p = t;
    *p++ = 0x60;  // pushad
    *p++ = 0x68;  // push name
    memcpy(p, &name, 4);
    p += 4;
    *p++ = 0xB8;  // mov eax, LogCallback
    void* log = reinterpret_cast<void*>(&LogCallback);
    memcpy(p, &log, 4);
    p += 4;
    *p++ = 0xFF;  // call eax
    *p++ = 0xD0;
    *p++ = 0x83;  // add esp, 4
    *p++ = 0xC4;
    *p++ = 0x04;
    *p++ = 0x61;  // popad
    *p++ = 0x68;  // push impl
    memcpy(p, &impl, 4);
    p += 4;
    *p++ = 0xC3;  // ret (jumps to impl with the caller's stack)
    return t;
}

__declspec(naked) void StubRegisterCallback() {
    __asm {
        mov eax, [esp + 4]   // name
        mov ecx, [esp + 8]   // impl
        push ecx
        push eax
        call MakeCallbackThunk
        add esp, 8
        mov [esp + 8], eax
        jmp dword ptr [g_register_tramp]
    }
}

void InstallCallbackTrace() {
    unsigned char* f = reinterpret_cast<unsigned char*>(0x006C2F00);
    // mov eax,[0x01210AB0]; push ebx; push ebp; mov ebp,[esp+0Ch]
    static const unsigned char kReg[] = {0xA1, 0xB0, 0x0A, 0x21, 0x01, 0x53, 0x55,
                                         0x8B, 0x6C, 0x24, 0x0C};
    if (memcmp(f, kReg, sizeof(kReg)) == 0) {
        InstallDetour(f, 5, reinterpret_cast<void*>(&StubRegisterCallback), &g_register_tramp);
    }
    Log("coop: callback trace %s\n", g_register_tramp ? "ok" : "skipped");
}

void InstallEndTrace() {
    InstallCallbackTrace();
    if (HANDLE watch = CreateThread(nullptr, 0, CampaignWatch, nullptr, 0, nullptr)) {
        CloseHandle(watch);
    }
    AddVectoredExceptionHandler(1, CoopExceptionLog);
    g_exit_log.armed = true;
    {
        // push ebp; mov ebp,esp; sub esp,8; push ebx; mov ebx,[ebp+8]; push esi; push edi;
        // test ebx,ebx; je
        unsigned char* f = reinterpret_cast<unsigned char*>(0x006FAC90);
        static const unsigned char kFree[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x53,
                                              0x8B, 0x5D, 0x08, 0x56, 0x57, 0x85, 0xDB};
        if (memcmp(f, kFree, sizeof(kFree)) == 0) {
            InstallDetour(f, 6, reinterpret_cast<void*>(&Hook_Free),
                          reinterpret_cast<void**>(&g_free));
        }
        Log("coop: free trace %s\n", g_free ? "ok" : "skipped");
    }
}

// The mission end (SetEndDelay, SetResult) and the application state hooks:
// the co-op stop (Hook_RequestStop) and the host's end notice depend on them.
void InstallEndHooks() {
    InstallStateTrace();
    // push esi; mov esi,ecx; mov al,[esi+21E8h]; test al,al; jne; lea ecx,[esi+21BCh]
    unsigned char* delay = FindUnique("mission_end_delay",
                                      "56 8B F1 8A 86 E8 21 00 00 84 C0 75 0B 8D 8E BC 21 00 00");
    // mov al,[esp+4]; mov [ecx+2254h],al; ret 4
    unsigned char* result =
        FindUnique("mission_result", "8A 44 24 04 88 81 54 22 00 00 C2 04 00");
    if (delay) {
        InstallDetour(delay, 9, reinterpret_cast<void*>(&Hook_SetEndDelay),
                      reinterpret_cast<void**>(&g_set_end_delay));
    }
    if (result) {
        InstallDetour(result, 10, reinterpret_cast<void*>(&Hook_SetResult),
                      reinterpret_cast<void**>(&g_set_result));
    }
    Log("coop: mission end trace %s/%s\n", g_set_end_delay ? "ok" : "FAILED",
        g_set_result ? "ok" : "FAILED");
}

}  // namespace

void CoopSetCampaignMission(const char* name) {
    char clean[64] = {};
    for (int i = 0; name && i < 63 && name[i]; ++i) {
        const char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_')) {
            Log("coop: campaign mission name \"%.63s\" not usable\n", name);
            return;
        }
        clean[i] = c;
    }
    strcpy_s(g_campaign_mission, clean);
    Log("coop: co-op launch of campaign mission %s\n", g_campaign_mission);
}

// Joined players ready in the network lobby: connection records game+0x3530
// + i*0x2098 (byte +0 connected, +2 ready), the host's own excluded.
int CoopReadyJoiners() {
    const uintptr_t holder = *reinterpret_cast<uintptr_t*>(0x0103B0BC);
    if (!holder) {
        return 0;
    }
    const uintptr_t globals =
        *reinterpret_cast<uintptr_t*>(holder) ^ *reinterpret_cast<uintptr_t*>(0x0103B0B8);
    if (!globals || IsBadReadPtr(reinterpret_cast<void*>(globals + 0x0C), 4)) {
        return 0;
    }
    const unsigned char* game = reinterpret_cast<unsigned char*>(
        *reinterpret_cast<uintptr_t*>(globals + 0x0C) ^ 0x85739531u);
    const unsigned char* local = *reinterpret_cast<unsigned char**>(0x0103B60C);
    if (!game || IsBadReadPtr(game + 0x3530, 16 * 0x2098) || !local) {
        return 0;
    }
    const int host = local[0x28];
    int n = 0;
    for (int i = 0; i < 16; ++i) {
        const unsigned char* c = game + 0x3530 + i * 0x2098;
        n += i != host && c[0] && c[2] ? 1 : 0;
    }
    return n;
}

bool InstallCoopHooks() {
    if (g_installed) {
        return true;
    }
    const Config& config = GetConfig();
    const wchar_t* mission = config.debug_coop_mission;
    for (int i = 0; i < 63 && mission[i]; ++i) {
        const wchar_t c = mission[i];
        if (!((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') ||
              c == L'_')) {
            g_mission[0] = 0;
            break;
        }
        g_mission[i] = static_cast<char>(c);
    }
    if (!config.debug_coop_trace && !g_mission[0] && !config.debug_coop_ui) {
        g_installed = true;
        return true;
    }
    // push ebx; mov ebx,[esp+8]; push esi; mov esi,ecx; push edi; mov edi,ebx;
    // mov byte [esi+352Ah],1; mov eax,[...]
    unsigned char* target = FindUnique(
        "set_mission_path", "53 8B 5C 24 08 56 8B F1 57 8B FB C6 86 2A 35 00 00 01 A1");
    if (!target) {
        return false;  // not unpacked yet; retry
    }
    // The network start: mov edx,[esp+10h]; mov eax,[..]; push edx; ...;
    // xor ecx,85739531h; call SetMissionPath
    unsigned char* site = FindUnique(
        "network_start_set_path",
        "8B 54 24 10 A1 ?? ?? ?? ?? 52 8B 15 ?? ?? ?? ?? 8B 08 33 CA 8B 49 0C 81 F1 31 95 73 85 "
        "E8");
    g_installed = true;
    g_net_return = site ? site + 29 + 5 : nullptr;
    // push ebx; mov ebx,[esp+8]; push esi (6 bytes) are position independent.
    InstallDetour(target, 6, reinterpret_cast<void*>(&Hook_SetMissionPath),
                  reinterpret_cast<void**>(&g_set_path));
    Log("coop: recon hook %s (network site %s, mission override \"%s\")\n",
        g_set_path ? "ok" : "FAILED", site ? "found" : "missing", g_mission);
    if (config.debug_coop_trace) {
        InstallEndTrace();
    }
    if (config.debug_coop_trace || g_mission[0] || config.debug_coop_ui) {
        InstallEndHooks();
    }
    if (g_mission[0] || config.debug_coop_ui) {
        InstallScriptChoice();
        InstallAiGate();
        InstallKeepCampaign();
        InstallNetworkRulesGate();
        InstallEndGate();
        InstallSlotRequestHook();
    }
    return true;
}

}  // namespace mw4hook
