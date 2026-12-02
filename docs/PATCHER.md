# Installer (GUI release and mw4patch.exe)

`src/patcher/main.cpp` builds two programs from the same code:

- **`MW4Mercs-ModernizationPatch-Setup.exe`** (`MW4PATCH_GUI`, Windows
  subsystem) is the **release**. `tools/New-Mw4Release.ps1` copies it to
  `dist\MW4Mercs-ModernizationPatch-Setup-<version>.exe`.
- **`mw4patch.exe`** (console) is the command-line build, for testing.

## GUI installer

One window:

- **Game folder**, auto-detected (same search as below) or chosen with
  **Browse**; a path to `MW4Mercs.exe` itself is accepted. The status line
  says whether the folder holds the supported 3.1c exe and whether the patch
  is already installed.
- **Components:**
  - *Windowed mode and display fixes* (required, always ticked)
  - *Throttle Decay setting* (always included; it is an Options > Game
    switch, off until the player turns it on)
  - *MechWarrior 5-style controls* (optional checkbox; writes
    `[controls] mw5=1` and, on a first install, `[aim] track_pointer=1`):
    the MW5 key layout (new pilots get it automatically; existing pilots
    via DEFAULT in Options > Controls) and the mouse aim point. Unticked
    keeps MW4's controls. An update keeps an existing `track_pointer`
    unless this checkbox is changed.
  - *Full company in campaign missions* (optional, experimental; writes
    `[campaign] full_company=1`): campaign missions that allow lancemates
    allow 7, including the Secondary Lance (issue #21).
  - *Upscaled movies* (optional, ticked by default; issue #52): the 21
    AI-upscaled movies (`tools/hdmovies/`, about 270 MB) into `mw4patch-hd\`,
    which the ddraw proxy shows in place of the game's movies
    (`docs/HOOK.md`). A build without `hd-movies\` has no movies and the
    checkbox is disabled.
- **Play** (enabled when the patch is installed) starts the game through the
  patch's windowed shortcut, or `MW4Mercs.exe -window` when the shortcut is
  missing, and closes the installer.
- **Install** (shows **Update** when already installed), **Uninstall**,
  **Close**, and a log of the install output.

Install/uninstall run on a worker thread; the result is shown in a message
box. If the folder is not writable (Program Files), the installer offers to
restart itself elevated (`runas`, passing `--dir "<folder>"`, `--mw5`,
`--full-company` and `--hd-movies` / `--no-hd-movies`).

**Update** re-runs install over an existing install:

- The hook files are replaced (not backed up, since they are ours), and the
  MW5 choice is applied.
- The player's Throttle Decay, Gyro Aim, aim point (`[aim] track_pointer`)
  and other aim settings from the installed `mw4patch.ini` are kept. The aim
  point is only realigned with `[controls] mw5` when the MW5 checkbox itself
  changes.
- The player's display settings in `options.ini` are kept. Only a first
  install writes the 1024x768 / 32-bit / Windowed keys; before 1.4 every
  update reset the resolution. An update repairs keys that are missing or
  that the game cannot use, the values behind the "hardware or driver setup
  is not compatible" dialog: `videodriverindex` not 0-15 (e.g. `-1`),
  `screenwidth` / `screenheight` outside 480-16384 (e.g. `0`) and `bitdepth`
  other than 16 or 32 (e.g. `65535`). They get the first-install values and
  the installer reports `Repaired N invalid display setting(s)`. Valid values
  are not touched, and the file is not rewritten when nothing is invalid. The
  repair runs after the install is complete, so a failure there is only a
  warning.

## What it does

`mw4patch.exe` embeds:

- the `dinput.dll` runtime hook,
- the `ddraw.dll` frontend scaler,
- `mw4patch.ini`,
- the 32-file 3.1c core manifest,
- the known-good `options.ini` template.

On install it:

1. verifies `MW4Mercs.exe` against the supported 3.1c SHA-256,
2. verifies all 32 core files against the embedded manifest,
3. refuses to run while `MW4Mercs.exe` is running,
4. backs up `options.ini`, any conflicting `dinput.dll` / `ddraw.dll` /
   `mw4patch.ini`, and the existing game shortcut,
5. patches the `[graphics options]` display keys to 1024x768, 32-bit, and
   `windowed=true` (the Options > Video > Windowed checkbox; see
   `docs/HOOK.md`),
6. extracts `dinput.dll`, `ddraw.dll`, and `mw4patch.ini` (with `[controls]
   mw5` set from the MW5 choice, `[campaign] full_company` from the full
   company choice, and `decay` carried over from an existing install),
7. creates `MechWarrior 4 Mercenaries (Windowed).lnk` and updates the existing
   `Shortcut to MW4Mercs.exe.lnk` to use `-window`,
8. sets the game's `Assets\Binaries\imagehlp.dll` (2003) aside as
   `imagehlp.dll.mw4patch-disabled` (issue #35: Windows finds it on the
   game's DLL search path and it stops NVIDIA's DirectDraw hardware path,
   giving the "Hardware Error"); a failure here is only a warning,
9. with *Upscaled movies*: creates `mw4patch-hd\` if needed and writes each
   movie (skipped when the file there already has the same hash; a file of
   the same name the patch did not install is the player's own and is kept);
   unticked on an update, removes the movies it installed,
10. writes `mw4patch-install.ini` with installed hashes, backup names,
   `aside.imagehlp.dll`, `hd_movies=1|0`, `movie.<name>=<sha256>` per
   installed movie and `hd_dir_created=1` when it made the folder.

Uninstall also deletes the movies the record lists (only when their hash
still matches) and `mw4patch-hd\` when the patch created it and it is empty.

The movies are embedded as RCDATA from `IDR_HD_MOVIE_BASE` (1000) with a
`<id> <name> <sha256>` list (`IDR_HD_LIST`); `src/patcher/build.ps1 -HdMovies
<folder>` (default `hd-movies\`) embeds them, `tools/New-Mw4Release.ps1`
requires all 21 (`-NoHdMovies` builds without).

Uninstall renames `imagehlp.dll.mw4patch-disabled` back to `imagehlp.dll`
(the 3.1c original, SHA-256 `8b437274...`), so the folder matches the full
manifest again. This is the only game file the patch touches (owner decision
2026-11-19).

The game executable is never modified. The proxy makes the `-window` switch
follow the Windowed setting: a raw `MW4Mercs.exe` launch is relaunched with
`-window` while Windowed is on, and a shortcut's `-window` is dropped by the
same relaunch when the player has turned Windowed off. The patched shortcuts
pass the switch directly, which matches the default.

## Elevation

`mw4patch.exe` embeds a manifest with `requestedExecutionLevel
level='asInvoker'`. Without it, Windows' installer detection (the word
"patch" in the file name) forces a UAC "Do you want to allow this app to make
changes" prompt on every run. The patcher only needs write access to the game
directory; for an install under `Program Files`, run it from an elevated
prompt.

## Double-click (mw4patch.exe)

Started without arguments (double-clicked in Explorer), `mw4patch.exe` finds the
game by itself: its own folder, the current folder, `..\MekTek\<game>` (repo
layout), then `Program Files (x86)\MekTek.net\...` and
`Program Files\MekTek.net\...`. If none contains `MW4Mercs.exe`, it asks for
the folder (drag it into the window). It then shows the install plan and asks
for confirmation, or offers to uninstall if the patch is already installed.
The console waits for Enter before closing so the result can be read.

## Commands

```text
mw4patch.exe install   [install-dir] [--yes] [--mw5 | --no-mw5]
                       [--full-company | --no-full-company]
mw4patch.exe uninstall [install-dir] [--yes]
mw4patch.exe verify    [install-dir]
mw4patch.exe info      [install-dir]
```

If `install-dir` is omitted, the current directory is used. Without `--mw5` /
`--no-mw5`, install keeps the installed MW5 setting (off on a first install);
the same for `--full-company` / `--no-full-company`. A new `--mw5` /
`--no-mw5` also sets `[aim] track_pointer` to match; otherwise an existing
`track_pointer` is kept, so an update never turns off the aim point on its
own.

Examples:

```powershell
.\dist\mw4patch.exe verify "MekTek\Mechwarrior Mercenaries - Mektek Mekpak"

.\dist\mw4patch.exe install "MekTek\Mechwarrior Mercenaries - Mektek Mekpak" --yes

.\dist\mw4patch.exe uninstall "MekTek\Mechwarrior Mercenaries - Mektek Mekpak" --yes
```

## Output and exit codes

| Code | Meaning |
|---:|---|
| 0 | success |
| 1 | usage or file I/O error |
| 2 | unsupported install / manifest mismatch |
| 3 | user abort or the game is running |

`verify` returns 2 if the executable or any core file does not match.

## Backups and install record

Default backup names:

```text
options.ini.mw4patch-backup
dinput.dll.mw4patch-backup
ddraw.dll.mw4patch-backup
mw4patch.ini.mw4patch-backup
Shortcut to MW4Mercs.exe.lnk.mw4patch-backup
```

`mw4patch-install.ini` records the tool version, UTC timestamp, target hash,
installed file hashes, shortcut names, and backup names. Uninstall uses it to
remove only files that match the recorded hooks and to restore the backups.

If a recorded `dinput.dll` / `ddraw.dll` hash does not match the file on
disk, uninstall leaves that file alone and keeps the backup rather than
overwriting user changes. `mw4patch.ini` is always removed (the game writes
the Throttle Decay choice to it, so its hash changes), as are the
`mw4hook-*.log` files; a pre-existing `mw4patch.ini` is restored from its
backup.

### Reforged graphics (issue #64)

The **Reforged graphics** checkbox (`--reforged` / `--no-reforged`; off for
a first install, the installed choice on an update) installs MW4Engine
(DIMOSUS.X's DirectX 11 renderer) with our `version.dll` in place of its
own, the movies in MPEG-1 for it (`mw4patch-reforged\movies\`) and the HD
Map Pack (`mw4patch-reforged\maps\`, read in place of the stock maps; the
stock files are never written). The owner confirmed both mods may be
redistributed (2026-12-01).

The pack is about 1 GB, too large for resources in the 32-bit installer, so
`tools/Add-Mw4ReforgedPack.ps1` (run by `New-Mw4Release.ps1` unless
`-NoReforged`) appends it to the installer: the files' bytes, a directory of
`<offset>\t<size>\t<sha256>\t<path>` lines and a 24-byte footer
(`MW4RFGD1`, directory offset and size). The script stops if a path is in
the full 3.1c manifest. A build without the pack shows the option as not
included and leaves an installed pack alone.

Install: every file is written through a temporary file whose SHA-256 is
checked, and recorded as `reforged.file.<path>=<sha256>`; a player's own
`version.dll`, `mw4hook.dll` or `mw4hook.ini` (MW4Engine installed by hand)
is backed up first (`reforged.backup.*`) and restored on uninstall. An
update keeps the player's `mw4hook.ini` (MW4Engine's settings; our Windowed
setting writes its `[display] mode`). The top-level folders the install
creates, and MW4Engine's runtime folders (`Content\TexturesCache`,
`Content\ModelsCache`, `_modtools`) when they were not there before, are
recorded as `reforged.root.<folder>` and removed whole on uninstall, with
MW4Engine's `mw4hook.log` and the other files it writes. A first Reforged
install sets `mw4patch.ini [graphics] renderer=reforged`; an update keeps
the player's choice (the main menu's REFORGED box); unticking the option
removes the pack and sets Classic.

### Settings file renamed (issue #64)

Up to 2.2.0 the settings file was `mw4hook.ini`. MW4Engine, the DX11
renderer, reads its own `mw4hook.ini` from the game folder, so ours is now
`mw4patch.ini`. An update from 2.2.0 or earlier carries the player's
settings (MW5 controls, Throttle Decay, Gyro Aim, aim tuning, full company)
over from `mw4hook.ini`, deletes it, and puts back the file that install had
backed up as `mw4hook.ini.mw4patch-backup` (MW4Engine's settings, if the
player had it installed first). Uninstalling a 2.2.0 install does the same.
An `mw4hook.ini` is treated as ours only when the install record lists it
(`file.mw4hook.ini`) and it has no `[d3d11]` section; MW4Engine's file is
never changed.

Tested 2026-12-01 from a fresh `MekTek.rar` extraction: MW4Engine's
`mw4hook.ini` in the folder, 2.2.0 command-line install (it backed that file
up), decay/gyro/sensitivity changed, new build installed over it (settings
kept in `mw4patch.ini`, MW4Engine's file restored byte for byte), uninstall,
then a 2.2.0 install removed by the new build. The folder matched the full
manifest (1716 files) afterwards.

## Build

```powershell
pwsh ./src/hook/build.ps1      # builds dinput.dll, ddraw.dll, and the config
pwsh ./src/patcher/build.ps1   # builds artifacts/mw4patch.exe and publishes dist/mw4patch.exe
```

The patcher build generates an RC file, compiles the resources with `rc.exe`,
and links both executables (`/MT`, no VC++ redistributable; the GUI build
embeds a Common Controls 6 manifest for visual styles, and both are
`asInvoker`). Use `dist\mw4patch.exe` for command-line testing and
`pwsh ./tools/New-Mw4Release.ps1` for the release installer.

Tested 2026-11-16 from a fresh `MekTek.rar` extraction: GUI install with MW5
ticked (`mw5=1`, `decay=0`), Update with MW5 unticked after setting
`decay=1` (result `mw5=0`, `decay=1`, no hook backups created), GUI
uninstall (full manifest: 0 missing, 0 mismatched, no leftovers), then a
command-line install, game launch to the hook-ready log, uninstall and a
clean full-manifest check.

## Current limitations

- The frontend is still generated at 800x600 and upscaled by the `ddraw.dll`
  proxy; the layout is preserved but the menu art is slightly softer.
- The install record is a simple key/value file, not a signed manifest.
- The patcher does not install or remove the test-only intro skip. That helper
  is separate (`tools/Set-Mw4IntroSkip.ps1`).
- Sound can trigger a DirectSound `CreateSoundBuffer` error in this test
  environment; `-nosound` is used for display testing only.
- AntiHack and multiplayer have not been tested with the patcher installed.
- Launching the raw `MW4Mercs.exe` relaunches it with `-window`; the original
  process exits before the game initializes. The patched shortcuts pass the
  switch directly and skip the relaunch.

## Safety notes

- Always test against a fresh extraction when changing game files.
- The patcher refuses unknown builds. Do not bypass the manifest check for
  release testing.
- Keep the install record and backups until the patch is accepted.
