# Installer (GUI release and mw4patch.exe)

`src/patcher/main.cpp` builds two programs from the same code:

- **`MW4Mercs-ModernizationPatch-Setup.exe`** (`MW4PATCH_GUI`, Windows
  subsystem) is the **release**. `tools/New-Mw4Release.ps1` copies it to
  `dist\MW4Mercs-ModernizationPatch-Setup.exe` for GitHub and keeps an
  identical `dist\MW4Mercs-ModernizationPatch-Setup-<version>.exe` for
  regression testing and the R2 release host.
- **`mw4patch.exe`** (console) is the command-line build, for testing.

For a local GUI installer without staging HD content, run
`pwsh ./tools/New-Mw4Release.ps1 -SetupOnly`. It writes
`artifacts\MW4Mercs-ModernizationPatch-Setup-<version>-local.exe` and
leaves the release manifest alone. The installer can still fetch optional
content unless launched with `--no-download`.

Before replacing installed files, Setup stages both DLLs in the selected
folder and asks Windows to map each image without running its entry point.
If either check fails, Setup removes its temporary files and reports the
failure in the log (exit code 4 in the CLI). This catches application control
blocks such as Windows error 4551. The check does not resolve imported DLLs
or exercise game startup.

## Wine and Steam Deck beta (3.4.1-beta.1, #212)

Run Setup through the **same Wine or Proton prefix as the game**. A prefix
is the Windows environment that Wine creates for an application. A separate
Steam shortcut for the installer can use a different prefix. Select the
folder containing MW4Mercs.exe and the desired HD components as usual.

Under Wine the installer uses the per-user LocalAppData texture cache,
with a temporary directory fallback. Native elevated Windows installations
still require an administrator-only cache. The log shows the cache location.
Wine uses a built-in LZMS decoder even when cabinet.dll exports incomplete
compression functions. Native Windows keeps its own decoder when available.
Both paths verify the expanded size and SHA-256 against the same manifest.

Setup adds missing dinput and ddraw values under the current user's
`Software\Wine\AppDefaults\MW4Mercs.exe\DllOverrides` key in that prefix.
It preserves existing overrides. Uninstall removes only unchanged values
that Setup added. **Play** launches MW4Mercs.exe with `-window` in Wine.

The portable decoder uses the LZMS subset of [wimlib](../src/patcher/wimlib/README.md).
**Decoder licenses** displays the notices and rebuild instructions in the log.
The Windows test forced this decoder for the 12,291 texture entries in the
staged release, with all sizes and hashes matching. Wine, Proton and game
launch on Steam Deck still need field testing.

## GUI installer

Setup opens within the primary monitor's work area, leaving room for the
taskbar. You can resize or maximize the window. If the form is taller than
the window, use the vertical scrollbar, mouse wheel, or **Page Down** to
reach **Install**. **Page Up** moves back toward the game folder. **Tab**
and **Shift+Tab** bring the selected control into view. The installation
log has its own scrollbar and expands when you enlarge the window.

During a texture download, **Cancel textures** stops new work and lets
pending network calls finish or time out. Setup restores any textures
already changed by this run and finishes the other components. A new
installation starts without HD textures. An update retains the previous
texture set. The cache keeps downloaded files and partial transfers for
the next attempt. To resume, select **Upscaled textures** and click
**Update** in the same environment. A genuine verification failure still
triggers rollback.

The window contains the following controls.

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
    allow seven, except Checkmate, Hesperus 2 - Escort and New Avalon -
    Spaceport, which keep three (issue #21). New Avalon - Hacker Run
    allows three lancemates when unticked and seven when ticked. Instant
    Action Mission Play allows seven lancemates on all 55 scenarios with
    either checkbox setting. Wave and Basic Training are unchanged.
  - *Full-strength Solaris opponents* (optional, off by default, issue #39)
    writes `[campaign] solaris_full_strength=1`. Skips the opening fuel
    tank blasts in Solaris Light and Medium matches in both campaign and
    Instant Action Mission Play. Update remembers the installed choice.
  - *Upscaled movies* (optional, ticked by default; issue #52): the 21
    AI-upscaled movies (`tools/hdmovies/`, about 270 MB) into `mw4patch-hd\`,
    which the ddraw proxy shows in place of the game's movies
    (`docs/HOOK.md`). Since 2026-12-11 they are **not embedded in the Setup
    exe** (owner decision: a minor patch must not carry 270 MB of unchanged
    movies): the installer installs them from the
    `MW4Mercs-ModernizationPatch-Movies-<pack>.mw4mov` next to it, or
    downloads that pack from the release host when it is missing (see "The
    download manifest"). A pack that cannot be obtained is a warning, not a
    failed install; movies an earlier install put there stay as they are.
  - *Upscaled textures* (ticked by default; issue #69, owner decisions
    2026-12-11 and 2026-12-12): installs the files listed by the manifest —
    from the `textures\` mirror next to the Setup exe, or fetched one by
    one from the release host when they are missing — into
    `mw4patch-hd-textures\` and `mw4patch-hd-normals\`, and writes
    `[graphics] hd_textures=1` (see "HD content" and "The download
    manifest" below). Only what is missing or changed is ever taken; an
    update whose installed set is current downloads nothing; without any
    manifest to check against the component is kept as installed or
    skipped with a warning.
  - *Remastered pilot portraits* (checked by default, requires *Upscaled
    textures*) controls all 22 lancemates plus Castle and Spectre. To
    restore the original portraits, clear the box and click **Update**.
    Setup saves `[graphics] pilot_portraits=0` in `mw4hook.ini`. The shared
    thumbnail pack stays installed, so weapon and 'Mech art is unchanged.
    Check the box and update again to bring the portraits back. Setup
    remembers this preference while upscaled textures are disabled.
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
`--full-company`, `--solaris-full-strength` / `--no-solaris-full-strength`,
`--hd-movies` / `--no-hd-movies`, `--hd-textures` /
`--no-hd-textures`, `--pilot-portraits` / `--no-pilot-portraits`, and, when
set, `--no-download` and `--manifest-url`).

**Update** re-runs install over an existing install:

- The hook files are replaced (not backed up, since they are ours), and the
  MW5 choice is applied.
- On update, every existing player setting in `mw4hook.ini` is carried over
  (Throttle Decay, Gyro Aim, aim settings, `joystick_none`, `effects_shown`,
  tuning and other options); only the settings the installer manages
  (`controls.mw5`, `aim.track_pointer`, `campaign.*`, `graphics.backend`,
  `graphics.hd_textures`, `graphics.pilot_portraits`) are applied from the
  chosen components. The aim point follows `[controls] mw5` only when the
  MW5 checkbox changes. If an older INI lacks lighting or anti-aliasing, Setup fills
  in `lighting=1` and `antialias=4`. Explicit values, including zero, survive.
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
   company choice, `[campaign] solaris_full_strength` from the Solaris
   choice, `[graphics] backend=d3d11`, `[graphics] hd_textures`
   from whether the textures are installed, and `decay` carried over from
   an existing install),
7. creates `MechWarrior 4 Mercenaries (Windowed).lnk` and updates the existing
   `Shortcut to MW4Mercs.exe.lnk` to use `-window`,
8. sets the game's `Assets\Binaries\imagehlp.dll` (2003) aside as
   `imagehlp.dll.mw4patch-disabled` (issue #35: Windows finds it on the
   game's DLL search path and it stops NVIDIA's DirectDraw hardware path,
   giving the "Hardware Error"); a failure here is only a warning,
 9. with *Upscaled movies*: takes the movies pack from next to the installer
    or downloads it, then creates `mw4patch-hd\` if needed and writes each
    movie (skipped when the file there already has the same hash; a file of
    the same name the patch did not install is the player's own and is kept);
    unticked on an update, removes the movies it installed. The record notes
    the pack's content id (`hd_movies_pack`), so an update with the same pack
    downloads nothing and writes nothing,
 10. with *Upscaled textures* and a manifest to check against (from the
     host, or the copy next to the installer): trusts the installed set
     when the record's digest matches the manifest's (after a cheap
     count-and-bytes check of the two folders, so damage is still found),
     and otherwise takes only the files that are missing or changed —
     each object from the `textures\` mirror, the cache of an unfinished
     run, or the host, decompressed and checked against the manifest's
     SHA-256 before it is written. Setup stages the texture list and
     SHA-256 sidecar and defers removal of obsolete files until step 11,
 11. writes `mw4patch-install.ini` with installed hashes, backup names,
    `aside.imagehlp.dll`, `hd_movies=1|0`, `movie.<name>=<sha256>` per
    installed movie, `hd_dir_created=1` when it made the folder,
    `hd_textures=1|0` and `hd_textures_digest=<digest>`.

Setup stages the install record and replaces it last, after both texture
lists. During an update, files being replaced have temporary
`.mw4patch-old` recovery copies independent of the original uninstall
backups. If a write fails, Setup restores previous files and removes new
ones. A failed restore leaves the recovery copy in place and reports its
path. A later run will refuse to overwrite that copy. After a successful
commit, Setup removes obsolete movies and textures using the previous
records and discards the temporary copies. Workers waiting for a shared
texture download wake on failure, including allocation exceptions.

Uninstall also deletes the movies the record lists (only when their hash
still matches) and `mw4patch-hd\` when the patch created it and it is empty,
and every file `mw4patch-textures.txt` lists (only inside
`mw4patch-hd-textures\` and `mw4patch-hd-normals\`), the folders that leaves
empty, and the list.

Uninstall renames `imagehlp.dll.mw4patch-disabled` back to `imagehlp.dll`
(the 3.1c original, SHA-256 `8b437274...`), so the folder matches the full
manifest again. This is the only game file the patch touches (owner decision
2026-11-19). The game executable is never modified. A raw `MW4Mercs.exe`
launch without `-window` is relaunched once with it; the patched shortcuts
pass the switch directly. (Windowed off still uses GameOS' windowed path as a
borderless window, so keeping `-window` is harmless.)

## HD content (texture objects, movies pack)

The upscaled textures (issue #69, the 'Mech skins' normal maps #173; about
11.4 GB installed) and the HD movies (issue #52, about 270 MB) are both too
large for the installer exe, and neither belongs in a GitHub release asset.
Since 3.0.3 (owner decision 2026-12-12) the textures ship as **one object
per file**, named by the file's own SHA-256, and the installer takes only
what is missing or changed; the movies remain one pack file:
`MW4Mercs-ModernizationPatch-Movies-<pack>.mw4mov` (the `<pack>` stamp
names the content, so unchanged movies keep their name and URL forever).

**Texture objects.** `mw4patch.exe texfiles <list> <out-dir>` stages every
file of the approved pack as `<out-dir>\textures\<sha256>` — the mirror
that `tools\Publish-Mw4Release.ps1` copies to the host as
`https://dl.baakwu.com/textures/<sha256>` — and writes the fragment
`manifest-textures.ini` that `tools\New-Mw4Release.ps1` merges into the
download manifest. Each object is the file whole in a 20-byte `MW4FIL01`
container (magic, kind: 0 stored / 1 LZMS, original size), compressed on
its own with Windows' LZMS (`cabinet.dll`; about 18% smaller than the BC7
textures). Because the name is the content's hash, unchanged content keeps
the same object forever: re-staging after a small texture change compresses
only what changed, identical files share one object (the 2026.12 pack's
12,290 files became 11,957 objects), and publishing uploads only new or
changed objects.

`tools\New-Mw4TextureFiles.ps1 -Pack <approved pack> -Normals <normal
maps>` drives it: `tools/hdtextures/bundle_list.py` lists what the hook
reads (the pack's `index.txt`, `camo.txt`, `sigs.txt` and the files they
name, each `compost\<map>\compost.txt` and its pictures, the normal maps'
`.dds`; leftovers of earlier builds stay out). An offline install works
from the staged folder: the installer reads the copy of the manifest next
to the Setup exe and takes every object from `textures\` without any
network.

The 3.0.2-era `.mw4tex` bundles (`MW4TEX01` part files under 2 GB — a
GitHub asset limit that no longer applies) are deprecated: the host keeps
the 2026.12 ones so 3.0.0-3.0.2 installers still work, `mw4patch.exe
bundle` still writes them, and 3.0.3 updating over a bundle-era install
re-downloads nothing (it hashes the installed files and finds them
current).

## The download manifest

`mw4patch-manifest.ini` (schema=2) on the release host
(`https://dl.baakwu.com/`) is written by `tools\New-Mw4Release.ps1` and
uploaded by `tools\Publish-Mw4Release.ps1`. Its movies keys name the pack
file with its size and SHA-256; its texture keys are the whole file list:
`textures.count`, `textures.bytes`, `textures.download`,
`textures.digest` (the hash of the sorted `path|size|sha` rows) and one
`tex.N=<path>|<size>|<sha256>` row per file (about 1.5 MB in all). The
installer:

- trusts the record's `hd_textures_digest` when it matches the manifest's,
  after a cheap count-and-bytes check of the two texture folders (so a
  deleted or damaged file is still repaired; a same-size corruption in
  place waits for the next content change),
- otherwise hashes the destination of every entry (up to 16 threads) and
  takes only what is missing or changed, object by object: from the
  `textures\` mirror next to the Setup exe, the per-user texture cache
  (`%LOCALAPPDATA%\MW4MercsModernizationPatch\texcache`, or an
  administrator-only `%ProgramData%\MW4MercsModernizationPatch\texcache`
  when elevated on native Windows) left by a run that did not finish, or `textures/<sha>` on
  the host — fetched by up to 16 workers, each file checked against the
  manifest's SHA-256 before it is written. Single objects are capped at
  256 MB and download-allocation failures roll back cleanly,
- removes files an older set installed that the new manifest does not
  name, and the cache folder after every successful install. The sidecar
  file `mw4patch-textures.sha256` records each file's expected SHA-256, so
  modified texture files are kept on update/uninstall instead of being
  deleted (old path-only lists keep the previous behavior).

Both downloads keep interrupted transfers in `.mw4patch-part` files.
Setup checks the bytes received against the response's `Content-Length`
when present, even when WinHTTP reports a clean end of stream. A short
response keeps its prefix for another Range request. HTTP 206 appends at
the saved offset, 200 replaces the partial file, and 416 verifies the
existing file or restarts. If a resumed file fails verification, Setup
tries once from byte zero to recover from a damaged prefix.

The movie pack is checked as downloaded. Texture hashes and sizes describe
the unpacked files. One worker per SHA checks any cached object, replaces
it if damaged, and verifies the unpacked bytes before making a new object
available to other workers. An offline mirror is read-only.

While files are taken, the log shows the overall progress —
`textures: N of M file(s) (A of B MB)` — once as files start landing and
then about once per percent of the files taken. The small objects do not
print their own download percentage (their sha names filled the log
without saying how far the install had come); the movies pack, one large
file, still prints its percentage as it downloads.

`--no-download` (both builds; the regression test uses it) stops all
fetching, and `--manifest-url <url>` overrides where the manifest comes
from (a test helper). An unavailable movie pack produces a warning. If a
required object still fails verification during a texture install, Setup
rolls back the install and keeps the verified cache for the next run.

Run `python tools/tests/test_patcher_downloads.py` on Windows with the
Visual Studio 2022 x86 build tools to exercise WinHTTP and the texture
workers against a local HTTP server. The test uses synthetic data in
temporary folders and needs no game install or release files.

## Publishing to GitHub

After regression testing and owner approval, attach only
`dist\MW4Mercs-ModernizationPatch-Setup.exe` to the GitHub release.
Keep the version in the tag, title and installer. Use the same asset
name on every tag so [the latest installer](https://github.com/BaakWu/Mech4MercsModernization/releases/latest/download/MW4Mercs-ModernizationPatch-Setup.exe)
always resolves. Verify the download against the installer SHA-256 in
the regression summary. Release v3.2.0 also keeps its original versioned
asset for existing links.

## Publishing to the release host

`tools\Publish-Mw4Release.ps1` uploads to the Cloudflare R2 bucket that
serves `dl.baakwu.com` with rclone, skipping what is already on the
remote, so a re-run after a change uploads only that change:

- `MW4Mercs-ModernizationPatch-Setup-<version>.exe` — every release,
  about 1.3 MB, `Cache-Control: max-age=3600`,
- `MW4Mercs-ModernizationPatch-Movies-<pack>.mw4mov` — when the movies
  change; `Cache-Control: immutable`,
- `textures\` — the objects; only new or changed ones go up,
  `Cache-Control: immutable`,
- `mw4patch-manifest.ini` — `Cache-Control: no-store` (it must never be
  stale).

The script validates the manifest against `dist\` (keys, movie hash/size,
every texture row and object presence), uploads the Setup exe, movie pack
and texture objects first, verifies they arrived, and uploads
`mw4patch-manifest.ini` last as the `no-store` cutover. Objects are never
pruned (an older manifest may still name them); `-Prune` removes only
obsolete `MW4Mercs-ModernizationPatch-Textures-*.mw4tex` bundles — released
Setup exes and movie packs are kept. This is the owner's own host only: the
GitHub release (owner decision 2026-12-11) carries just the Setup exe and
links the download URLs.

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
                       [--solaris-full-strength | --no-solaris-full-strength]
                       [--hd-movies | --no-hd-movies]
                       [--hd-textures | --no-hd-textures]
                       [--pilot-portraits | --no-pilot-portraits]
                       [--no-download] [--manifest-url <url>]
mw4patch.exe uninstall [install-dir] [--yes]
mw4patch.exe verify    [install-dir]
mw4patch.exe info      [install-dir]
mw4patch.exe texfiles  <list> <out-dir>          (stage texture objects + fragment)
mw4patch.exe bundle     <list> <out-dir> [<pack version>]   (texture bundles, deprecated)
mw4patch.exe moviespack <folder> <out-dir> [<pack version>]  (movies pack)
```

Use `--no-pilot-portraits` to keep the original portraits with HD textures
and `--pilot-portraits` to enable the replacements. Omitting both keeps
the previous setting, defaulting to on for fresh and older installs.

If `install-dir` is omitted, the current directory is used. Without `--mw5` /
`--no-mw5`, install keeps the installed MW5 setting (off on a first install);
the same for `--full-company` / `--no-full-company` and
`--solaris-full-strength` / `--no-solaris-full-strength`. Without `--hd-movies` /
`--no-hd-movies` and `--hd-textures` / `--no-hd-textures`, each HD component
keeps the installed choice, on for a first install (owner decision
2026-12-11): the installer takes what it needs from next to `mw4patch.exe`
or downloads it from the release host; `--no-download` stops the fetching
(the regression test uses it), and `--manifest-url` overrides where the
manifest comes from (a test helper). A new `--mw5` / `--no-mw5` also sets
`[aim] track_pointer` to match; otherwise an existing `track_pointer` is
kept, so an update never turns off the aim point on its own. The pack
version of `moviespack` names the movies pack's content (dated, e.g.
`2026.12`), not the patch: unchanged movies keep their file name and URL.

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
`pwsh ./tools/New-Mw4Release.ps1` for the release installer. Since 2026-12-11
no HD content is embedded in either exe: the hook DLLs and `mw4hook.ini` are
all that the resources carry, and the HD packs are built separately
(`tools/New-Mw4MoviesPack.ps1`, `tools/New-Mw4TextureBundles.ps1`) into
`dist\`, where `tools/New-Mw4Release.ps1` finds them.

Tested 2026-11-16 from a fresh `MekTek.rar` extraction: GUI install with MW5
ticked (`mw5=1`, `decay=0`), Update with MW5 unticked after setting
`decay=1` (result `mw5=0`, `decay=1`, no hook backups created), GUI
uninstall (full manifest: 0 missing, 0 mismatched, no leftovers), then a
command-line install, game launch to the hook-ready log, uninstall and a
clean full-manifest check.

Tested 2026-12-11 from a fresh `MekTek.rar` extraction, with the movies out
of the exe (owner decision 2026-12-11): a real movies pack
(`MW4Mercs-ModernizationPatch-Movies-2026.12.mw4mov`, 21 movies, 266 MB)
installed all 21 movies hash-verified; an update with the same pack wrote
nothing ("21 already up to date"); uninstall removed them and left the full
manifest at 1716/1716. The download path was tested with a local HTTP
server and `--manifest-url`: manifest fetch, pack download with resume
support, SHA-256 check, install, and the downloaded file removed again
afterwards (that test found and fixed an unconditional `WINHTTP_FLAG_SECURE`
that broke plain-HTTP manifests, and added the WinHTTP proxy-mode
fallback). `tools/New-Mw4Release.ps1` was run end to end with a stand-in
one-part bundle: it read both pack headers, hashed the files, and wrote a
correct `mw4patch-manifest.ini`. A GUI smoke test confirmed the movies
checkbox finds the pack next to the Setup exe and both HD components
default to ticked.

Tested 2026-12-12, the per-file textures of 3.0.3 (owner decision
2026-12-12) against disposable copies of the game, with the staged mirror
(`mw4patch.exe texfiles` of the approved `hd-textures-doneg01c` +
`hd-normals` pack: 12,290 files, 11,957 objects, 8.1 GB): a fresh install
wrote all 12,290 files from the mirror (10 of 10 spot-checked against the
manifest); an update over a bundle-era 3.0.2 install hashed everything and
wrote nothing; the record-digest fast path confirmed the folders with a
count-and-bytes check; deleting three files and corrupting one led to
exactly "4 changed or missing ... 4 written, 12286 already up to date",
repaired from the mirror; uninstall removed all 12,290 and the folder
matched the full manifest at 1716/1716. Two real bugs were found and fixed
on the way: the fast path first trusted the record's digest blindly (damage
after an install was never repaired), and identical files could race two
workers onto the same object path (staging now dedupes by hash; the
installer claims shared objects and the other workers wait). The
per-object HTTP fetch was not covered by an automated local test — the
owner tests 3.0.3 against the live host instead; the code path is the
proven `HttpFetchFile` worker fetch with a claim-and-wait for shared
objects. The progress display was then changed (the owner asked for an
overall "how many of how many" line instead of the per-object
`downloading <sha>: NN%` lines): tested against a local HTTP server with
a 400-file stand-in pack, a fresh install wrote all 400 hash-verified
with `textures: N of 400 file(s)` lines and no per-file lines, a second
run was a no-op, and deleting three files and corrupting one repaired
exactly those four. A live install then hung near the end of the file list
(12212 of 12290): a worker waiting for a shared object slept on
"something failed" only, so it never woke when the owner finished the
object successfully. The wait now wakes on that object's own state, and a
40-file test with every object shared by two files installs all 40.

On 2026-12-29, the local 3.3.5 download fix was tested on a fresh
3.1c extraction with an empty cache and no HD files beside the CLI.
The live host supplied all 12,291 texture files and the 21-movie pack.
All installed textures matched the live manifest, including
`mw4patch-hd-textures/bedbf9c05e4c3de0.dds`. The downloaded pack matched
the manifest and all 21 movie hashes matched the install record. After
uninstall, all 1,716 original files matched the full game manifest.
The loopback tests also covered a response cut at byte 350,000, a
damaged prefix, ignored ranges, HTTP 416, a corrupt full response and
32 destinations sharing a cached object.

On 2026-12-29, release 3.4.0 passed the full regression test on a
fresh 3.1c extraction: 28 PASS, 0 FAIL, 1 SKIP (CTRL-1, no controller
plugged in). The installer logged `Remastered pilot portraits: on` on
install and update and the ddraw log read
`menu: 278 thumbnail signatures loaded, pilot portraits on`; the
update kept the player's `decay`, `gyro` and `native_res` values.
Uninstall restored `imagehlp.dll` and matched the full manifest at
1716/1716. CAMO-1 missed the new-pilot log line within 10 s in the
first session and passed in the replayed session, with `LAB-3` and
`VAN-1` following it (the test's menu automation, not the game).

## Current limitations

- New installs render the menus and MechLab at up to 2400x1800.
  Updates preserve `[frontend] native_res=0` for players using 800x600 rendering.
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
