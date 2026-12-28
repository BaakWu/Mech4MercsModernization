# AGENTS.md — working guide for this repository

This file is the entry point for any AI agent or contributor working on this
project. Read it before changing code, running the game, or touching a game
install.

## 1. Mission

Build a small, auditable Windows patch for **MechWarrior 4: Mercenaries** that
makes the existing 3.1c game behave correctly on modern systems.

This is **not** an engine rewrite, a source port, or a competitor to MekTek
Rebirth. The product is a runtime patch that:

- fixes modern-Windows display and input defects
- keeps MekTek AntiHack intact
- is reversible: removing its files restores the stock game
- changes no game file on disk and does not redistribute game files.
  One owner-approved exception (2026-11-19, issue #35): the installer sets
  the game's old `Assets\Binaries\imagehlp.dll` aside (renamed to
  `imagehlp.dll.mw4patch-disabled`) because it breaks NVIDIA's DirectDraw
  hardware path, and uninstall renames it back.
  Second owner decision (2026-11-28, issue #52): the installer ships
  AI-upscaled copies of the game's 21 movies as an optional component
  (`mw4patch-hd\`, about 270 MB; the originals are untouched and still
  played for sound and timing). The copies are built locally
  (`tools/hdmovies/`, into the gitignored `hd-movies\`) and never committed.
  Amended 2026-12-11: the movies are no longer embedded in the Setup exe.
  They ship as one pack file, `MW4Mercs-ModernizationPatch-Movies-<pack>
  .mw4mov` (owner decision below), which the installer installs from next
  to the exe or downloads; the Setup exe is about 1.3 MB.
  Third owner decision (2026-12-11, release 3.0.0): the upscaled textures
  and the 'Mech skins' normal maps (issues #69, #173; about 11.4 GB, the
  approved pack) ship as separate release files, installed by the installer
  into `mw4patch-hd-textures\` and `mw4patch-hd-normals\` and removed on
  uninstall. Built locally, never committed.
  Fourth owner decision (2026-12-11, the download scheme, which applies to
  both HD packs): the packs are named by their own **content version** (a
  dated stamp like `2026.12`, set at build time), not by the patch version,
  so unchanged content keeps the same file name and the same URL forever
  and a minor patch release ships only the ~1.3 MB Setup exe. The installer
  takes each pack from next to the Setup exe (that still wins, for offline
  installs) or, when it is missing, downloads it from the owner's release
  host, `https://dl.baakwu.com` (a Cloudflare R2 bucket), guided by
  `mw4patch-manifest.ini`: every download is checked by SHA-256 and size,
  resumes from a partial file, and is never fetched again when the install
  record's content id matches. A pack that cannot be obtained is a warning,
  never a failed install. `tools/Publish-Mw4Release.ps1` uploads with
  rclone (packs immutable-cached, the manifest `no-store`); the old
  one-download Full zip is retired (`tools/New-Mw4FullZip.ps1` deleted),
  and the GitHub release carries only the Setup exe and links the pack
  URLs.
  Fifth owner decision (2026-12-12, 3.0.3, the textures): the texture
  bundles are replaced by **one object per file**, named by the file's own
  SHA-256 (`textures/<sha>` on the host, the `textures\` mirror next to the
  Setup exe for offline installs). The manifest lists every file
  (`tex.N=path|size|sha`, schema=2) with a digest of the whole set, and the
  installer takes only what is missing or changed — a texture revision
  costs the owner an upload of just the changed objects and the player a
  download of just the changed files, instead of 8 GB of new bundle parts.
  Unchanged content keeps its object and URL forever, and objects are never
  pruned. The 2026.12 `.mw4tex` bundles stay on the host until no released
  installer downloads them; 3.0.3 updating over a bundle-era install
  re-downloads nothing.
- only acts on the supported build (every patch site is found by a unique
  byte pattern; anything else leaves the game untouched)

The release artifact is a **GUI installer**,
`MW4Mercs-ModernizationPatch-Setup.exe` (built by
`tools/New-Mw4Release.ps1` from `src/patcher/` with `MW4PATCH_GUI`). It finds
or asks for the game folder, verifies 3.1c, and installs:

- windowed mode and the display fixes (required),
- the Throttle Decay setting (always included; off until switched on in
  Options > Game),
- optionally the MechWarrior 5-style controls (`[controls] mw5`), for players
  who want them; unticked keeps MW4's controls.
- optionally the full company in campaign missions (`[campaign]
  full_company`, issue #21, experimental) allows seven lancemates except
  on solo missions and three missions that keep three lancemates each
  (Checkmate, Hesperus 2 - Escort and New Avalon - Spaceport).
  New Avalon - Hacker Run follows Full company (three lancemates off,
  seven on, owner decision 2026-12-27). Instant Action
  Mission Play allows seven on all 55 scenarios regardless of this option.
  Wave and Basic Training keep their original limits.
- optionally (ticked by default) the upscaled movies (issue #52): installed
  from the movies pack (`...Movies-<pack>.mw4mov`) next to the Setup exe or
  downloaded from the release host (`docs/PATCHER.md`, "HD packs").
- the Direct3D 11 renderer with per-pixel lighting, always (owner decision
  2026-12-11, release 3.0.0: `[graphics] backend=d3d11`, `lighting=1`, no
  installer option; Ctrl+F10 in a mission switches the new look off;
  `docs/D3D11.md`). Until 3.0.0 it was an unticked experimental option.
- the upscaled textures (issue #69, ticked by default with the file count
  and size shown): the files the manifest lists, taken one by one from the
  `textures\` mirror next to the Setup exe or fetched from the release host
  when missing, into `mw4patch-hd-textures\` and `mw4patch-hd-normals\`
  (owner decisions 2026-12-11 and 2026-12-12: the textures ship with the
  release, on by default; one object per file, only what is missing or
  changed is taken; Ctrl+F10 switches back to the original look). They are
  too large for the exe and for a GitHub release file
  (`docs/PATCHER.md`, "HD content").

Its **Play** button starts the game through the patch's windowed shortcut.

It backs up what it changes, writes an install record, updates an existing
install in place (keeping the player's Throttle Decay choice), and
uninstalls back to a folder that matches the full 3.1c manifest.
`mw4patch.exe` is the command-line build of the same code for testing.
(2026-11-16: zip release replaced by the installer.)

The product name is **MechWarrior 4 Mercenaries Modernization Patch**. GitHub
releases are titled `MechWarrior 4 Mercenaries Modernization Patch (x.y.z)`
with tag `vx.y.z` (2026-11-17: "Windowed Patch" retired; past titles renamed).
Attach only `dist\MW4Mercs-ModernizationPatch-Setup.exe` to each new
GitHub release so the website's `releases/latest/download/` link stays
valid. The versioned copy is for regression testing and R2.

## 2. Supported baseline

The supported game is **MechWarrior 4: Mercenaries 3.1c**, version
`51.03.01.0030`.

| Field | Value |
|---|---|
| `MW4Mercs.exe` version | `51.03.01.0030` |
| `MW4Mercs.exe` SHA-256 | `72bbb1ba3e5e5e7dc7607ca403f3d9aca301d0b16814a6b577bda7ec5c922b41` |
| Reference manifest | `manifests/mw4-mercs-3.1c-core.sha256` |
| Full manifest | `manifests/mw4-mercs-3.1c-full.sha256` |

The local baseline copy and legacy patch media are intentionally excluded from
Git. They are local test inputs only:

```text
MekTek.rar              pristine distribution archive (gitignored, immutable)
MekTek/                 extracted local 3.1c game distribution (gitignored)
mekTekpatchPacks/       legacy MTX patches/hotfixes (gitignored)
```

Do not commit any of these. Do not use the legacy MTX client as the normal
install path. Do not apply the old incremental patches or `0030a/b/c` hotfixes
to the verified 3.1c baseline.

### 2.1 Pristine test source

`MekTek.rar` is the canonical, immutable test source. It contains the publicly
available MechWarrior 4: Mercenaries distribution at the supported 3.1c patch
version.

- SHA-256:
  `8c8a2c192834a597862cce19e4215d563f93de46872eff8fd1980d47bb417a34`
- Size: 1,820,457,699 bytes
- It is gitignored and must never be committed.
- **Do not modify, rename, repack, delete, or overwrite `MekTek.rar`.**
- The only permitted operation on it is **reading/extracting** it to create a
  fresh test install.
- Never extract over an existing install. Delete the extracted `MekTek/`
  directory first, then extract again.
- Verify the archive hash before and after extraction.
- Verify the extracted install with the core manifest before running tests.

Use the reset helper for every destructive or binary-patch test:

```powershell
pwsh ./tools/Reset-Mw4TestInstall.ps1 -Force
```

This deletes the extracted `MekTek/` folder, re-extracts it from `MekTek.rar`,
and verifies the core hash manifest. It never writes to the RAR. Since
2026-12-11 it also backs up `RESOURCE\Pilots` (the player's pilot saves,
which the archive's own `Fooby` demo pilot does not cover) to
`artifacts\reset-pilots-<time>` before the wipe and restores them into the
fresh install afterwards, keeping the newest three backups; a roster found
empty pulls the newest surviving backup back (resets run before 2026-12-11
had no protection, and two real pilot profiles were lost that way; both
still survive in the HD-test backups, `Pilots.orig`, and `Bubblewhip` was
restored from the newest of them). A clean extraction was verified
against the 32-file core manifest with 32/32 matches.

## 3. First release scope

### 3.0 Scope change (2026-11-15)

The **initial release is now only a windowed-mode patch**: launch windowed at
1024x768, keep the in-game resolution menu working, and the Options > Video
Windowed setting. The other items in 3.1 move to later releases. Problems
found in play testing of the windowed/fullscreen work (fullscreen setting not
sticking, MechLab/FMV placement, mission rendering artifacts, garbled audio)
are tracked in `docs/KNOWN-ISSUES.md` and must be resolved or the related
parts disabled before release.

### 3.1 Required in the first public patch (original list)

1. Launch the game in **windowed mode at 1024x768**.
2. Keep the **in-game options menu resolution controls working** so the player
   can change resolution from the game UI.
3. Fix the **mouse aiming dead zone**: the game subtracts a dead zone every
   frame, so higher frame rates make aiming worse. Aiming must be smooth at any
   frame rate.
4. Fix the mouse **sticking while the legs turn to follow the torso**.
5. Fix the **torso drifting down and right** when Windows display scaling is
   above 100%.
6. Make **menu buttons accept the first click**; a quick second click must not
   be lost.
7. Start on the **main monitor** and show the game picture immediately instead
   of a black screen until the window is clicked.
8. Fix **texture mipmap garbage** when `options.ini` names a second video card.
9. Fix crashes caused by the game's outdated **`imagehlp.dll`** interaction
   with current NVIDIA drivers.
10. Fix the **menu message-dispatch crash**.
11. A failed display-mode switch must not leave the game in **16-bit color**;
    every successful mode must be 32-bit.
12. **MekTek AntiHack must remain active and untouched.**

These are **compatibility and behavior fixes only**. The game must continue to
look like the original 2002 release.

#### Visual fidelity (non-negotiable)

Do **not** add a new rendering pipeline or visual changes. In particular, do
not add or replace:

- the DirectX 7 renderer with DX11, Vulkan, or another rendering backend
- deferred/HDR rendering, tonemapping, bloom, TAA, HBAO, or baked GI
- cascaded shadows, cloud shadows, new searchlight/volumetric effects
- new water, waves, foam, reflections, or caustics
- terrain meshes, terrain textures, grass, rocks, clutter, or sky replacements
- texture, model, material, decal, or particle replacements
- menu fonts, HUD styling, MechLab supersampling, or anisotropic filtering
- widescreen/ultrawide/FOV/HUD layout changes
- 64-channel audio changes

Owner decision (2026-11-17, issue #27): the lance roster's 'Mech names,
which were 6-texel images stretched blocky next to the TrueType pilot names,
are redrawn from the game's own MicroStyle Bold Extended font (the typeface
of those images, shipped as `.d3f` fonts) at the screen resolution. Same
face, place and colour; only the sharpness changes. `[hud] names=0` turns it
off.

Owner decision (2026-12-03, issue #70): a Direct3D 11 backend may replace
the game's Direct3D 7 path, on the condition that it draws **the same
picture** (no new shaders; checked by frame comparison against the Direct3D 7
path, `docs/D3D11.md`). It stays opt-in (`[graphics] backend=d3d11`) until
that check passes, and the rules above still apply to what it draws. New
visuals on top of it (#71) and upscaled textures (#69) are separate,
switchable layers. Owner decision (2026-12-11, release 3.0.0): Direct3D 11
is always on, with no option to change it, and the upscaled textures and the
per-pixel lighting (#173, the "Shaded" look) are on by default. One key,
Ctrl+F10, switches the whole new look (lighting, textures, anti-aliasing)
back to the original picture and on again; the release has no Ctrl+F11 or
Ctrl+F9 (owner decision 2026-12-11).
Reforged (MW4Engine, #64) is tabled: its look clashed with
the original art.

The owner accepted the lighting and shadow work (#177) as complete on
2026-12-14 after play review on Eaton – Bandit Hideaway. On 2026-12-18
the owner unified all graphics switches under Ctrl+F10. Skin highlights,
terrain lighting, spot and projector lights, firelight and shadows follow
the same switch as textures and anti-aliasing. The status reads
`remastered on` or `remastered off`.
The single directional shadow map includes 'Mechs, vehicles and foliage.
Opaque buildings also cast shadows in the separate local-light atlas
used for searchlights, explosions and weapon flashes. Smoke sprites can
receive firelight. No cascades or volumetric effects.

Owner decision (2026-12-04, issue #69): **upscaled textures** are allowed as
an exception to the texture-replacement rule above, on these conditions:

- **Player's choice, Classic always available.** It is an opt-in mode the
  player can switch on and off while playing (first version: a hotkey,
  `[graphics] hd_textures_key`, default Ctrl+F11). Switched off, the game
  draws exactly the stock textures.
- **Same art, more resolution.** Every replacement is made from the game's
  own texture, never a new or photoreal asset. Each one must pass a
  shrink-back check (scaled back to the original size it matches the
  original within a stated tolerance; otherwise it falls back to a plain
  upscale), keep the original's colours, and keep alpha-tested edges hard.
  The original texture stays a mip level, so distant surfaces look as stock.
- **Direct3D 11 only.** Replacements are swapped in at the texture upload in
  the Direct3D 11 backend and live only on the GPU (no large-address-aware
  change to `MW4Mercs.exe`; see the #69 comment).
- **Not committed.** The pack is built locally (`tools/hdtextures/`, into a
  gitignored folder), like the movies. How it ships to players (installer
  component or separate download) is a separate owner decision.
- Owner approval of each texture category from side-by-side screenshots
  before it is enabled.
- Owner decision (2026-12-04): anisotropic filtering (16x) is part of the
  upscaled mode (the same switch; Classic keeps the game's own filtering),
  an exception to the anisotropic-filtering exclusion above.
- Owner decision (2026-12-04): the ground near the camera, which the game
  composites at run time from its terrain layers, is composited again on
  the GPU from upscaled copies of those same layers; replacement or
  reinterpreted terrain art (as MW4Engine's) is not wanted.

The windowed 1024x768 mode and working in-game resolution menu are
compatibility requirements, not a visual overhaul. Keep the original 4:3
presentation and original assets.

### 3.2 Backlog (not first release)

13. **MechWarrior 5-style controls** — implemented (2026-11-16) as an opt-in
    option, `[controls] mw5=1` (`docs/HOOK.md`). Design agreed with the
    owner: W/S throttle (twice MW4's rate), S runs through zero into reverse,
    Throttle Decay (a W/S throttle eases back to 0 in both directions after
    release, ease-out curve; presets and X hold; owner confirmed 2026-11-25
    that this, not reverse-only decay, is the intended behavior), A/D
    turn, and an MW5-style key layout applied by the Controls DEFAULT button
    (X full stop, P power, numpad presets, ...; Flush Coolant stays on F,
    Center Legs To Torso keeps Shift+Space). MW4 already had W/S/A/D with a
    held throttle and S into reverse; the original "binary throttle" note was
    inaccurate.

## 4. Known technical facts

### 4.1 The Hardware Error is a configuration bug

The "Your current hardware or driver setup is not compatible with MechWarrior 4"
dialog can be caused by an invalid `options.ini`, not by an unsupported GPU.

Observed broken values:

```ini
videodriverindex=-1
screenwidth=0
screenheight=0
bitdepth=65535
```

A valid 32-bit mode with a non-zero resolution launches the same install on
Windows 11 with an AMD Radeon AI PRO R9700. `tools/Repair-Mw4Config.ps1` writes
a known-good configuration and backs up the old file first.

### 4.2 `-window` exists, but does not honor the requested size

The game has a real `-window` command-line switch. It was confirmed in the
decompilation tools (`tools/run_debug.ps1`) and by launching the 3.1c build.

However, with the 3.1c binary, `-window` always produced an **806x629 window**
(800x600 client area plus borders), regardless of `options.ini`:

| Requested `screenwidth` | Actual window |
|---:|---:|
| 640 | 806x629 |
| 1024 | 806x629 |
| 1280 | 806x629 |
| 1600 | 806x629 |

Therefore **the first goal is not solved by config alone**. A runtime display
hook or a window/resolution patch is required to get a 1024x768 window.

### 4.3 The game already has an in-game resolution menu

The retail oracle shows five resolution modes:

| Index | Resolution |
|---:|---:|
| 0 | 640x480 |
| 1 | 800x600 |
| 2 | 1024x768 |
| 3 | 1280x1024 |
| 4 | 1600x1200 |

Relevant oracle functions:

- `FUN_0061A160` reads `options.ini` `[graphics options] screenwidth` and maps
  it to a resolution index.
- `FUN_0061AA30` writes `ScreenWidth`/`ScreenHeight` from that index.
- `FUN_0061A510` loads the `Resolution` option for the options UI.

The first release should make this existing menu work correctly on modern
Windows first.

3.1c's list has 29 sizes (up to 2560x1600, 3840x2400 and three spanning
sizes). Updated 2026-11-21 (issue #38): the hook now lists 28 general sizes
up to 3840x2160, including 1440p, 1600p and 3440x1440 (29 since 2026-11-25:
2560x1080 added, issue #45). Two in-memory fixes
make them playable: `d3dim700.dll` has two 2048 px render-target checks
(the ddraw proxy patches both), and `HUDNumberText::GetIndex` has no 1440 or
2160 text sets (detoured to the 1600/2400 sets). 2048x1536 still stops on
the loading screen and stays out. Large monitors use Windowed off, which
scales the picture (`docs/HOOK.md`).

### 4.4 The decompilation is a different binary

A local clone of
[Mech4MercDecomp](https://github.com/mech4decomp/Mech4MercDecomp), for example
at `..\Mech4MercDecomp`, is a byte-identical oracle for the **retail PR1**
build:

| | Retail PR1 oracle | Our supported 3.1c build |
|---|---|---|
| Version | `50.07.01.2105` | `51.03.01.0030` |
| `MW4Mercs.exe` size | 3,915,776 bytes | 1,448,960 bytes |
| SHA-256 | `deb0cb7f...` | `72bbb1ba...` |

The oracle's VAs, function offsets, and hashes **do not transfer directly** to
the 3.1c binary. Use it as a behavior map and documentation source, not as a
byte-patch source.

Implications for the implementation:

- A static `MW4Mercs.exe` patch based on oracle addresses will be wrong.
- We need pattern scanning, binary diffing, or runtime hooks for 3.1c.
- A runtime hook is preferred for the first release because it avoids
  rewriting the executable and keeps AntiHack untouched.

### 4.5 Do not break online integrity

The retail join handshake hashes the code bytes of 15 resource-loader
functions plus one mission archive entry. Static patches inside those regions
can cause `Player_Reject` on multiplayer join. If we patch the executable, we
must know exactly what is hashed and verify multiplayer behavior.

This is another reason to prefer a runtime proxy-DLL hook over static
executable edits.

### 4.6 AntiHack

MekTek AntiHack must stay active. Do not disable, bypass, or patch out
AntiHack.

## 5. Recommended technical direction

A **runtime hook** shipped in a GUI installer:

```text
MW4Mercs-ModernizationPatch-Setup.exe   (src/patcher, MW4PATCH_GUI)
  - verifies the 3.1c build and core files
  - installs dinput.dll, ddraw.dll, mw4hook.ini (embedded), optional MW5 controls
  - backs up options.ini / shortcut / conflicting files, writes an install record
  - updates in place; uninstall restores the original folder

mw4patch.exe                  command-line build of the same code (testing)

dinput.dll / ddraw.dll          native runtime hook
  - loaded by MW4Mercs.exe
  - pattern-scans the 3.1c binary
  - hooks display/window, mouse input, menu dispatch, imagehlp
  - applies fixes only when enabled in an ini file
  - does not modify AntiHack
```

> **Loading note (measured):** the supported 3.1c executable is PECompact
> packed. It does not load a local `version.dll`, and a local `ddraw.dll` is
> loaded too late to affect startup decisions. It does statically import
> `dinput.dll`, so the development hook uses a `dinput.dll` proxy. It relaunches
> a process started without `-window` and the patched shortcuts pass the switch
> directly. See `docs/HOOK.md`.

## 6. References

### In this repository

| Path | What to read |
|---|---|
| `docs/BASELINE.md` | 3.1c hashes, known-good config, MTX-chain differences |
| `docs/PATCHING.md` | MTX ZIP layout, why the old patcher is unreliable |
| `docs/REBIRTH.md` | Rebirth status and the unverified Phase 2 claim |
| `docs/ROADMAP.md` | Milestones and non-goals |
| `docs/HOOK.md` | Development `dinput.dll` hook: windowed mode, Windowed checkbox, frontend scaling |
| `docs/D3D11.md` | Direct3D 11 backend (issue #70): what the game uses of DirectDraw / Direct3D 7 (API census), the backend design and plan; the Ctrl+F10 effects switch and per-pixel lighting (#71, #173) |
| `docs/KNOWN-ISSUES.md` | Open problems from play testing (rendering, audio, fullscreen) |
| `docs/PATCHER.md` | Development `mw4patch.exe`: verification, install, backups, uninstall |
| `docs/REGRESSION.md` | Release regression test (`tools/Test-Mw4Regression.ps1`): scenarios, output, failures |
| `manifests/` | Core and full hash manifests |
| `templates/options.ini` | Known-good configuration template |
| `src/hook/` | Native dinput proxy and window/resolution hooks |
| `src/patcher/` | Installer: GUI release build and command-line `mw4patch.exe` |
| `tools/New-Mw4Release.ps1` | Builds the GitHub installer (`dist\MW4Mercs-ModernizationPatch-Setup.exe`), its identical versioned copy and `dist\mw4patch-manifest.ini` from the packs it finds in `dist\` |
| `tools/New-Mw4MoviesPack.ps1` | Builds the movies pack (`dist\MW4Mercs-ModernizationPatch-Movies-<pack>.mw4mov`, about 266 MB) from `hd-movies\` (`mw4patch.exe moviespack`); the installer installs it from next to the Setup exe or downloads it (issue #52) |
| `tools/New-Mw4TextureFiles.ps1` | Stages the release's texture objects (one per file, named by its SHA-256: `dist\textures\<sha>` + the `dist\manifest-textures.ini` fragment; re-staging compresses only what changed) from the approved pack (`tools/hdtextures/bundle_list.py`, `mw4patch.exe texfiles`) |
| `tools/Publish-Mw4Release.ps1` | Uploads `dist\` to the Cloudflare R2 bucket that serves `dl.baakwu.com` with rclone (Setup exe, movies pack, `textures\` objects — only new or changed ones — immutable-cached, the manifest `no-store`; objects are never pruned; `-Prune` removes only flat-named files `dist\` no longer has, such as the old bundles) |
| `tools/Test-Mw4Regression.ps1` | Release regression test: fresh extraction, installer, every feature in the real game, uninstall (issue #45); installs with `--no-download` |
| `tools/Invoke-Mw4D3DCensus.ps1` | Development: DirectDraw / Direct3D 7 API census through menus, MechLab and two missions (issue #70) |
| `tools/Invoke-Mw4D3D11Compare.ps1` | Development: the same menu route on the Direct3D 7 path and the Direct3D 11 backend, raw frames compared (issue #70) |
| `tools/hdtextures/` | Upscaled texture pack: extract, upscale, pack (issue #69; README) |
| `tools/Invoke-Mw4HdTextures.ps1` | Development: MechLab and a mission with the upscaled textures, captured both ways; `-Dump` checks the lookup keys (issue #69) |
| `tools/Test-Mw4HdMechs.ps1` | Development: every 'Mech of the Instant Action list with several camouflages in the MechLab (and every camouflage on one 'Mech, and the Eaton mission), once per pilot; reports any 'Mech or camouflage the pack does not recognise (issue #84) |
| `tools/Get-Mw4InstallInfo.ps1` | Identify a build and validate options.ini |
| `tools/Test-Mw4Manifest.ps1` | Verify files against a manifest |
| `tools/Repair-Mw4Config.ps1` | Write a safe options.ini with backup |
| `tools/New-Mw4Manifest.ps1` | Generate a full manifest |
| `tools/Set-Mw4Hook.ps1` | Install/remove the development hook in a test install |
| `tools/Start-Mw4Windowed.ps1` | Launch `MW4Mercs.exe -window` |
| `tools/Set-Mw4IntroSkip.ps1` | Test-only FMV intro skip using `CEmpty.mpg` |

### Local decompilation reference

A local clone of
<https://github.com/mech4decomp/Mech4MercDecomp> (for example
`..\Mech4MercDecomp`). It is frozen; do not modify it. Use it read-only.

High-value files:

| File | Why |
|---|---|
| `docs/subsystems/config.md` | `options.ini` parsing, option registry, LOD |
| `docs/subsystems/input.md` | keyboard/mouse bitmaps, DirectInput, mouse update |
| `docs/subsystems/ui.md` | frontend/menu paths, cursor, HUD |
| `docs/subsystems/render.md` | display normalization, backbuffer, present |
| `docs/subsystems/platform.md` | window setup, DirectDraw/D3D glue, SafeDisc tail |
| `docs/editor_tools/autoconfig.md` | display-mode probing and `options.ini` keys |
| `docs/GAME_VERSIONING.md` | join handshake and hashed loader regions |
| `tools/run_debug.ps1` | confirms the game's `-window` switch |
| `src/mw4mercs/text/func_0061a160.c` | `screenwidth` -> resolution index |
| `src/mw4mercs/text/func_0061aa30.c` | resolution index -> `ScreenWidth`/`ScreenHeight` |
| `src/mw4mercs/text/func_0061a510.c` | resolution/video options loading |
| `src/mw4mercs/text/func_0070a920.c` | resolution/window sizing |
| `src/mw4mercs/text/func_0070abe0.c` | full display-mode/window setup |
| `src/mw4mercs/text/func_00708030.c` | application/window initialization |

### External references

- **REA** — <https://rea.tools/> — use for binary inspection, function tracing,
  and mapping retail behavior onto the 3.1c binary.
- **MekTek Rebirth** — <https://mektek.net/rebirth> — closed project. Do not
  depend on it. Public Phase 2 status is unverified; see `docs/REBIRTH.md`.

## 7. Engineering rules

1. **Never commit game files.** No executables, DLLs, art, audio, maps, MTX
   files, hotfixes, or extracted game data.
2. **Never modify the local `MekTek/` or `mekTekpatchPacks/` directories**
   unless the task explicitly says to test a change. Back up config files
   before writing. Prefer a disposable copy for destructive tests.
3. **Never modify the local decompilation clone.** It is a frozen oracle.
4. **Verify before and after.** Use `Test-Mw4Manifest.ps1` and record hashes.
5. **Prefer config and runtime hooks over static exe patches.** Static patches
   risk AntiHack and multiplayer integrity.
6. **Do not touch AntiHack.**
7. **Do not patch the 15 hashed loader regions** without explicit analysis and
   a multiplayer test plan.
8. **Patch data must be reversible.** Back up every changed file and write an
   install record.
9. **The release is the GUI installer** built by `tools/New-Mw4Release.ps1`.
   It must never write a file named like a game file (the game folder has its
   own `README.txt`), and the shipped `mw4hook.ini` must not enable debug or
   opt-in features (the build checks). Since 3.0.0 it must turn on Direct3D
   11 and the lighting (owner decision 2026-12-11; the build checks that
   too). A release also uploads the movies pack, the `dist\textures\`
   objects and `mw4patch-manifest.ini` to the release host
   (`tools/Publish-Mw4Release.ps1`); unchanged objects are skipped, so a
   texture revision uploads only what changed.
10. **Document every binary change** with:
    - target file name and SHA-256
    - version
    - original bytes / pattern
    - patched bytes / hook behavior
    - evidence and test result
11. **Treat `MekTek.rar` as immutable.** The only allowed operation is
    extraction to create a fresh test install. Never modify, repack, rename,
    delete, or commit it.
12. **Releases require the owner's explicit approval.** Build, install and
    test the installer, but do not create a tag, publish a GitHub release, or
    upload/replace release assets until the owner says so. Report the
    version, artifact path and test results, then wait.

## 8. Agent workflow

1. Read this file and the relevant `docs/` page.
2. Verify the current baseline with:

   ```powershell
   pwsh ./tools/Get-Mw4InstallInfo.ps1 -Install "<game dir>"
   pwsh ./tools/Test-Mw4Manifest.ps1 -Install "<game dir>" `
     -Manifest "manifests/mw4-mercs-3.1c-core.sha256"
   ```

3. For any test that may modify the install or exercise a binary patch, reset
   to a fresh extraction first:

   ```powershell
   pwsh ./tools/Reset-Mw4TestInstall.ps1 -Force
   ```

   Do not test against a hand-modified or partially patched install. The reset
   tool deletes only the extracted `MekTek/` folder, re-extracts from the
   immutable `MekTek.rar`, and verifies the core manifest; it preserves the
   pilot saves (`RESOURCE\Pilots`) across the wipe.

4. Reproduce the issue before changing anything.
5. For binary work, record the exact target hash and use REA/x64dbg.
6. Make the smallest possible change. Keep a toggle where practical.
7. Test:
   - game launches
   - first-release behavior works
   - in-game resolution menu still works
   - AntiHack still loads
   - no new crash in the menu or in a mission
8. Update docs and commit only source, docs, manifests, and small patch data.
9. Build the release installer and run the regression test on it
   (`pwsh ./tools/Test-Mw4Regression.ps1`, `docs/REGRESSION.md`); it must
   report 0 failed. Then **stop and ask the owner** before tagging or
   publishing, with the summary (`artifacts\regression\<time>\summary.md`).
   Do not create the tag or GitHub release without an explicit go-ahead (rule 12).
10. Never leave the game or a test process running.
11. Before handing off, record whether the test started from a fresh
    `MekTek.rar` extraction or from an already-patched install.

## 9. Current status and open questions

### Done

- Git repository established.
- 3.1c baseline identified and hashed.
- Core and full manifests verified.
- Pristine `MekTek.rar` test source recorded (hash and size).
- Reset helper tested against a clean extraction; 32/32 core files matched.
- Config-repair tooling written and tested.
- Hardware Error root cause identified.
- `-window` switch confirmed.
- Windowed mode tested: it ignores requested resolution and uses 800x600.
  Root cause (3.1c): the shell always calls `gos_SetScreenMode(800, 600, ...)`;
  the windowed path itself honors the requested size.
- Rebirth Phase 2 claim reviewed and marked unverified.
- Native hook implemented as a `dinput.dll` proxy. A `version.dll` proxy does
  not load in the packed 3.1c executable, and a `ddraw.dll` proxy loads too
  late to affect startup decisions. The game statically imports `dinput.dll`,
  so the local proxy is loaded before the game parses its command line.
- The patched shortcuts pass `-window`; the main window is forced to a
  1024x768 client area and centered. The monitor resolution is not changed.
- Starting the raw `MW4Mercs.exe` without `-window` relaunches it with the
  switch before the game initializes. The first process exits; the visible
  process runs windowed. This avoids the in-process forcing path that triggered
  the `GetLocationFromAddress` assert.
- Issue #1 (Windowed checkbox) implemented, see `docs/HOOK.md`:
  - Options > Video has a Windowed checkbox (same widget/bitmap/font as
    MekTek's Use Extended Visibility), added by rewriting
    `mercsshellscripts\OM_Video.script` in memory after it is decompressed
    from `RESOURCE\props.mw4`. The shell UI is gosScript source; it is not in
    `core.mw4` (an earlier note here was wrong).
  - Windowed on = framed window at the selected resolution; Windowed off =
    **borderless fullscreen** (monitor-sized borderless window, no display
    mode change). Exclusive fullscreen is never used: its 800x600/640x480
    mode switches fail on current Windows/drivers (stock game too) and
    GameOS falls back to a window. Checkbox and Alt+Enter switch instantly;
    stored as `[graphics options] windowed=` in `options.ini`. The game
    always runs on GameOS' windowed path (`-window`, one relaunch if missing).
  - Menus, MechLab and movies render at their native 800x600 and are scaled
    into the window (aspect kept); missions render at the selected resolution
    (scaled only in borderless). The cursor is mapped to the scaled picture.
  - 16-bit requests and the fullscreen 16-bit fallbacks are raised to 32-bit.
  - Verified in-process from a fresh extraction; AntiHack/multiplayer, audio
    and the 100-cycle test are still open (`docs/KNOWN-ISSUES.md`).
- Mission frame rate and garbled audio fixed (2026-11-16): a failing
  `IDirect3DDevice7::Clear` made GameOS rebuild its display setup every frame
  (stock game too); the ddraw proxy retries the Clear. 9-17 fps -> 110-150
  fps in a campaign mission. The 16-bit depth-buffer fallback is replaced by
  24-bit depth. Windows on a non-main monitor no longer freeze.
- See-through terrain / grey sheets fixed (2026-11-16): the Direct3D device
  rendered without a depth buffer because GameOS attaches it after creating
  the device; the ddraw proxy re-binds it (`docs/HOOK.md`, Direct3D).
- `MW4Mercs.exe` is unchanged on disk; all code changes are in memory and
  located by unique byte patterns (the old fixed 800x600 immediate patches
  were removed; one of them also turned the 800x600 menu entry into 1024x768).
- The process opts out of DPI virtualization before creating its window. At
  125% display scaling the client is a true 1024x768 physical area; the extra
  scaled band is gone. This also removes the virtualized cursor mismatch that
  contributed to the Windows-scaling torso drift.
- The 2002 frontend shell renders 800x600; the `ddraw.dll` proxy scales the
  windowed present into the window (GDI for menus, DirectDraw for missions).
  The shell hit-tests in render pixels, so the cursor is mapped into the
  800x600 shell space (`src/hook/cursor.cpp`); before that mapping the scaled
  menus were not actually aligned with the cursor.
- In-mission rendering at 1024x768 is verified to fill the window.
- The in-game Options > Video tab is verified to show the Screen Resolution
  control at 1024x768.
- The hook reaches the main menu and remains responsive. Test-only intro-skip
  and window-inspection helpers were added.
- Test automation runs inside the game process (`[debug] automation=1`,
  `tools/Send-Mw4Automation.ps1`): virtual cursor, posted clicks/keys, frame
  capture from the ddraw proxy. It never touches the real cursor, focus or
  desktop. AntiHack denies external memory reads, so `[debug] dump_image=1`
  writes the unpacked image for static analysis.
- Joystick option no longer greyed out by an unrelated HID device (issue
  #40): the game lists the keyboard, mouse and controllers one type at a
  time instead of walking every HID device, and the startup probe does the
  same (falling back to per-type listings with `[input] other_devices=1`).
  Verified with a Logitech Extreme 3D: the probe opens it, the game offers
  it, and Options > Controls shows it with the joystick column enabled.
  docs/HOOK.md ("Input devices at startup", issues #34/#40).
- The process window/display path is documented in `docs/HOOK.md`.
- A single-executable development patcher (`mw4patch.exe`) now:
  - verifies `MW4Mercs.exe` and the 32-file core manifest,
  - backs up `options.ini`, conflicting hook files, and the existing shortcut,
  - patches the display keys to 1024x768/32-bit and `windowed=true`,
  - embeds an `asInvoker` manifest (no installer-detection UAC prompt),
  - installs the embedded `dinput.dll`, `ddraw.dll`, and `mw4hook.ini`,
  - installs and backs up `ddraw.dll` as part of the same rollback record,
  - creates a windowed shortcut and updates the existing game shortcut,
  - writes `mw4patch-install.ini` with installed hashes and backup names,
  - supports `uninstall`/rollback and `verify`/`info` commands.
  See `docs/PATCHER.md`.
- Issue #38 (2026-11-21): the resolution list goes up to 4K. The ddraw proxy
  removes both `d3dim700.dll` 2048 px checks in memory
  (`Mw4D3DLimitRemoved`), the display hook maps the unsupported 1440/2160 HUD
  heights to the 1600/2400 text sets, and the HUD atlas sharpener uses
  power-of-two copies. 2560x1440, 2560x1600, 3440x1440 and 3840x2160 missions
  load and render on the 2560x1440 test monitor (4K is scaled by the
  borderless window). `docs/HOOK.md`.
- Every 'Mech at the approved HD level (2026-12-04, issue #84): all 128
  bases, all 58 camouflages and all 441 ready-made skins upscaled with the
  approved Mad Cat recipe (PBRify V4, fine-detail boost 1.2 at radius 2,
  UltraSharp alpha, shrink-back checked; the Mad Cat base reproduces pack C
  byte-for-byte). The game paints a 'Mech's skin at every level from that
  level's files, so `camo.txt` carries every level 0..5 (512..16 px) and the
  hook recognises painted skins from 512 down to 16 px (`hdtex_pack.cpp`,
  `tools/hdtextures/`). Verified in Eaton - Merc Alley: painted skins
  recognised at 512/256/128/32/16 px, errors 1.6-6.4, both pilot tones
  (exact keys and the darker offset fit). The owner played it manually
  (pack `hd-textures-play6`) and approved the look; four bases whose boost
  failed the shrink-back check (Canis, Crab, Grizzly, Behemoth II) carry
  the unboosted PBRify picture, which the owner also approved
  (`artifacts\hdmechs\fallback-bases.png`). The per-'Mech automated check
  `tools/Test-Mw4HdMechs.ps1` (one pilot per run, a report of anything not
  recognised) is committed but its 'Mech-list walk is off by one and the
  MechLab close is flaky; the manual test covered the check.
- Small downloads, content-versioned packs (2026-12-11, owner decision): the
  Setup exe no longer embeds the movies (280 MB -> 1.26 MB); the movies ship
  as `MW4Mercs-ModernizationPatch-Movies-2026.12.mw4mov` (MW4MOV01 format,
  built by `tools/New-Mw4MoviesPack.ps1`), the textures as the
  content-versioned `.mw4tex` bundles. The installer takes a pack from next
  to the exe or downloads it from `dl.baakwu.com` guided by
  `mw4patch-manifest.ini` (WinHTTP: SHA-256/size checked, Range-resumable,
  `.mw4patch-part`); the pack id in the install record stops any re-download
  of unchanged content. Tested from a fresh extraction: pack-based movie
  install (21/21 hash-verified), update no-op, uninstall 1716/1716, and the
  download path end to end against a local HTTP server (found and fixed an
  unconditional `WINHTTP_FLAG_SECURE` and the WinHTTP proxy-mode fallback).
  `tools/New-Mw4FullZip.ps1` deleted; `tools/Publish-Mw4Release.ps1`
  uploads to R2 (packs immutable, manifest no-store). The `2026.12` texture
  bundles were built 2026-12-11 from `hd-textures-doneg01c` plus
  `hd-normals` (owner decision: that pack is the approved content;
  12,290 files, 10,833 MB installed, 8.1 GB in 5 parts, bundle id
  `434ebb13895f2bbc7a753c1f7a51deac`), and `dist\mw4patch-manifest.ini`
  lists both packs. Remaining: the owner's manual test of the new Setup exe
  (they chose to test it themselves instead of the automated regression),
  then their explicit go-ahead before `Publish-Mw4Release.ps1`, the tag or
  the GitHub release (rule 12).
- Pilot-save protection in the reset tool (2026-12-11): the owner found two
  pilot profiles (`Bubblewhip`, `cvb`) gone from the roster; they were lost
  before that day's install test, by resets run before this fix (the reset
  tool wiped `MekTek\` without preserving pilots; only the regression script
  backed them up). Both still survive in the HD-test tooling's `Pilots.orig`
  backups (`artifacts\hdtextures\20261209-102830` is the newest);
  `Bubblewhip` (55 files, the campaign through Tharkad) was restored from
  it. `Reset-Mw4TestInstall.ps1` now backs up `RESOURCE\Pilots` before the
  wipe and restores it afterwards (`artifacts\reset-pilots-<time>`, newest
  three kept, never pruned by a run that failed before restoring), and a
  reset that finds an empty roster pulls the newest surviving backup back.
  Tested end to end against a throwaway destination: a profile survived a
  reset, and an emptied roster was resurrected from the surviving backup;
  the owner's real roster (`Bubblewhip`, `Fooby`) untouched.
- Per-file textures (2026-12-12, 3.0.3, owner decision, the fifth above):
  the `.mw4tex` bundles are replaced by one object per file named by its
  SHA-256 (MW4FIL01, per-file LZMS; 12,290 files -> 11,957 objects, 8.1
  GB, digest `0185e558...` from the approved `hd-textures-doneg01c` +
  `hd-normals`), the manifest is schema=2 with one `tex.N=path|size|sha`
  row per file, and the installer takes only what is missing or changed
  (mirror next to the exe, unfinished-run cache, or the host; every file
  hash-checked; a count-and-bytes check keeps the digest fast path honest;
  shared objects are claimed, not raced). `mw4patch.exe texfiles` +
  `tools/New-Mw4TextureFiles.ps1` stage them; `tools/New-Mw4Release.ps1`
  merges the fragment; `tools/Publish-Mw4Release.ps1` rclone-copies only
  new objects. `tools/New-Mw4TextureBundles.ps1` deleted; the `bundle`
  command is deprecated. Tested against disposable copies: fresh install
  12,290/12,290 (10/10 spot-hash), update over a bundle-era install with
  zero downloads, fast no-op, delta repair of 4 damaged files, uninstall
  1716/1716. The per-object HTTP fetch is the owner's live test (not
  covered by an automated local run).

### Open

- Test AntiHack and multiplayer integrity with the `dinput.dll` and `ddraw.dll`
  proxies present.
- Map the remaining retail oracle functions to the 3.1c binary with pattern
  scanning (display, script and archive paths are mapped in `docs/HOOK.md`).
- Run the issue #1 acceptance items still open: 100 toggle/mode cycles, rapid
  toggles, AntiHack and multiplayer join with the detours present.
- Mouse aim/dead-zone code found (2026-11-16): the mouse step `0x0054EDA0`
  drains its accumulator by at least `[mouse] minchange` per frame (#3). The
  opt-in aim point (#15, `[aim] track_pointer`, `docs/HOOK.md`) replaces that
  path. Still open: a fix for the stock path itself (#3) and the leg-turn
  mouse lock (#4).
- Verify the Windows-scaling torso drift fix with real mouse aim.
- Identify the menu first-click delay and second-click loss.
- Identify the main-monitor/black-screen behavior.
- Identify the second-video-card mipmap bug.
- `imagehlp.dll`: the game's own `Assets\Binaries\imagehlp.dll` stops NVIDIA's
  DirectDraw hardware path ("Hardware Error" on RTX 3090/5080, #35). Fixed in
  1.7.6, confirmed by an NVIDIA player: the installer sets the file aside
  (uninstall restores it) and the hook refuses GameOS' full-path load
  (`docs/HOOK.md`, `docs/PATCHER.md`). Whether it is also behind the crashes
  in item 9 is still open.
- Identify the menu message-dispatch crash.
- Test the software renderer (renderer 3) now that its 16-bit fallback is
  raised to 32-bit.
- Investigate the Resolution dropdown selecting index 0 after scrolling (it
  reproduces with the display hooks disabled).
- Find why a 2048x1536 mission stops on its loading screen (Direct3D accepts
  that size; it is off the list since issue #38).

## 10. Definition of done for the first release

- A user with a 3.1c install runs one installer (MW5 controls optional).
- The game launches windowed; Options > Video has the Windowed checkbox.
- The in-game options menu can change resolution.
- The listed first-release fixes are present or explicitly scoped out.
- AntiHack remains active.
- Uninstall (from the installer) leaves a folder that matches the full
  manifest again.
- No game files are redistributed.
