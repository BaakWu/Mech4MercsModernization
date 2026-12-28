// Full company in campaign missions (issue #21, experimental, off by default).
//
// Each campaign mission has a record (built from the campaign definition's
// [Mission] keys) whose NumLancemates is at +0x40. Everything that limits a
// mission's lance reads it from there: the pre-mission screen's slot count
// (Shell command 30, ShellCampaignGetMissionRegionData, argument 7), the lance
// tonnage (slots 0-3 = first lance, 4-7 = second lance, walked up to
// NumLancemates) and the launch. The records are found with one lookup,
// CampaignMissionById (3.1c 0x0059A960: walk the campaign's mission list for
// record+0x38 == id). Three missions keep one lance. Hacker Run follows
// the player's Full Company setting, including on previously expanded saves.
// Instant Action has a separate definition with seven already set by
// shellscript.cpp, even when campaign expansion is off.
#include "hook.h"

#include <intrin.h>
#include <cstring>

namespace mw4hook {
namespace {

constexpr int kRecordLancemates = 0x40;
constexpr int kSingleLance = 3;
thread_local bool g_reading_campaign_region = false;

int CampaignSlotOverride(int id) {
    if (id == kAvalonHackerRun) return GetConfig().full_company ? kFullCompany : kSingleLance;
    if (id == kCheckmate || id == kHesperusEscort || id == kAvalonSpaceport) return kSingleLance;
    return 0;  // use the normal campaign rules
}

using MissionById_t = unsigned char*(__thiscall*)(void* campaign, int id);
MissionById_t g_mission_by_id = nullptr;  // trampoline
bool g_installed = false;

unsigned char* __fastcall Hook_MissionById(void* campaign, void* /*edx*/, int id) {
    unsigned char* record = g_mission_by_id(campaign, id);
    // With expansion off, only correct previously expanded campaign records.
    if (!GetConfig().full_company && !g_reading_campaign_region) return record;
    if (record && !IsBadWritePtr(record + kRecordLancemates, sizeof(int))) {
        int& lancemates = *reinterpret_cast<int*>(record + kRecordLancemates);
        if (CampaignSlotOverride(id) == kSingleLance) {
            // A loaded campaign can already have seven. Correct the record
            // before the shell reads it, so tonnage and launch agree too.
            // Mission Play uses the same IDs but never queries campaign regions.
            if (g_reading_campaign_region && lancemates > kSingleLance && lancemates <= kFullCompany) {
                Log("campaign: mission %d lancemates %d -> %d (campaign)\n", id, lancemates, kSingleLance);
                lancemates = kSingleLance;
            }
            return record;
        }
        if (GetConfig().full_company && lancemates >= 1 && lancemates < kFullCompany) {
            static int logged = 0;
            if (logged < 40) {
                ++logged;
                Log("campaign: mission %d lancemates %d -> %d\n", id, lancemates, kFullCompany);
            }
            lancemates = kFullCompany;
        }
    }
    return record;
}

// Drop positions. A drop zone hands out positions from its markers (3.1c
// 0x004E61F0, DropZoneNextPosition: cycle the marker list at zone+0x174 and
// return the first spot that is clear). A zone without markers returns the
// zone object's own location instead. A mission designed for one lance can
// leave SecondaryLanceStart empty (e.g. Checkmate). Only at the lancemate
// spawn call, place those extra 'Mechs 40 m beside the primary lance.
using NextPosition_t = float*(__thiscall*)(void* zone, float* out);
NextPosition_t g_next_position = nullptr;  // trampoline
void* g_spawn_return = nullptr;            // return address of the spawn call

constexpr int kZoneMarkers = 0x174;
constexpr int kMaxRecorded = 8;
float g_recorded[kMaxRecorded][12];
int g_recorded_count = 0;
int g_filled = 0;
DWORD g_last_spawn = 0;
bool g_adjust_drop = false;
bool g_solo_map = false;

// A solo map can cycle the player's one start marker for the entire
// primary lance and have no secondary markers. Leave the centre for the
// player and use seven neighbouring positions in the marker's local axes.
void PlaceAroundStart(float* result) {
    static constexpr int offsets[kFullCompany][2] = {
        {-1, 0}, {1, 0}, {0, 1}, {-1, 1}, {1, 1}, {-1, -1}, {1, -1}};
    if (g_filled == 0) {
        memcpy(g_recorded[0], result, sizeof(g_recorded[0]));
    }
    const float* base = g_recorded[0];
    const auto& offset = offsets[g_filled++ % kFullCompany];
    memcpy(result, base, sizeof(g_recorded[0]));
    result[3] += 30.0f * (offset[0] * base[0] + offset[1] * base[8]);
    result[11] += 30.0f * (offset[0] * base[2] + offset[1] * base[10]);
}

float* __fastcall Hook_NextPosition(void* zone, void* /*edx*/, float* out) {
    void* caller = _ReturnAddress();
    const bool spawn = caller == g_spawn_return && g_adjust_drop;
    bool empty = false;
    if (spawn) {
        const DWORD now = GetTickCount();
        if (now - g_last_spawn > 20000) {  // a new mission
            g_recorded_count = 0;
            g_filled = 0;
        }
        g_last_spawn = now;
        empty = !IsBadReadPtr(static_cast<char*>(zone) + kZoneMarkers, sizeof(void*)) &&
                *reinterpret_cast<void**>(static_cast<char*>(zone) + kZoneMarkers) == nullptr;
    }
    float* result = g_next_position(zone, out);
    if (!spawn || !result) {
        return result;
    }
    if (g_solo_map) {
        PlaceAroundStart(result);
    }
    if (g_solo_map || !empty) {
        if (GetConfig().debug_automation) {
            Log("campaign: player lance position (%.0f, %.0f, %.0f)\n", result[3], result[7], result[11]);
        }
        if (!g_solo_map && g_recorded_count < kMaxRecorded) {
            memcpy(g_recorded[g_recorded_count++], result, sizeof(g_recorded[0]));
        }
        return result;
    }
    if (g_recorded_count == 0) {
        Log("campaign: drop zone without positions and nothing to place beside\n");
        return result;
    }
    // Same facing as the first lance; position beside one of its spots.
    const int index = g_filled % g_recorded_count;
    const float distance = 40.0f * static_cast<float>(1 + g_filled / g_recorded_count);
    ++g_filled;
    const float* base = g_recorded[index];
    memcpy(result, base, sizeof(g_recorded[0]));
    // Row 2 of the rotation is horizontal (MW4 drop zones only turn about
    // the vertical axis).
    result[3] = base[3] + base[8] * distance;
    result[11] = base[11] + base[10] * distance;
    Log("campaign: drop zone has no positions; 'Mech placed %.0f m beside the first lance "
        "(%.0f, %.0f, %.0f)\n",
        distance, result[3], result[7], result[11]);
    return result;
}

}  // namespace

int CampaignMissionRegion(int(__stdcall* callback)(DWORD, DWORD, int*), DWORD a1, DWORD a2, int* args) {
    const bool previous = g_reading_campaign_region;
    g_reading_campaign_region = true;
    const int result = callback(a1, a2, args);
    g_reading_campaign_region = previous;

    // CampaignScreen.script copies output 7 into selectedMissionPilotCount.
    // Apply the same exceptions to cached responses that skipped the lookup.
    const auto* mission = reinterpret_cast<const int*>(args[1]);
    const int id = CampaignSlotOverride(args[1]) ? args[1] :
                   (!IsBadReadPtr(mission, sizeof(int)) ? *mission : 0);
    const int slots = CampaignSlotOverride(id);
    auto* count = reinterpret_cast<int*>(args[7]);
    // preMission.script also requests just the title with aliased dummy outputs.
    if (slots && args[6] != args[7] &&
        !IsBadWritePtr(count, sizeof(int)) && *count >= kSingleLance && *count <= kFullCompany) {
        Log("campaign: mission %d region slots %d -> %d\n", id, *count, slots);
        *count = slots;
    }
    return result;
}

void SetLanceDrop(bool enabled, bool solo_map) {
    g_adjust_drop = enabled;
    g_solo_map = solo_map;
    g_recorded_count = 0;
    g_filled = 0;
}

bool InstallCampaignHooks() {
    if (g_installed) {
        return true;
    }
    // Instant Action needs the spawn fallback even on a stock campaign.
    // sub esp,0A0h; push ebx; push ebp; push esi; mov esi,ecx; push edi;
    // push 1; mov eax,[esi]; mov [esp+14h],esi; call [eax+48h]
    unsigned char* next = FindUnique(
        "drop_zone_next_position",
        "81 EC A0 00 00 00 53 55 56 8B F1 57 6A 01 8B 06 89 74 24 14 FF 50 48");
    // The player / lancemate spawn: lea ecx,[ebp-1A8h]; push ecx; mov ecx,eax;
    // call DropZoneNextPosition
    unsigned char* site = FindUnique("lancemate_spawn_position", "8D 8D 58 FE FF FF 51 8B C8 E8");
    if (!next || !site) {
        return false;
    }
    // mov ecx,[ecx+10h]; mov edx,[esp+4]; test ecx,ecx; jz; mov eax,[ecx];
    // mov ecx,[ecx+4]; test eax,eax; jz; cmp [eax+38h],edx; jz; jmp; xor eax,eax;
    // ret 4
    unsigned char* target = FindUnique(
        "campaign_mission_by_id",
        "8B 49 10 8B 54 24 04 85 C9 74 10 8B 01 8B 49 04 85 C0 74 09 39 50 38 74 04 EB EC "
        "33 C0 C2 04 00");
    if (!target) {
        return false;  // not unpacked yet (or not this build); retry
    }
    // The first two instructions (7 bytes) are position independent.
    InstallDetour(target, 7, reinterpret_cast<void*>(&Hook_MissionById),
                  reinterpret_cast<void**>(&g_mission_by_id));
    Log("campaign: mission slots hook %s (full_company=%d)\n",
        g_mission_by_id ? "ok" : "FAILED", GetConfig().full_company);

    g_installed = true;
    g_spawn_return = site + 9 + 5;
    // sub esp,0A0h (6 bytes) is position independent.
    InstallDetour(next, 6, reinterpret_cast<void*>(&Hook_NextPosition),
                  reinterpret_cast<void**>(&g_next_position));
    Log("campaign: empty drop zone fallback %s\n", g_next_position ? "ok" : "missing");
    return true;
}

}  // namespace mw4hook
