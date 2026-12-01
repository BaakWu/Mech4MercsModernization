// mw4hook - runtime compatibility layer for MW4 Mercenaries 3.1c
//
// dinput.dll proxy. The game imports dinput.dll statically, so this proxy is
// loaded during startup, before the game parses its command line. The proxy
// makes the launch mode match the Windowed setting (relaunching once if the
// -window switch has to be added or removed) and installs the display, window
// and shell-script hooks.
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace mw4hook {

// Option id answered by the hook for ShellGetOptionValue/ShellSetOptionValue.
// The game's own MWO_* ids are 0..34.
constexpr int kMwoWindowed = 200;
// Option id for Options > Game > Throttle Decay (answered by the hook).
constexpr int kMwoThrottleDecay = 202;
// Option id for Options > Game > Gyro Aim (answered by the hook; issue #17).
constexpr int kMwoGyroAim = 203;
// Option id for Join Regiment > Camouflage (set only; issue #19).
constexpr int kMwoNewPilotCamo = 204;
// Option id for Roster > Update > Camouflage (the selected pilot's default).
constexpr int kMwoPilotCamo = 205;
// MechLab weight-class filter (0 all, 1 light .. 4 assault, 5 elemental), per session.
constexpr int kMwoMechClass = 206;
// 207/208: MechLab class filter test trace (display.cpp).
// Join Regiment > Vanilla Campaign (set only; checkbox state, 2 = ticked; issue #48).
constexpr int kMwoNewPilotVanilla = 209;
// The selected pilot is a vanilla-campaign pilot (get only; FreeMarket.script).
constexpr int kMwoPilotVanilla = 210;
// Free market vanilla filter report: items before, items after (set only).
constexpr int kMwoVanillaTrace = 211;

// Logging
void LogInit(HINSTANCE self);
void Log(const char* fmt, ...);

// Install the Win32 window hooks once the main module has usable imports.
void InstallHooks();
int InstallWindowHooks();

// Relaunch the game when its -window switch does not match the Windowed
// setting. Returns only if no relaunch was needed (or it failed).
void EnsureLaunchMode();

// Replace an imported function by matching its resolved address.
bool PatchIatByAddress(HMODULE module, const char* dll_name,
                       HMODULE target_module, void* target, void* detour,
                       void** original);

// Code patching (detour.cpp).
unsigned char* FindUnique(const char* name, const char* pattern);
bool WriteCode(void* address, const void* data, size_t size);
void* InstallDetour(unsigned char* target, size_t stolen, void* hook, void** trampoline_out);

// Display controller (display.cpp).
void DisplayInit();
bool InstallDisplayHooks();
bool DesiredWindowed();
int ShellMode();
void SetWindowedMode(bool windowed);
void SelectedSize(int* width, int* height);
bool GameFullscreen();

// Options > Video "Windowed" checkbox script injection (shellscript.cpp).
bool InstallShellScriptHook();

// Runtime configuration (mw4hook.ini next to the game executable).
struct Config {
    bool log_enabled = true;
    bool hooks_enabled = true;
    bool window_enabled = true;
    bool relaunch = true;
    bool display_enabled = true;
    bool checkbox_enabled = true;
    bool debug_dump_image = false;
    bool debug_automation = false;
    bool debug_coop_trace = false;     // [debug] coop_trace: log mission starts (#16 recon)
    wchar_t debug_coop_mission[64] = {};  // [debug] coop_mission: network start loads this mission
    bool debug_coop_lance = false;     // [debug] coop_lance: add the campaign lance to a co-op mission
    wchar_t debug_coop_share[8] = {};  // [debug] coop_share=host|join: share the host's save
    bool debug_coop_mech = false;      // [debug] coop_mech: the host plays its campaign 'Mech
    bool debug_coop_ui = false;        // [coop] enabled (or [debug] coop_ui): co-op menus (#16)
    int debug_coop_win = 0;            // [debug] coop_win=<s>: test aid, the host wins after s seconds
    bool controls_mw5 = false;  // [controls] mw5: MW5-style driving (opt-in)
    bool throttle_decay = false;  // [controls] decay: initial Throttle Decay setting
    bool aim_track_pointer = false;  // [aim] track_pointer: mouse moves an aim point (opt-in)
    float aim_sensitivity = 1.0f;    // [aim] sensitivity: multiplier on the game's slider
    bool aim_marker = true;          // [aim] marker: show where the torso is turning to
    bool aim_gyro = false;           // [aim] gyro: initial Gyro Aim setting (Options > Game)
    bool aim_gyro_carry = true;      // [aim] gyro_carry: legs' turn carries the torso to the aim (#57)
    bool aim_auto_center = false;    // [aim] auto_center: keep auto-centering in aim mode (#31)
    bool full_company = false;  // [campaign] full_company: 7 lancemates where 1-6 (#21)
    bool vanilla_campaign = true;  // [campaign] vanilla: Join Regiment's Vanilla Campaign box (#48)
    bool hud_sharp = true;          // [hud] sharp: 4x HUD images (#27)
    bool mechlab_filter = true;     // [mechlab] class_filter: weight-class filter (#28)
    bool menu_badge = true;         // [frontend] badge: Main Menu patch badge (#24)
    bool hud_names = true;          // [hud] names: roster names from the MicroStyle font
    bool hud_aspect = true;         // [hud] aspect: HUD panels keep their 4:3 shape (#43)
    bool hud_smooth = true;         // [hud] smooth: HUD lines drawn anti-aliased (#43)
    bool debug_hud_trace = false;   // [debug] hud_trace: log the HUD's draws per request
    bool debug_hud_dump = false;    // [debug] hud_dump: write the original HUD images
    int debug_hud_factor = 0;       // [debug] hud_factor: force the HUD image factor (2/4)
    bool sound_background = true;  // [sound] background: keep playing when unfocused (#26)
    bool sound_recover = true;  // [sound] recover: survive a lost DirectSound device (#46)
    bool gameos_heap_fallback = true;  // [gameos] heap_fallback: null current heap (#47)
    // [debug] sound_lost=N: from the Nth secondary buffer request on, GameOS'
    // IDirectSound reports DSERR_BUFFERLOST (#46 test aid; 0 = off).
    // [debug] sound_lost_all=1: its replacement fails too.
    int debug_sound_lost = 0;
    bool debug_sound_lost_all = false;
    int debug_sound_lost_play = 0;  // [debug] sound_lost_play: buffers lost after S s, -1 with abl_crash (#44)
    int debug_abl_crash = 0;        // [debug] abl_crash: test the ABL crash report (#44)
    bool input_controllers = true;    // [input] controllers: open game controllers (#34)
    bool input_other_devices = false;  // [input] other_devices: also non-controller HID devices (#34)
    bool input_gamepad_layout = true;  // [input] gamepad_layout: MW5-style gamepad axes (#42)
    bool input_joystick_none = false;  // [input] joystick_none: Joystick list = None
    // [mechlab] default_camo: a new pilot's default camouflage code (the first
    // character of MekTek's camouflage name; '_' = None; empty = template's).
    char default_camo = '_';
};

// Input device safety (input_probe.cpp, issue #34): the probe process, the
// crash memory (mw4hook-input.ini) and the devices they keep from the game.
void InputSafetyInit();
bool InputEnumerationUnsafe();  // listing every device at once failed (#40)
bool InputTypeSafe(BYTE type);  // listing this DIDEVTYPE on its own is safe (#40)
const char* InputDeviceBlocked(const GUID& instance);  // reason, or null
void InputOpenBegin(const GUID& instance, const char* name);
void InputOpenEnd(const GUID& instance);

// Gamepad axis layout (dinput_proxy.cpp, issue #42): an Xbox-style pad gives
// the game left stick X = turn, right stick Y = pitch, right stick X = torso,
// and its left stick Y is the throttle (read by the drive hook).
void SetGamepadThrottle(int value);  // -1000..1000
int GamepadThrottle();
void SetGamepadAxes(int right_x, int right_y);  // -1000..1000
int GamepadRightX();
int GamepadRightY();

// Options > Controls > Joystick > None: no joystick input until a device is
// picked again. Saved as [input] joystick_none.
bool JoystickDisabled();
void SetJoystickDisabled(bool disabled);

// Refuse the game's own Assets\Binaries\imagehlp.dll (imagehlp.cpp, #35).
void InstallImagehlpRedirect();

// MW5-style keyboard driving (controls.cpp).
bool InstallControlsHooks();
bool ThrottleDecayEnabled();
void SetThrottleDecay(bool enabled);  // Options > Game; saved to mw4hook.ini
// screen_open: called from Options > Controls (DEFAULT); false elsewhere
// (a new pilot), where the key assignments bypass the screen redraw.
void ApplyMw5Layout(int(__stdcall* callback)(DWORD, DWORD, int*), DWORD a1, DWORD a2,
                    bool screen_open = true);

// Mouse aim point (aim.cpp, issue #15).
bool InstallAimHooks();
void AimAfterDrive(char* controller, double now);
// True when the drive step should run with automatic torso centering off:
// aim mode is in use and [aim] auto_center is 0 (issue #31).
bool AimSuppressesAutoCenter(char* controller);
bool GyroAimEnabled();

// Full company in campaign missions (campaign.cpp, issue #21).
bool InstallCampaignHooks();
// Campaign co-op recon (coop.cpp, issue #16; debug only).
bool InstallCoopHooks();
void StartCoopShare();  // [debug] coop_share (coopshare.cpp)
void CoopShareAnnounceEnd(bool won, float delay);  // host: a co-op mission ended
bool CoopShareTakeEnd(bool* won, unsigned* delay_ms);  // joiner: the host's mission ended
void CoopShareAnnounceStart(const char* mission);  // host: a co-op mission starts
bool CoopShareStartMission(char* out, size_t cch);  // joiner: the host's mission
struct CoopHostView {  // a co-op host heard on the LAN
    unsigned long pid;
    char pilot[64];
    char title[96];
    char ip[32];
};
void CoopShareHost();                     // start hosting (beacon, save, notices)
bool CoopShareJoin(unsigned long pid);    // follow this host
void CoopShareLeave();                    // stop hosting / joining
int CoopShareRole();                      // 0 none, 1 hosting, 2 joined
unsigned long CoopShareJoinedPid();
int CoopShareListHosts(CoopHostView* out, int max);
struct CoopPlayerView {  // a player in the co-op lobby (the host first)
    char pilot[64];
    bool ready;
    bool host;
};
struct CoopLobbyState {
    int role;            // 0 none, 1 hosting, 2 joined
    bool connected;      // joiner: the session is up
    bool host_campaign;  // the host went on into its campaign
    bool save_stored;    // joiner: the host's current save is stored
    char host[64];       // the host's pilot
    char title[96];      // host: its save's title
    char lost[128];      // why the last session ended
};
int CoopShareLobby(CoopPlayerView* out, int max, CoopLobbyState* state);
void CoopShareSetReady(bool ready);       // joiner
void CoopShareEnterCampaign();            // host: joiners follow into the campaign
int CoopShareJoinerCount();               // host: joiners in the session
bool CoopShareLaunch();                   // host: launch a co-op mission (tells joiners)
bool CoopShareLaunchActive();             // a co-op mission launch is under way
void CoopShareLaunchDone();               // the co-op mission is over
void CoopShareCancelLaunch();             // stop the automatic launch (host: joiners too)
bool CoopShareNoticePending();            // joiner: a notice for the player (the host left)
bool CoopShareTakeNotice(char* line1, size_t cch1, char* line2, size_t cch2);
bool CoopShareTakeFollow();               // joiner: once, when the host launched
bool CoopShareIsHostGame(const char* name, const char* address);  // joiner: browser row
void CoopSetCampaignMission(const char* name);  // coop.cpp: the mission the host launches
int CoopReadyJoiners();                   // coop.cpp: joined players ready in the lobby
int CoopShellCommand(int* args);  // the Co-op Campaign screen's callbacks (coopui.cpp)

// Sharper HUD images (hudtex.cpp, issue #27): the archive member hook passes
// each fetched entry; textures\hud\*.tga are replaced by a 4x copy.
void SetGameAllocator(void* alloc, void* free_fn);
void SharpenHudImage(unsigned char* entry, void* archive);

// HUD panels keep their 4:3 shape on wide screens (hudlayout.cpp, issue #43).
bool InstallHudLayoutHooks();

// GameOS movie events for the high-resolution intro movies (movies.cpp, #52).
bool InstallMovieHooks();
// GameOS draw detours report each draw's vertices (gos_VERTEX) and the
// render states (GameOS' array; null before it is known).
void MovieDraw(const void* vertices, int count, const DWORD* states);

// Audio keeps playing while the window is unfocused (sound.cpp, issue #26).
bool InstallSoundHooks();

// GameOS error handler: null current heap fix and error text log (gameos.cpp, #47).
bool InstallGameOsHooks();
bool InstallAblCrashReport();
void LoseSoundBuffersForTest();  // [debug] sound_lost_play=-1 with abl_crash

// A new pilot's default camouflage (camo.cpp, issue #19).
// Per-pilot records in mw4hook-pilots.ini (survive restarts): a new pilot's
// pending controls layout and camouflage, and each pilot's chosen camouflage.
bool InstallCamoHooks();
void ChoosePilotCamo(int index);                // the dialog's Camouflage list
void QueueNewPilot(const char* name);            // after ShellCreateNewPilot
void QueueUpdatedPilotCamo(const char* name);    // after ShellRenamePilot (Update)
void RenamePilotRecords(const char* from, const char* to);
bool TakeNewPilotControls(const char* name);     // true once: apply the layout now
void SetCurrentPilot(const char* name);          // ShellSelectPilot
int CurrentPilotCamoIndex();
// Vanilla campaign pilots (issue #48): [vanilla] in mw4hook-pilots.ini.
void ChoosePilotVanilla(bool vanilla);           // the dialog's Vanilla Campaign box
const char* CurrentPilotName();                  // ShellSelectPilot's pilot, "" before
bool CurrentPilotVanilla();                      // the selected pilot has it
constexpr int kCamoCount = 52;       // MekTek's MechLab camouflage list
constexpr int kCamoNone = 51;        // "None" (code '_')
extern const char* const kCamoNames[kCamoCount];
int CamoIndex(char code);
void SetGyroAim(bool enabled);  // Options > Game; saved to mw4hook.ini

const Config& GetConfig();

// The game's top-level window once it has been created, else nullptr.
HWND MainWindow();

// Re-apply the main window layout for the Windowed setting / resolution.
void ApplyWindowLayout();

// Development-only test automation (see automation.cpp).
void AutomationInit();
bool AutomationCursor(POINT* client_pos);
bool AutomationSetCursor(POINT client_pos);

// Frontend cursor mapping (cursor.cpp).
void InstallCursorHooks(HMODULE module);
bool ShellToClient(int x, int y, POINT* client_pos);
void AutomationFilterDeviceState(DWORD size, void* data, HRESULT* result);

}  // namespace mw4hook
