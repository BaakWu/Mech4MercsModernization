# Release regression test

Issue #45. Run it before every release:

```powershell
pwsh ./tools/New-Mw4Release.ps1   # builds dist\...Setup-<version>.exe and mw4patch-manifest.ini
pwsh ./tools/Test-Mw4Regression.ps1      # ~25-45 min, mostly the full-company mission
```

`dist\` must also hold the HD content the installer installs (since
2026-12-11 the movies are not embedded in the exe; since 3.0.3 the
textures are one object per file):
`MW4Mercs-ModernizationPatch-Movies-<pack>.mw4mov`
(`tools\New-Mw4MoviesPack.ps1`), and the `textures\` mirror with its
`mw4patch-manifest.ini` copy (`tools\New-Mw4TextureFiles.ps1`). The test
installs with `--no-download` (both the GUI and the CLI), so it never
touches the network; missing HD content is a skip, not a failure.

The release may be published only when the summary says **0 failed**.
Skipped is allowed only for the controller scenario when no controller is
plugged in (and say so in the release notes of a controller change), and
for MOV-1 when no movies pack was next to the installer.

## What it does

One command, no manual steps. It drives the real game from inside the
process (`[debug] automation=1`, `src/hook/automation.cpp`): the real
cursor, keyboard focus and desktop are never touched, so the machine stays
usable, but **do not start the game yourself while it runs** (it would be
driven too, and the test refuses to start while `MW4Mercs.exe` is running
unless `-Force` closes it).

1. Resets the test install from `MekTek.rar`. The reset helper finds the
   game under `MekTek\` or `MekTek\MekTek\`, backs up `RESOURCE\Pilots`
   and the matching `mw4hook-pilots.ini` (Vanilla and camouflage choices),
   verifies the core manifest and restores both. The test copies the
   restored roster and settings to the output folder, then installs the
   release candidate with the GUI installer (MW5 controls and full company
   ticked), clicking it through window messages.
2. Adds `[debug] automation=1` and the intro skip (test only), starts the game
   from the patch's shortcut and plays through every feature (below).
   If a saved pilot already uses the default name `regtest`, the test
   picks the first free numbered name (`regtest1`, `regtest2`, etc.).
   An explicit `-PilotName` still takes precedence.
3. Removes the test settings, runs the installer again (update), uninstalls,
   compares the folder with `manifests/mw4-mercs-3.1c-full.sha256`, and puts
   the pilot saves and their matching settings back. The clean uninstall
   check runs before this restore.

It never leaves `MW4Mercs.exe` running. Everything is written to
`artifacts\regression\<time>\`:

| File | Content |
|---|---|
| `summary.md` | release version, installer SHA-256, a PASS/FAIL/SKIP row per scenario |
| `results.json` | the same, for tools |
| `run.log` | every step with its time |
| `logs\` | the hook logs (`mw4hook-<pid>.log`, `mw4hook-ddraw-<pid>.log`) |
| `shots\` | frame captures (menus, Instant Action lance, aim line, missions, MechLab) |
| `installer-*.log` | the installer's log box and result for install, update, uninstall |
| `manifest-after-uninstall.txt` | the full-manifest comparison |

Exit code 0 means nothing failed.

Options: `-Installer <exe>` (default: `dist\` setup of the current
`kToolVersion`), `-Cli` (use `dist\mw4patch.exe` instead of the GUI),
`-Force` (close a running game), `-GameOnly` (development: skip
reset/install/update/uninstall and drive the game in the current patched
install), `-MissionMinutes`, `-MissionAttempts`, `-DriveSeconds`,
`-Resolution`.

## Scenarios

Every check reads the hook log or a frame capture; nothing is judged by eye.
The thresholds prove that each feature works, not how precisely (owner,
2026-11-26): each sits well clear of both a passing run and the broken
behaviour.
The hook writes the test traces only with `[debug] automation=1`
(`docs/HOOK.md`, "Testing without touching the desktop").

For IA-1 the first attempt uses the newly opened lancemate list's starting
position. If the game reports a different selection, the retry scrolls
all the way up before picking again. The test still verifies the skill
and chassis of every slot. The trace reads the name through the pointer
passed to shell command 56 so a printable address cannot hide a selection.
The test checks the slot count when Mission Play builds its list. On launch
it waits for Eaton's nonzero starting heading before sending controls. The
first aim trace can appear during the intro, while the controls are inactive.

| Id | Checks | How |
|---|---|---|
| INST-1 | install (#35) | install record, `imagehlp.dll` renamed to `imagehlp.dll.mw4patch-disabled`, `mw5=1 track_pointer=1 full_company=1 decay=0 backend=d3d11 hd_textures=1 lighting=1` (Direct3D 11 and its lighting are always on since 3.0.0); the upscaled textures installed from the `.mw4tex` bundles next to the installer (record `hd_textures=1`, every file `mw4patch-textures.txt` lists present; the installer's textures checkbox ticked) |
| DISP-1 | launch | `main window created`: client 1024x768, framed, centred in the primary monitor's work area; `-window` from the shortcut |
| CAMO-1 | new pilot camouflage (#19) | Roster > New > Kell Hounds, Camouflage `1-Ops - Red`, Vanilla Campaign ticked; the campaign's 'Mechs read skin `1`, never `7` (Pink); MechLab frame |
| LAB-3 | campaign MechLab filter (#28) | Class Light lists only class-0 rows (`mechlab:` trace) |
| VAN-1 | vanilla campaign (#48) | Create a Vanilla pilot, check that the Command Center script received the indicator and capture `command-center-vanilla.png` for visual review. Verify the Free Market filter on Chassis and Weapons. The fresh Kell Hounds market drops from 7 'Mechs to 6 when it excludes MekTek's Dasher. |
| DISP-2 | resolution above 2048 (#38) | Options > Video `2560 x 1080` (row 23); mission mode `2560x1080x32`; the mission frame has content to its edges |
| DISP-3 | Windowed (#1) | In menus, test the checkbox and Maximize separately. Each must save borderless mode, and Alt+Enter must restore and save framed mode after each. Check monitor width after Maximize and when switching both ways with Alt+Enter in a mission. |
| LAB-1 | Instant Action MechLab filter (#28) | each class lists only rows of that class; All lists them all |
| LAB-2 | filtered pick (#28) | Avatar picked from the Heavy list and from the full list: same variant count; the left panel and stats match (at most 2% of pixels differ) |
| IA-1 | lance | Mission Play, Eaton - Merc Alley, Regular, Day; player in a Vulture, 7 Expert lancemates in Archers (shell traces 71, 73/74, 70/7, 5, 55, 56) |
| LOOK-1 | Remastered graphics (#69, #173, #177) | In mission A, check that the HD pack starts on with Ctrl+F10 and lighting is enabled. Request the switch twice via `mw4hook-effects.req`. The ddraw log must show `effects: off (remastered off)` with `hdtex: original textures`, then `effects: on (remastered on)` with `hdtex: upscaled textures`. |
| THR-1 | decay off | W to full, S to reverse: each holds after release; X stops |
| AIM-1..3 | aim point (#15, #23, #31) | 1500 counts left: the torso reaches the aim point; the green line (exactly `40 FF 40`) is drawn while turning (>= 50 px) and gone when settled; the legs' heading does not change |
| AIM-7 | Vulture (#37) | twist limit 2 pi (`full_turn`); 30000 counts left twist the torso more than 90 degrees |
| AIM-5 | Gyro Aim (#17) | off: D turns the legs and the aim with them; on (mission B): A turns the legs, the world aim holds (< 0.02 rad or a quarter of the legs' turn) |
| AIM-6 | no shake (#33) | Gyro on, A held: the drawn world aim (`gyro:` trace) moves <= 0.02 rad (the #33 shake was 0.032) |
| AIM-8 | carry to the aim (#57) | Gyro on, 1500 counts left then A held: while the gap is open >= 90% of the legs' turn toward it is carried (`carry=` vs `correction=`; > 0.02 rad in all), the torso never passes the aim point (gap > -0.01), then holds (<= 0.02 rad); the closing rate is reported |
| AIM-4 | torso sound (#32) | settled yaw command exactly 0 (`cmd0=1`), Gyro off and on |
| CTRL-1 | controllers (#40, #42) | a controller listed and opened (`dinput:` lines), Controls page frame; gamepad layout if it is a gamepad; **skipped** when none is plugged in. Stick input itself cannot be scripted |
| OPT-1 | Options > Game | Throttle Decay and Gyro Aim on; `controls: throttle decay on`, `aim: gyro aim on`, saved in `mw4hook.ini` |
| COMP-1 | full company (#21) | fresh mission: the start heading is recorded, Numpad 0 (pressed again until the throttle shows full) for 40 s, X (a drive that was not full or straight is noted in the detail, not failed); the 7 lancemates must win (result screen `shell: 88` with result > 0) within 15 min; a timeout or a lost mission is retried (3 attempts); the latest list before launch must log Eaton's `campaign: mission 31323 lancemates 3 -> 7 (Instant Action)` and this launch must place seven lancemates |
| THR-2 | decay on (#13) | after the drive: S and W tapped -> each eases back to 0; Numpad 5 = 0.5 holds; X holds 0 |
| DISP-4 | 32-bit | every `gos_SetScreenMode` is 32-bit; no 16-bit depth buffer in the ddraw log |
| MOV-1 | upscaled movies (#52) | installed by the installer from the pack next to it (INST-1 checks all 21 against the record's hashes; INST-3 that `mw4patch-hd\` is gone after uninstall): `movie: hooks installed`; the ddraw log shows the first intro (`mektek_mekpak31_logo`, played as the 1-second placeholder of the intro skip) and the main menu's loop (`MP3Loop`) opened from their HD copies at the size they are drawn, and no HD movie error; **skipped** when no movies pack was next to the installer |
| CRASH-1 | crashes (#44) | no dialog in the game process, no Windows Error Reporting window, no unexpected exit, no `00667FA4` / `DSERR_BUFFERLOST` / `SoundPause` / exception in the logs; any of these stops the session. The hook's own `sound:` lines are left out: a lost DirectSound buffer it recovered from (#46) is counted in the result, not failed |
| INST-2 | update | installer again: `decay` and `gyro` keep the player's values (both 1: from OPT-1, or set in `mw4hook.ini` by the test when the last session stopped before OPT-1), `mw5`/`track_pointer` stay 1 |
| INST-3 | uninstall | `imagehlp.dll` back, no patch file or log left, full manifest matches |

Mission A (decay and Gyro Aim off) holds the throttle, aim, Vulture,
Alt+Enter and controller checks, then exits. Mission B is launched fresh,
so the 40-second drive starts on the mission's own start heading; the
Gyro Aim and decay checks run after the drive.

Out of scope: front-end resolution upgrades (#20, #27, #43), AntiHack and
multiplayer join (#12, manual).

## When it fails

- `summary.md` names the scenario and the reason; `run.log` has the step;
  a `stuck-*.png` frame is saved when a menu step does not reach its
  checkpoint (each menu step is retried 3 times first).
- A crash stops the game session (`CRASH-1`), the hook logs are kept under
  `logs\crash-*`.
- **Session replays** (`-SessionAttempts`, default 3). When a game session
  ends with a scenario failed or not run, and the game did not crash, the
  game is closed, `options.ini`, `mw4hook.ini` and the pilot saves are put
  back as they were before the first session, and the session is played
  again. A scenario passes if it passed in any session (owner 2026-11-28:
  different menu checks failing in different runs is the test's automation,
  not the game). A crash in any session fails `CRASH-1` and is not replayed.
  Once `LAB-1` and `LAB-2` have passed, a replay skips the Instant Action
  MechLab. `summary.md` says how many sessions were played and lists every
  session's result for a replayed scenario (`## Sessions`).
- The menu coordinates are in the `$ui` table at the top of the script
  (800x600 menu picture). The droplists are driven with the keyboard (open,
  Up to the top, Down n, Enter), so a row is picked by number; the row
  numbers come from the logged lists (`shell: 4 row ...`) or from fixed
  lists in the script (resolution, skills, difficulty).

## Fallback: by hand

If the script cannot drive a step on some machine, the same scenarios can be
run by hand from the table above, using the same install and settings. Record
the result in the same `summary.md` format.
