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
  - *Upscaled textures* (ticked when the texture bundles are next to the
    installer; issue #69, owner decision 2026-12-11): installs the
    `MW4Mercs-ModernizationPatch-Textures-<version>-<k>of<n>.mw4tex` files
    found next to the Setup exe into `mw4patch-hd-textures\` and
    `mw4patch-hd-normals\` and writes `[graphics] hd_textures=1` (see
    "Texture bundles" below). Without the bundles the checkbox is disabled
    and says so; an update without them keeps installed textures.
  - Since 3.0.0 the **Direct3D 11 renderer** and its per-pixel lighting are
    part of the required component, with no checkbox (owner decision
    2026-12-11): every install writes `[graphics] backend=d3d11` and the
    shipped `[graphics] lighting=1`. Ctrl+F10 in a mission switches the
    whole new look (lighting and textures) off and on (`docs/D3D11.md`).
- **Play** (enabled when the patch is installed) starts the game through the
  patch's windowed shortcut, or `MW4Mercs.exe -window` when the shortcut is
  missing, and closes the installer.
- **Install** (shows **Update** when already installed), **Uninstall**,
  **Close**, and a log of the install output.

Install/uninstall run on a worker thread; the result is shown in a message
box. If the folder is not writable (Program Files), the installer offers to
restart itself elevated (`runas`, passing `--dir "<folder>"`, `--mw5`,
`--full-company`, `--hd-movies` / `--no-hd-movies` and `--hd-textures` /
`--no-hd-textures`).

**Update** re-runs install over an existing install:

- The hook files are replaced (not backed up, since they are ours), and the
  MW5 choice is applied.
- The player's Throttle Decay, Gyro Aim, aim point (`[aim] track_pointer`)
  and other aim settings from the installed `mw4hook.ini` are kept. The aim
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
- `mw4hook.ini`,
- the 32-file 3.1c core manifest,
- the known-good `options.ini` template.

On install it:

1. verifies `MW4Mercs.exe` against the supported 3.1c SHA-256,
2. verifies all 32 core files against the embedded manifest,
3. refuses to run while `MW4Mercs.exe` is running,
4. backs up `options.ini`, any conflicting `dinput.dll` / `ddraw.dll` /
   `mw4hook.ini`, and the existing game shortcut,
5. patches the `[graphics options]` display keys to 1024x768, 32-bit, and
   `windowed=true` (the Options > Video > Windowed checkbox; see
   `docs/HOOK.md`); a first install also sets the game's own quality
   settings to their highest (autoconfig's Ultra High values with
   anti-aliasing on: detail textures, shadows, water, lod, compositing=3;
   owner 2026-12-08: every current PC runs the original at maximum). An
   update keeps the player's values,
6. extracts `dinput.dll`, `ddraw.dll`, and `mw4hook.ini` (with `[controls]
   mw5` set from the MW5 choice, `[campaign] full_company` from the full
   company choice, `[graphics] backend=d3d11`, `[graphics] hd_textures`
   from whether the textures are installed, and `decay` carried over from
   an existing install),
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
10. with *Upscaled textures* and a complete bundle whose id differs from the
   installed one: installs every file of the bundle (each checked by its
   SHA-256), removes files an older bundle installed that the new one does
   not have, and writes the list of installed files to
   `mw4patch-textures.txt`; the same bundle again is left as it is.
   Unticked, removes the installed textures,
11. writes `mw4patch-install.ini` with installed hashes, backup names,
   `aside.imagehlp.dll`, `hd_movies=1|0`, `movie.<name>=<sha256>` per
   installed movie, `hd_dir_created=1` when it made the folder,
   `hd_textures=1|0` and `hd_textures_bundle=<id>`.

Uninstall also deletes the movies the record lists (only when their hash
still matches) and `mw4patch-hd\` when the patch created it and it is empty,
and every file `mw4patch-textures.txt` lists (only inside
`mw4patch-hd-textures\` and `mw4patch-hd-normals\`), the folders that leaves
empty, and the list.

## Texture bundles

The upscaled textures (issue #69) and the 'Mech skins' normal maps (#173),
about 11.4 GB, are too large for the installer exe and for one GitHub
release file (2 GB at most). The release carries them as separate files,
`MW4Mercs-ModernizationPatch-Textures-<version>-<k>of<n>.mw4tex`, each under
2,000,000,000 bytes; the player puts all of them next to the Setup exe.

Format (`src/patcher/main.cpp`, "Upscaled texture bundles"): a 64-byte
header (`MW4TEX01`, part, parts, a 16-byte bundle id, entries in this part
and in all parts, bytes installed, the part file's size), then entries of
whole files: path (UTF-8, relative to the game folder, only under the two
texture folders), kind (stored, LZMS, or a copy of an identical file listed
before), size and SHA-256. Each file is compressed on its own with Windows'
LZMS (`cabinet.dll`, the Compression API; Windows 8 and later), about 18%
smaller than the BC7 textures (zip: 16%, 7-Zip LZMA: 26%, measured
2026-12-11). The installer reads the parts in order, decompresses and checks
the files on up to 8 threads, and refuses a bundle whose parts are missing,
cut short, or hold a path outside the texture folders. The bundle id is a
hash of every path and its content.

Built by `tools/New-Mw4TextureBundles.ps1 -Pack <approved pack> -Normals
<normal maps>` (or `tools/New-Mw4Release.ps1 -TexturePack ... -NormalMaps
...`): `tools/hdtextures/bundle_list.py` lists what the hook reads (the
pack's `index.txt`, `camo.txt`, `sigs.txt` and the files they name, each
`compost\<map>\compost.txt` and its pictures, the normal maps' `.dds`;
leftovers of earlier builds stay out, identical files are stored once), and
`mw4patch.exe bundle <list> <out-dir>` compresses them on every core.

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
                       [--hd-movies | --no-hd-movies]
                       [--hd-textures | --no-hd-textures]
mw4patch.exe uninstall [install-dir] [--yes]
mw4patch.exe verify    [install-dir]
mw4patch.exe info      [install-dir]
mw4patch.exe bundle    <list> <out-dir>
```

If `install-dir` is omitted, the current directory is used. Without `--mw5` /
`--no-mw5`, install keeps the installed MW5 setting (off on a first install);
the same for `--full-company` / `--no-full-company`. Without
`--hd-textures` / `--no-hd-textures`, the textures are installed when the
bundles are next to `mw4patch.exe` or already installed. A new `--mw5` /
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
mw4hook.ini.mw4patch-backup
Shortcut to MW4Mercs.exe.lnk.mw4patch-backup
```

`mw4patch-install.ini` records the tool version, UTC timestamp, target hash,
installed file hashes, shortcut names, and backup names. Uninstall uses it to
remove only files that match the recorded hooks and to restore the backups.

If a recorded `dinput.dll` / `ddraw.dll` hash does not match the file on
disk, uninstall leaves that file alone and keeps the backup rather than
overwriting user changes. `mw4hook.ini` is always removed (the game writes
the Throttle Decay choice to it, so its hash changes), as are the hook's
logs (`mw4hook-logs\`, the folder removed when nothing else is in it, and
any `mw4hook-*.log` older builds left in the game folder); a pre-existing
`mw4hook.ini` is restored from its backup.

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
