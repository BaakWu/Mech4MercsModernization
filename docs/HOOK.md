# Runtime hook: windowed mode, borderless fullscreen, Windowed checkbox

Status: **development**. Tracks GitHub issue #1 (Windowed checkbox in the
Video Options menu). Open problems: `docs/KNOWN-ISSUES.md`.

Target: `MW4Mercs.exe` 3.1c, `51.03.01.0030`, SHA-256
`72bbb1ba3e5e5e7dc7607ca403f3d9aca301d0b16814a6b577bda7ec5c922b41`.
The executable on disk is never modified; every change below is made in
memory after the PECompact stub has unpacked the image.

## What works

- **Options > Video > Windowed** checkbox, next to Screen Resolution, using
  the same widget, bitmap (`checkbox_15x15_4state.tga`) and label font as
  MekTek's existing "Use Extended Visibility" checkbox. Nothing else on the
  screen moves or is restyled.
- **Windowed on:** a framed window whose client area is the selected
  resolution, centered on the primary monitor (a window the player moved
  stays put until its size changes).
- **Windowed off: borderless fullscreen.** A borderless window covering the
  whole primary monitor at its native resolution. The display mode is never
  changed. (Exclusive fullscreen is not used: on current Windows/drivers its
  800x600/640x480 mode switches fail and GameOS falls back to a window, which
  is what made "fullscreen" revert to windowed.)
- Switching takes effect immediately, from the checkbox or **Alt+Enter**
  (GameOS' own Alt+Enter toggle is replaced). Only the player changes the
  setting.
- The setting is stored as `windowed=true|false` under `[graphics options]`
  in `options.ini` (missing means `true`) and applied at the next launch.
- **Menus, MechLab and movies keep their 800x600 layout** and scale into the
  window with black bars outside the 4:3 picture. New installs render
  menus and the MechLab at up to 2400x1800 to fit the window. Set
  `[frontend] native_res=0` before launch to render at 800x600.
  See [the native-resolution shell](D3D11.md#native-resolution-shell-frontend-native_res1-issue-172).
- **Missions render at the selected resolution.** In a framed window they fill
  the client 1:1; in borderless fullscreen DirectDraw scales them to the
  monitor (aspect kept).
- The cursor and hit areas match the scaled picture in menus and in scaled
  missions.
- Choosing a **Resolution** resizes the window immediately; the mission uses it
  from the next mission start. It is saved on **OK**, like every other option.
  The options screen has no Cancel (OK always saves); the Video tab's
  **Reset** button restores the resolution *and* the Windowed setting to their
  values from when the tab was opened.
- Sizes larger than the monitor: the list is the same on every machine;
  rows that fit the primary monitor are white and larger ones red. In a
  framed window the window is shrunk to fit the work area with the aspect
  kept; the game still renders at the chosen size and the picture is
  scaled.
- **The list goes up to 4K** (issue #38): 29 sizes, from 640x480 to
  3840x2160, including 2560x1080 (added 2026-11-25 for the 21:9 monitors
  and the regression test, issue #45), 2560x1200, 2560x1440, 2560x1600 and
  3440x1440. 29 is also the number of rows the game's own list holds.
  2048x1536 remains out (it still stops on the loading screen; cause not
  found). Two runtime fixes make the larger sizes playable:
  - **Direct3D 7's artificial 2048 px limit.** `IDirect3D7::CreateDevice` in
    Windows' own `d3dim700.dll` (10.0.26100.5074) compares the render
    target's width and height with `0x800` and returns
    `DDERR_INVALIDOBJECT` (`0x88760082`) above it, whatever the card
    reports (16384x16384 on the test Radeon). This build has two copies of
    the check (`B8 00 08 00 00 39`). The `ddraw.dll` proxy changes both
    immediates to `-1` in memory, before GameOS creates a device; no
    system file is touched. `Mw4D3DLimitRemoved` reports whether it
    worked, and the list omits sizes above 2048 if it did not.
  - **The HUD only knows certain screen heights.**
    `HUDNumberText::GetIndex` (`0x00563A70`) picks the HUD's number font by
    screen height. It knows 480, 600, 720, 768, 800, 854, 864, 900, 960,
    1024, 1050, 1080, 1200, 1536, 1600 and 2400. 1440 and 2160 take its
    error path (0x563D01), whose dialog never shows, so the mission load
    waits forever. The display hook maps 1440 to the 1600 text set and 2160
    to the 2400 set for the duration of the call, then restores the real
    height. The list omits 1440/2160 if that hook could not be installed.
  - The HUD atlas sharpener (`[hud] sharp`) copies the 256x256 atlases by a
    power-of-two factor, 2x below 960 px tall and 4x from there (issue #43;
    4x only above 1200 before), so the atlases stay power-of-two textures
    at 1440p/4K.

  After the game fills the list (ShellGetSupportedResolutions, shell
  callback 124, `0x0051CD50`), the hook rewrites it in place with its 28
  sizes and maps the rows to them. A saved size that cannot be played (an
  older `options.ini`, or a size whose fix failed) is replaced at startup
  by the listed size of the closest shape that fits inside it
  (2048x1536 → 1600x1200), and saved on the next OK. **On a larger
  monitor, Windowed off (borderless) scales the mission to fill the
  screen.**
- Verified (2026-11-21, 2560x1440 monitor): missions load and render at
  2560x1440 (~150-160 fps), 2560x1600, 3440x1440 (~135 fps) and 3840x2160
  (~130 fps; the borderless window is clamped to the 2560x1440 monitor and
  the picture is scaled). The Video tab shows the selected size (including
  3840 x 2160) and the list log reported 28 of 28 sizes (29 since 2560x1080). A 4K mission renders
  the HUD at the 2400 text set with 1024x1024 sharpened atlases.
- **Never 16-bit:** 16-bit requests are raised to 32-bit, and the 16-bit
  fallbacks in GameOS' (now unused) fullscreen setup are raised to 32-bit.
- DPI: the process opts out of DPI virtualization, so one game pixel is one
  physical pixel at 125%/150% display scaling.

## Launch

`dinput.dll` is imported statically by the PECompact-packed executable, so the
proxy loads before the game parses its command line. A local `version.dll` is
not loaded, and a local `ddraw.dll` loads too late for startup decisions.

The game always runs on GameOS' windowed path. If `-window` is missing, the
proxy relaunches the game once with it (an environment guard prevents loops);
the first process exits before the game initializes. The patched shortcuts
pass `-window` directly. (The relaunch stays in `DllMain` because `dinput.dll`
is loaded after the game/CRT reads its command line; the rest of the startup
work runs on the worker thread or lazily; issue #204.)

## How it works

### Runtime code writes

Both proxies use `code_write.h` for inline edits. The hook worker, HUD
worker and renderer share a mutex named for this process. Only its owner
can suspend other threads. If the thread check fails or an instruction
pointer stays in the edit range, the writer gives up after bounded retries
and leaves the site unchanged.

### GameOS display entry point

Every display change in GameOS goes through `gos_SetScreenMode` (12 stdcall
arguments; retail `FUN_00709F20`, 3.1c `0x0070F8B0`). It only records the
request and sets a pending flag; the main loop applies it next frame through
the windowed setup (`0x0070FB90`) or the fullscreen setup (`0x0070FD90`).
Argument 8 requests fullscreen and argument 10 requests windowed. A request
identical to the current mode is ignored.

The shell always requests 800x600 (state 0xE, also used for the in-mission
options overlay); a mission requests the configured size (state 0xF).

`display.cpp` detours `gos_SetScreenMode` and:

- leaves the shell's 800x600 requests alone,
- replaces mission requests with the selected resolution,
- raises 16-bit to 32-bit,
- never requests exclusive fullscreen (and returns from it if GameOS is ever
  in it).

### Window

`window.cpp` owns the main window's style and placement. GameOS' windowed
setup asks `SetWindowPos` for a client of its render size; the hook replaces
that with the layout for the setting (framed + selected size, or borderless +
monitor rectangle). The checkbox, Alt+Enter and Resolution changes apply the
same layout directly, because a same-size `gos_SetScreenMode` request would be
ignored by GameOS. The window procedure catches Alt+Enter and Maximize.
Maximize turns Windowed off and saves the choice. This keeps GameOS out of
exclusive fullscreen, where GetAttachedSurface could fail with DDERR_NOTFOUND
on the roster screen. Press Alt+Enter to restore the framed window.

### Present scaling and cursor

`ddraw.dll` proxy (`ddraw_proxy.cpp`): GameOS presents in windowed mode with a
`Blt` onto the primary surface at the client origin, sized to its render size.
When that does not match the client area:

- menus/MechLab/movies (shell mode): a separable **Lanczos-3** upscale
  (`menu_scaler.cpp`, issue #20).
  - **How:** the 800x600 frame is copied out of the render surface (one
    `Lock`), scaled with SSE float arithmetic into a DIB of the viewport size,
    and drawn 1:1; black bars are filled. Weight tables are rebuilt only when
    a size changes.
  - **Result:** text and edges come out noticeably crisper than with GDI's
    HALFTONE stretch, with no visible ringing on the menu art. The picture
    itself is unchanged; no detail is added.
  - **Cost** at 1920x1080 (800x600 → 1440x1080): about 8.5 ms per frame,
    82–93 fps in the menus, versus 8–13 ms and 62–94 fps for HALFTONE.
  - **Fallback:** `[frontend] filter=halftone` brings back GDI `StretchBlt`
    with HALFTONE, which is also used if the frame cannot be read or is not
    32-bit.
- missions (full frame rate): DirectDraw's own stretch `Blt` into the viewport
  and color-fill blits for the bars.

The viewport and the picture size are exported (`Mw4FrontendViewport`).
GameOS reads the cursor with `GetCursorPos`, normalizes it by the render size,
and hit-tests in render pixels, so `cursor.cpp` maps the visible position from
the viewport into the picture's pixels (`SetCursorPos` gets the inverse).
Unscaled frames leave the cursor untouched.

A window that is not entirely on the main monitor is presented through the
window's own DC instead of the primary surface: the DirectDraw primary
surface only covers the main monitor, so a window dragged to another monitor
used to freeze (the game kept running behind a stale picture).

### Sharper HUD text (`[hud] sharp=1`, `[hud] names=1`; issue #27)

The mission HUD's small texts are not drawn with a font. The 'Mech names in
the lance roster (and the other white HUD labels and digits) are pre-drawn
images in 256x256 texture atlases, `textures\hud\*.tga` (`hud5`, `hud5m`,
`hud5v`, `hud6`, `hud6a`, `num`, ...). A name is 6 texels tall; at 1080p the
HUD draws it about 1.8 times larger with point sampling, so it looked blocky
next to the pilot names, which are TrueType text (Arial Rounded MT Bold)
drawn at the screen resolution.

When the game fetches one of those images from its archive, the member fetch
hook (`0x00419150`) replaces it with a larger copy: 4x from 960 px tall,
2x below (issue #43), so the game filters the atlas down to the screen.

- **'Mech names in the roster are redrawn from the game's font.** HUDComm
  (the lance roster) registers one name image per chassis index *c*
  (0..127), 7 texels tall, in `hud5m` (c 0..43) or `hud6a` (c 44..127)
  (3.1c `0x006A5801`; the right edges are a float table whose address is
  read from that code, the column starts are checked against its pushed
  constants). In the upscaled atlas each of these rectangles is cleared and
  the chassis's name - string 4500 + *c* of `ScriptStrings_MERCS.dll`, in
  capitals ("Behemoth_II" -> "BEHEMOTH II") - is drawn from MicroStyle Bold
  Extended, the typeface of the original images. The game ships it as GameOS
  `.d3f` bitmap fonts for the menus (`microstyle8/10/12/14boldext.d3f`); the
  hook keeps a copy of each as the shell loads it and picks the size whose
  capitals match the target height (6 texels x factor; the 14 px font, 11 px
  capitals, at 1080p). The `.d3f` format: `D3F4`, face name, cell height at
  `0x50` (x256), then 256-entry byte tables at `0x155` (x, y, width, before,
  after) and a 256x256 8-bit glyph sheet at 1625. Glyphs are resampled with
  4x4 supersampling; the name fills the original's span (letter spacing
  spread, or squeezed when longer). The roster names are now as sharp as the
  pilot names, in the same face and place.
- **Other text** is a white mask (pure white texels with an anti-aliased
  alpha on a transparent background; the game tints it at draw time). Where
  a texel's whole 7x7 neighbourhood is white or fully transparent, the alpha
  is upscaled with Lanczos-3 and its edges are firmed (contrast 3 around 35%
  coverage, so thin diagonals keep their weight).
- **Everything else** (the radar's rings, rim and scale numbers, the
  damage labels, the paper doll, the weapon-group digits) is doubled with a
  pixel-art upscaler (2xBR without blending, once per doubling; issue #43):
  a corner of each new 2x2 block takes a neighbour's colour where an edge
  runs diagonally past it, so the radar's rings and rim come out round
  instead of stair-stepped. Only the original texels' colours are used, so
  nothing blurs or bleeds between tightly packed drawings. Two rules keep
  small features: the inside corner of a 1-texel stroke is not rounded (the
  HD/LT/CT labels keep their letters), and a step is only smoothed where the
  stroke continues past it (a tick mark's 1-texel arm is left alone). An
  earlier version that filtered every texel doubled the radar rings and
  pulled the white dividers into the label boxes. About 47 ms per atlas at
  mission load (0.8 s in all).

Direct3D texture coordinates are 0..1, so the larger atlas draws in the same
places. The new image is allocated with the game's own allocator (the call
at member fetch `+0x2C`, with the archive's heap) and the decompressed
original freed with its free (`+0x8D`), so the game releases it as usual.
Only compressed members (which own their buffer) are replaced; only
uncompressed 32-bit TGAs up to 512x512.

Verified (2026-11-17) at 1920x1080 in Eaton - Merc Alley and Tharkad -
Checkmate (seven lancemates): 128 names loaded, 44 redrawn in `hud5m` and 84
in `hud6a`; the roster's 'Mech names (BEHEMOTH II, BLACK HAWK, BLOOD ASP, ...)
are crisp, right-aligned in their places; radar, damage labels, weapon groups
and the rest of the HUD are unchanged. `[hud] names=0` keeps the upscaled
original name images; `[hud] sharp=0` restores the stock images.

### HUD panels keep their 4:3 shape (`[hud] aspect=1`, `[hud] smooth=1`; issue #43)

The mission HUD is laid out in an 800x600 space. Its helpers turn that into
pixels with two factors the HUD sets each frame (`0x00561CCB`, globals read
from the pattern): width / 800 and height / 600. On a wider screen the
panels were pulled sideways: 1.2x at 1920x1200, 1.78x at 2560x1080.

- **Which panels.** Every HUD component draws through vtable slot 0 (the
  HUD loop at `0x00636C63`). The hook finds the components' vtables through
  the game's RTTI (`.?AVHUDDamage@MechWarrior4@@` -> complete object locator
  -> the one vtable that points to it; 25 classes, about 50 ms) and wraps
  slot 0. Anchors: left = target panel (HUDTargetDamage) and its target
  camera; right = weapons (HUDWeapon) and damage (HUDDamage); centre =
  compass (HUDNav), torso bar, heat, coolant, jump, speed. Left alone:
  reticle, target arrows, chat, objectives, score, and the radar
  (`GUIRadarManager`), which already sizes itself for the screen shape.
- **How.** While a panel draws, the width factor is set to the height
  factor, so everything the game computes for it (positions, sizes, its
  font scale) comes out in 4:3 proportions as if the screen were 800 * sy
  wide. Its vertices are then moved sideways by a whole number of pixels,
  `a * (W - 800 * sy)` with a = 0 / 1/2 / 1, so it stays against its side.
  A pure translation keeps text and images pixel for pixel. The vertices are
  caught in GameOS' draw functions (lines `0x00713E50`, triangles
  `0x00713E80`, quads `0x00713EC0`, fans `0x00713F70`, text glyph quad
  `0x00744500`; 5- or 6-byte detours).
- **Queued images.** The HUD's textured images are not drawn by the
  components: they queue them (`0x00562260`, 7-byte detour) into a vector
  that is sorted and drawn after the loop (`0x00561E00`). The queue hook
  records which panel queued each item; the flush loop's call of the
  per-item draw (`0x00561F53`, call target replaced) draws it with that
  panel's settings.
- **Target camera.** Every 3D camera sets its viewport as fractions of the
  screen (`0x00488DA0`, 6-byte detour). A viewport that does not span the
  screen (the target camera in the target panel, the zoom window) keeps its
  4:3 width against its side, decided by where it sits, rounded to pixels.
- **Smooth lines** (`[hud] smooth`). Direct3D 7 draws a line as a hard
  1-pixel staircase. In the HUD, a slanted line is drawn instead as a thin
  quad with a solid core (0.1 px half-width) and soft edges falling to alpha
  0 at 0.9 px, with GameOS' alpha blending on for the draw
  (gos_SetRenderState `0x00714070`, state 0xD = 3; the previous value is read
  from GameOS' state array and restored). Horizontal and vertical lines are
  drawn as before.
- 4:3 and narrower screens are unchanged (the factors are equal).
  `[hud] aspect=0` restores the stretched layout; `[hud] smooth=0` the
  stock lines.
- Test aids: `[debug] hud_trace=1` logs one frame's HUD draws (bounding box
  per component, and per call chain outside them) for each
  `mw4hook-hudtrace.req` file; `[debug] hud_anchor_<Class>=left|center|
  right|none` overrides an anchor; `[debug] hud_dump=1` writes the original
  HUD images to `mw4hook-hud\`; `[debug] hud_factor=2|4` forces the image
  factor.

- **Radar rings** (part of `[hud] sharp`). The radar picture in `hud4.tga`
  (texels 104..235 x 128..255) has two 1-texel range rings and a rim (a
  dark brown ring with a grey outline). Magnified, they are staircases that
  the pixel-art upscaler can only round off near 45 degrees, so in the
  upscaled atlas they are drawn again as anti-aliased circles of the same
  colour, width, centre and radius (fitted to the texture: centre 168.0,
  191.5 texels; radii 26.13, 42.37; rim 55.13, outline 56.13). Only output
  pixels whose source texel is a ring, disk or panel colour are touched, so
  the scale numbers, ticks and markers stay as they are. The texture is
  checked first (97% of its ring and rim texels must lie on those circles),
  otherwise nothing changes.
- **Small white texts** (group digits, labels) are filtered at the factor
  they had before (2x up to 1200 px tall, 4x above) and copied texel for
  texel into the 4x atlas: filtered at 4x and shrunk by the game they came
  out blobby.
- **Target panel weapon names** (part of `[hud] names`). With the reticle on
  a 'Mech, the target panel lists its weapons as 28 x 4-texel images in a
  3 x 4 pixel font (HUDTargetDamage registers them in two loops: 3.1c
  `0x0065205D`, `hud4`, ids 100..157, x 60..88, y 24 + 4i; `0x006520B7`,
  `hud4x`, 9 rows). The game has no text for them, so each row is decoded
  from its pixels (a table of the font's 27 glyphs; the one shape the font
  uses for both M and N is read as N in NARC and LNG TOM) and drawn again
  in MicroStyle Bold Extended at the same height and place, left-aligned.
  All 67 decode (AC10 ... C ULTR4, LG X PLS ... CLUSTER; the list is in the
  log); a row with an unknown glyph would be left as it is.

Verified (2026-11-27) in Eaton - Merc Alley (Atlas) at 1920x1200 windowed,
2560x1080 borderless and 1600x1200 (4:3 reference): weapons, damage
(bars and paper doll), target panel with its 3D target view, compass and
heat/speed keep their 4:3 shape against their edges; the radar is
unchanged in shape; text stays at its native size. In Coliseum (owner
holding the reticle on a Raven): the opponent's paper doll keeps its shape
and its weapon names (NARC, SM PLS, SM LAS, LRM15) read in the HUD font.

### Upscaled movies (`mw4patch-hd\`; issue #52)

The game's 21 movies (`Content\Movies`) are small: 480x360 and 640x480
MPEG-1 for the intros and campaign movies, 160x213 to 320x496 MPEG-1/AVI
for the menus' loops, flags and static. When the game folder has an
upscaled copy, `mw4patch-hd\<name>.mp4` (H.264, any size, same frame count
and rate as the original), the menu present shows that copy instead, in the
movie's place. The release installer ships the 21 copies as the optional
*Upscaled movies* component, ticked by default (owner decision
2026-11-28; about 270 MB, made with `tools/hdmovies/`): since 2026-12-11
they are not embedded in the Setup exe but installed from the movies pack
next to it or downloaded from the release host (`docs/PATCHER.md`,
"HD packs"); without the folder nothing changes, so there is no ini
setting.

The game still plays the original: sound, timing, looping and click-to-skip
are unchanged; only the picture comes from the HD file. How:

- **Events** (dinput proxy, `movies.cpp`). GameOS' DirectShow wrappers are
  detoured: `OpenFile` (`0x007508B0`, the file name), `SetState`
  (`0x00750700`, run/stop) and `GetSampleTimes` (`0x00750B40`, the movie
  clock of each stream, found through the sample's media stream). The movie
  object's constructor (`0x00731FC0`, thiscall `(name, mode)`) and destructor
  (`0x007324B0`) give each stream its object: mode 0 is a movie GameOS draws
  itself, mode 1 one the shell draws as a texture (handle at `+0xE8`); the
  movie size is at `+0xB8`/`+0xBC`.
- **Where each movie is drawn.** Mode 0 (the intros, the campaign movies and
  the main menu's three loops) is drawn by one call, `Blt(back buffer, dest
  rect, movie surface (+0x28), source rect, DDBLT_WAIT)` at `0x00731DFB`;
  that call is redirected. Mode 1 (the four sponsor flags on Roster > New)
  is drawn by the shell through the text glyph quad (`0x00744500`) with the
  movie's texture in render state 1; the GameOS draw detours of #43 report
  it, and its texture coordinates are turned into fractions of the movie (it
  sits in the top left of a power-of-two texture, 268x176 in 512x256). Each
  draw is sent to the ddraw proxy (`Mw4MovieRect`) with the back buffer.
- **Decode** (ddraw proxy, `hdmovie.cpp`). One Media Foundation source reader
  per open movie (up to 8) on its own thread, RGB32 at the size the movie
  is drawn in the view (Media Foundation's video processor resizes), four
  frames ahead, kept on the game's clock for that stream; a clock that jumps
  back (a loop) seeks the HD file. Media Foundation is delay-loaded, so a
  Windows N edition without it just keeps the original movies. Decode
  buffers are bounded (one frame at most 64 MB, all players 320 MB total),
  allocated outside `g_lock`, reused without zero-filling, and swapped in
  under the lock so a whole-frame copy never blocks the render thread;
  allocation failures keep the original movie. Closed players release their
  GPU layer textures on the render thread.
- **Wine and Proton (3.4.1-beta.2 candidate).** The beta 1 Wine report
  showed a write fault in MSVPROC at +0x96C64 while opening the three
  main-menu movie loops. On Wine the reader requests NV12 at the encoded
  size without enabling advanced video processing. The worker converts
  the frame to BGRX at the displayed size, validating plane lengths and
  supporting packed and padded rows. If the reader refuses NV12 or a frame
  is invalid the original movie stays visible. The log entry
  `hd movie: native NV12` identifies this path. Windows continues to
  request scaled RGB32. No new game patch sites were added. The separate
  read fault at 0x3C in two other runs remains unexplained.
- **Present.** A movie is shown only in the frames GameOS drew it. One drawn
  over the whole picture (intros, campaign) replaces the scale; with
  Direct3D 11 it is drawn as a direct GPU overlay (no render-target readback
  or CPU snapshot). In a box, the
  menu usually draws over the movie (buttons, frames, the dark glass over the
  main menu's centre loop, the sponsor pictures over the static), so right
  after GameOS' draw the proxy snapshots the movie's rectangle of the back
  buffer, and the HD frame replaces only the pixels where the finished frame
  still shows exactly that snapshot. Whatever was drawn over the movie stays.
  A movie under a see-through layer (the main menu's centre loop) therefore
  keeps the original picture.

The copies in `#52` were made with Real-ESRGAN (`realesrgan-x4plus`, then
Lanczos to 2880x2160 for the 4:3 full-screen movies, 4x for the others;
plain 4x pixel copies for the TV-static clips, which the AI smears), with
`Gameopen`'s news-broadcast segment (frames 433-713: static, scanlines and
the ComStar graphic) taken from the original, enlarged, because the AI
ruins it.

Verified (2026-11-28) at 1920x1200 windowed: the six intros and `Gameopen`
(full view, 1.9-2.1 ms per decoded frame), the main menu's loops with the
menu on top, and the Kell Hounds flag (536x352) on Roster > New. Not yet
seen in the game: `Davion`/`Rogue`/`Steiner`, `DropShip`, `MMLoop`,
`no_reinforcements`, `mektek` (they use the same two draw paths).

### Audio while the window is in the background (`[sound] background=1`; issue #26)

DirectSound mutes every secondary buffer created without
`DSBCAPS_GLOBALFOCUS` while the window that set its cooperative level is not
in the foreground. In windowed or borderless play the game went silent as
soon as another window was clicked.

GameOS loads `dsound.dll` itself (`LoadLibrary` + `GetProcAddress
"DirectSoundCreate"`, 3.1c `0x0073638B`). So the hook:

1. loads the system `dsound.dll` first;
2. detours its `DirectSoundCreate` export (5 bytes; the hot-patch prologue
   `mov edi,edi; push ebp; mov ebp,esp` is checked before patching);
3. on the returned `IDirectSound`, patches `CreateSoundBuffer` (vtable slot
   3) to add `DSBCAPS_GLOBALFOCUS` to every secondary buffer. Duplicated
   buffers inherit it.

Input still pauses while the window is inactive (GameOS skips its input
update then). `[sound] background=0` restores the stock behaviour.

### Lost DirectSound device at startup (`[sound] recover=1`; issue #46)

On some launches (4 of about 25 on the owner's machine, USB headset chat
endpoint as the default device) every `CreateSoundBuffer` on GameOS'
`IDirectSound` returns `DSERR_BUFFERLOST` (`0x88780096`) from a point early
in startup on, right after `gos_SetScreenMode 800x600`, whatever the sound
(16-bit stereo `CTRLVOLUME | LOCSOFTWARE`, or mono `CTRLFREQUENCY | CTRLPAN |
CTRLVOLUME | LOCSOFTWARE`). The 1.9.1 retry (25 tries 10 ms apart, with and
without `GLOBALFOCUS`) never helped: the object itself stays broken. GameOS
treats any failed DirectX call as fatal and shows its STOP dialog (or, on
the mono-buffer path, the "Nested exception" box of issue #47).

What the hook does now, on the same `dsound.dll` detour (installed when
`[sound] background` or `[sound] recover` is on):

1. It keeps a table of every `IDirectSound` the game makes, with its device
   GUID, window and cooperative level (`DirectSoundCreate`, vtable slots 2
   `Release` and 6 `SetCooperativeLevel`). GameOS makes one per device while
   it enumerates them, then keeps one on the chosen device's GUID and calls
   `SetCooperativeLevel(main window, PRIORITY)`. The intro movies' DirectShow
   renderer makes its own on the default device. All are logged
   (`sound: DirectSoundCreate(<guid>) -> <hr> <object>`).
2. A `DSERR_BUFFERLOST` from `CreateSoundBuffer` (slot 3) is still retried
   for 250 ms. If it is still lost, the hook creates **a new `IDirectSound`
   on the same device** (same GUID, same window and level) and creates the
   buffer there. From then on that object's `CreateSoundBuffer` and
   `DuplicateSoundBuffer` (slot 5) calls go to the new one; a duplicate of a
   buffer made before the switch still goes to the original. Buffers of two
   DirectSound objects mix in Windows' audio engine like two programs.
   Releasing the game's object releases the replacement.
3. If the replacement cannot be made, or loses its buffers too, the game
   gets a **silent buffer**: a complete `IDirectSoundBuffer` (with
   `IDirectSound3DBuffer` for 3D sounds, which GameOS queries) that accepts
   every call, keeps the sample data in memory and advances its play
   position in real time, but plays nothing. That device then gets one
   attempt per buffer, no retries, so loading is not slowed. The game starts
   without those sounds instead of stopping.

Only `DSERR_BUFFERLOST` is handled; other failures reach the game
unchanged. Primary buffers are not replaced. `[sound] recover=0` restores
the 1.9.1 behaviour (retry, then the game's own error).

Verified with the test aid (below) from the in-game failure points of the
issue: with `recover=0` the game stops on the same STOP as the reports
(`CreateSoundBuffer(...: DSBCAPS_CTRLVOLUME | DSBCAPS_LOCSOFTWARE , (PCM
16-bit, 2 Channel, 22050Hz, 88200bps))`); with recovery on, the replacement
takes the buffers and the game runs; with the replacement failing too, the
buffers are silent and the game runs. Whether a new object helps against
the real failure (the issue's hypothesis) is not yet confirmed on the
affected machine; the silent fallback covers it either way. Buffers that
already exist when the device breaks are handled separately (next section).

Test aid: `[debug] sound_lost=N` makes GameOS' own `IDirectSound` (the one
opened by device GUID) return `DSERR_BUFFERLOST` for every secondary buffer
from the Nth buffer request on; `sound_lost_all=1` makes its replacement fail
too. DirectShow's object is left alone (it retries a failed buffer forever
and the movie stalls). With `Set-Mw4IntroSkip.ps1`, `sound_lost=2` hits the
stereo STOP of the 22:48 report and `sound_lost=3` the mono buffer of the
22:58 report (#47).

### Lost buffers while playing (`[sound] recover=1`; issue #44)

A buffer that already exists can lose its memory too (device change,
endpoint briefly gone). It then returns `DSERR_BUFFERLOST` from every call
until `Restore()` is called, which GameOS never does; it treats the failure as
fatal. In the session of issue #44 GameOS was already showing a crash
dialog, paused its sounds for it, met such a buffer in `GetStatus` and showed
"Nested exception! - Cause: 'SoundPause' ... DSERR_BUFFERLOST - GetStatus"
instead of the real error.

The hook patches the `IDirectSoundBuffer` methods GameOS uses, in the vtable
shared by all secondary buffers (patched on the first real buffer; the
silent buffers of #46 have their own): slots 4 `GetCurrentPosition`, 9
`GetStatus`, 11 `Lock`, 12 `Play`, 13 `SetCurrentPosition`, 15 `SetVolume`,
16 `SetPan`, 17 `SetFrequency`, 18 `Stop`, 19 `Unlock`, 20 `Restore`. On
`DSERR_BUFFERLOST` it calls `Restore()` and repeats the call once. A buffer
that stays lost answers as an idle one: the call returns `DS_OK` and does
nothing, `GetStatus` reports "stopped", `GetCurrentPosition` 0, and `Lock`
hands out zeroed scratch memory that `Unlock` frees. The game goes on
without that sound. Restored memory is silent until GameOS writes it again
(streamed music does at once). Log: `sound: GetStatus on buffer <p>:
DSERR_BUFFERLOST; restored` or `...; still lost, answered as an idle buffer`
(first 5, then every 500th). `[sound] recover=0` passes the error to the game
again.

Verified with the test aids below, in the menus (12 s after start, during the
startup sounds) and in an Instant Action mission:

| Run | Result |
|---|---|
| `sound_lost_play=12`, `recover=0` | "Fatal Error": `FAILED (0x88780096 - DSERR_BUFFERLOST) - GetStatus(0x13d16df0)` (and `Lock`, `put_Volume`), as in the issue |
| `sound_lost_play=12` | buffers restored, the game runs |
| `sound_lost_play=12`, `sound_lost_all=1` | `Restore` fails too; idle answers, the game runs |
| `abl_crash=58`, `sound_lost_play=-1`, `sound_lost_all=1`, `recover=0` | the #44 sequence: the script crash, then `GetStatus` `DSERR_BUFFERLOST` while GameOS pauses the sounds; "Fatal Error" |
| the same with recovery on | GameOS' normal Error dialog with the real error (`Attempt to read from address 0x00000094`) only |

Test aid: `[debug] sound_lost_play=S` makes every real buffer lost S seconds
after start until it is restored (`sound_lost_all=1`: `Restore` fails too);
`-1` loses them when the `abl_crash` test fires.

### ABL script crash report (issue #44)

The mission scripts run in ABL, the FASA script interpreter also used by
MechCommander 2. The crash of issue #44 (2026-11-24, in a campaign mission)
was an access violation at `0x00667FA4` in ABL's routine call (3.1c
`0x00667D40`; retail PR1 `0x0064F060`, the same code). After the called
routine returns, its exit (`0x00664010`) restores the caller's code pointer
from the routine's stack frame, and the next token is read through it:

```text
00664060  8B 48 0C           mov ecx,[eax+0Ch]       ; eax = stack frame: return address
00664063  89 0D A0 81 1E 01  mov [011E81A0],ecx      ; codeSegmentPtr
...
00667F98  A1 A0 81 1E 01     mov eax,[011E81A0]
00667FA4  0F BE 10           movsx edx,byte ptr [eax] ; fault
```

So the frame held a bad return address: a damaged ABL stack, or code freed
while it ran. The code is unchanged from retail, the hook does not run in
that path, and it happened once, without a dump; the cause is not known. The
hook now writes the script state when it happens again: a vectored exception
handler sees a fault inside the routine call (`0x00667D40`-`0x00667FCA`,
found by pattern) before GameOS does, logs

```text
abl: access violation at 00667FA4 (reading 00000094) returning from ABL routine 'sit'
(library none) in module 'MW4Mission'; call depth 1, code pointer 00000094, stack frame 14530A38
```

and lets GameOS handle the exception as before (its dialog text is logged as
`gameos: error #n (flags 0x2011): ...`). Nothing in the game changes.

Test aid: `[debug] abl_crash=S` writes `0x94` over the current ABL frame's
return address from S seconds after start, which reproduces the fault in a
mission (the example above); the game then stops on GameOS' Error dialog.

### GameOS error reports (`[gameos] heap_fallback=1`; issue #47)

**"Nested exception! - Cause: 'GetProcessorDetails' ... Attempt to read from
address 0x00000094 at 0x6fabaa."** GameOS' error handler (3.1c
`0x006FF600`, `__stdcall (flags, text)`) builds a report of the machine
before it shows the error. Its `GetProcessorDetails` step allocates a
12-byte object with `operator new` (`0x0040F3E0` = `gos_Malloc(size, -1)`).
`-1` means "the current heap", the top of the stack kept by
`gos_PushCurrentHeap` / `gos_PopCurrentHeap` (`0x006FB3C0` / `0x006FB400`,
global `0x0123123C`); the bottom of that stack is null. `gos_Malloc`
(`0x006FA790`) replaces a heap argument of 0 with the "Client Default" heap
(`0x01231240`) but not the `-1` substitution:

```text
006FAA11  8B 45 0C           mov eax,[ebp+0C]        ; heap argument
006FAA14  83 F8 FF           cmp eax,-1
006FAA17  75 0B              jne 006FAA24
006FAA19  8B 15 3C 12 23 01  mov edx,[0123123C]      ; current heap, may be 0
006FAA1F  89 55 0C           mov [ebp+0C],edx
006FAA22  EB 0C              jmp 006FAA30            ; no null check
006FAA24  3B C7              cmp eax,edi             ; edi = 0
006FAA26  75 08              jne 006FAA30
006FAA28  A1 40 12 23 01     mov eax,[01231240]      ; Client Default heap
006FAA2D  89 45 0C           mov [ebp+0C],eax
...
006FABAA  8A 88 94 00 00 00  mov cl,[eax+94h]        ; heap id -> fault on 0
```

An error raised while no heap is pushed (the mono sound-buffer path of #46,
the fullscreen-switch errors of 2026-11-15) therefore crashed the handler,
and the player saw this box instead of the real message. Every `0x6FABAA`
entry in Windows Error Reporting is that: some other error first, then the
handler's crash.

The hook replaces the 11 bytes at `0x006FAA19`
(`8B 15 <cur> 89 55 0C EB 0C`) with `A1 <cur> 89 45 0C 90 90 90`
(`mov eax,[cur]; mov [ebp+0C],eax; nop x3`), so the code falls through to the
existing "heap == 0" test and a null current heap uses Client Default. Only a
call that would have faulted changes; a block records its heap in its header,
so freeing it is unchanged. Verified: with `[gameos] heap_fallback=0` and
`[debug] sound_lost=3` the game shows the issue's "Fatal Error" box (hook log
`Attempt to read from address 0x00000094`); with the fix the same failure
shows GameOS' normal Error dialog with the `DSERR_BUFFERLOST` text.
`[gameos] heap_fallback=0` turns it off.

**Error text in the hook log.** The handler is also detoured (9 bytes:
`push ebp; mov ebp,esp; sub esp,1E0h`) so that every message it receives is
written to `mw4hook-<pid>.log` before the dialog:
`gameos: error #<n> (flags 0x182): FAILED (0x88780096 - DSERR_BUFFERLOST) -
CreateSoundBuffer(...)`. GameOS passes its non-fatal warnings through the
same handler with the same flags (DirectInput `Acquire`/`Poll` failures
every frame, DirectPlay probes), so each distinct text is logged once; `n`
counts all calls. The original error is then kept even if the handler
itself fails.

### "Hardware Error" at startup: renderer choice and texture memory test

The dialog "Your current hardware or driver setup is not compatible with
MechWarrior 4" (`MissionLang_MERCS.dll` strings 57/58) is shown at startup
(3.1c `0x0040AC4E`) when GameOS reports, through
`gos_GetMachineInformation(0x33)`, that it is not on the hardware renderer
(flag `0x012423A4`, set only by the hardware device setup `0x00710790`).
GameOS' renderer setup (`0x00711620`) tries hardware Direct3D only when the
renderer option is 0 and at least one display device has a Direct3D 7 device
with hardware rasterization (`D3DDEVCAPS_HWRASTERIZATION`, checked by the
`IDirect3D7::EnumDevices` callback `0x0073C710`). It falls back to the
software renderer (3) when that is not so, or when the hardware setup
rejects the device. A broken `options.ini` (section 4.1 of AGENTS.md) is one
way to get there; others are a missing GPU driver ("Microsoft Basic Display
Adapter"), Remote Desktop or a virtual machine, and the setup's own checks.

**NVIDIA: the game's own `imagehlp.dll` (the cause on NVIDIA, #35).** On two
NVIDIA desktops (RTX 3090, RTX 5080) every hardware surface the device check
tried failed with `DDERR_NODIRECTDRAWHW` (`0x88760233`), so GameOS found no
hardware 3D device (`devcaps 0x00000000`) and showed the dialog; DxDiag still
reported DirectDraw and Direct3D acceleration as enabled. A player fixed it by
renaming `Assets\Binaries\imagehlp.dll` (2003). GameOS loads that file by
full path with `LoadLibraryA` (import slot `0x00782230`, at `0x00734ABE`, in
its debug-helper setup `0x00735430`, after it loads `dbghelp.dll`) and falls
back to `imagehlp.dll` from a second folder (`0x00734B24`) when that fails.
With the old copy in the process, later loads of `imagehlp.dll` bind to it,
and NVIDIA's display driver then does not bring up its DirectDraw/Direct3D
hardware path. The patch changes no game file, so `imagehlp.cpp` detours
KernelBase's `LoadLibraryA` from DllMain (before GameOS runs; the packed
executable fills its imports late) and refuses only
`...\assets\binaries\imagehlp.dll` (`ERROR_MOD_NOT_FOUND`). GameOS then takes
its fallback, Windows' `imagehlp.dll`, as after the rename. Log: `imagehlp:
not loading the game's own imagehlp.dll; Windows' is used instead`. Verified
in-process through GameOS' own import slot (the game's copy refused with
error 126, Windows' copy loaded); the dev PC's AMD path never reaches that
setup, so the NVIDIA result rests on the player's rename test.

**1.7.5 did not fix it; 1.7.6 sets the file aside.** Refusing GameOS' own
full-path load was not enough on the NVIDIA PC: GameOS also puts
`assets\binaries` on the game's DLL search path, so a load of `imagehlp.dll`
by name (as a driver or any module does) still finds the old copy there. The
installer now renames the file to `imagehlp.dll.mw4patch-disabled` and
uninstall renames it back (`docs/PATCHER.md`); the hook's refusal stays as a
second layer for installs where the file is back.

**Texture memory test (skipped).** The hardware setup rejects a card whose
local + AGP video memory (record `+0x10AC` + `+0x10B0`, from DirectDraw) is
below the game's minimum of `0x1400` KB (5 MB, set at `0x0040B3BC`):
`mov ecx,[min]; cmp ecx,ebx; je; shl ecx,0Ah; cmp eax,ecx; jb <reject>`
(`0x007111BA`). The total is a 32-bit byte count; current cards report
gigabytes, so it can wrap below 5 MB, and no current card has less. The hook
NOPs the `jb` (pattern `texture_memory_test`, always on; log `display:
texture memory minimum skipped`). The other checks after it (the
`VideoCard.txt` `LowEndCard` flag, which only applies to a few Intel 8xx
chips under Windows 98, and the Direct3D caps bits) are unchanged.

**Device caps test (logged, then accepted).** After the memory test the
setup rejects the card unless the `VideoCard.txt` `LowEndCard` flag is clear
and the triangle caps from `GetCaps` (the `D3DDEVICEDESC7` at `0x01242078`,
`dpcTriCaps` at `+0x3C`) include `D3DPMISCCAPS_CULLNONE`, `SRCALPHA` /
`INVSRCALPHA` blending, `D3DPTEXTURECAPS_PERSPECTIVE`, `D3DPTFILTERCAPS_NEAREST`,
`D3DPTBLENDCAPS_MODULATE` in the DX5-era `dwTextureBlendCaps`, and
`D3DPTADDRESSCAPS_WRAP` (`0x007111CF..0x0071123F`). Every GPU of the last 25
years does all of these, but a current driver need not advertise the legacy
bits. An RTX 5080 got the Hardware Error with the hardware device created
and the memory test passing (#35; dgVoodoo and the DX11 build worked). The
hook replaces `test dh,8; jne <reject>` with a jump to a stub that logs the
caps and continues on the success path (pattern `device_caps_test`; log
`renderer: hardware device caps: ... ; the game would reject it for missing
<bits>` or `; all the game checks`).

**Diagnostics.** After each renderer setup the hook logs the inputs and the
result, and each display device's caps:

```
renderer: option 0, 3 device(s), 4 with hardware 3D, selected 0, windowed, 32-bit -> hardware Direct3D
renderer:   device 0 "aticfx32.dll" devcaps 0x061BBEF1 (hardware rasterization)
```

and the ddraw log lists every Direct3D device Windows offers (`d3d device
"Direct3D HAL" (...): devcaps ... hardware rasterization`) and any failed
`CreateDevice` with its HRESULT. A player's log then shows which input sent
the game to the software renderer.
### Input devices at startup (`[input]`; issues #34, #40)

At startup the game enumerates every attached DirectInput device
(`EnumDevices`, all types, attached only; 3.1c `0x00720F60`) and opens each
one that is not a mouse or keyboard with `CreateDeviceEx` (callback
`0x00720FA0`; a device it cannot open is skipped). Opening a HID device makes
Windows' DirectInput build the device's object list. On one player's PC
that crashed the game before the window showed anything: an access violation
in `dinput.dll` 10.0.26100.8115 at `CHid_InitAxisClass+0x63E` (offset
`0x12941`, named with Microsoft's public symbols). That function appends one
0x74-byte axis entry per input value without checking the count the table
was allocated for (`CHid_AllocObjectMemory`), so a device whose HID
description doesn't match that count writes past the heap block. The stock
game does the same; the crash is not in the patch's code.

The game only uses joysticks, gamepads and wheels (`DIDEVTYPE_JOYSTICK`), but
it also opened everything DirectInput lists as `DIDEVTYPE_DEVICE`: lighting
controllers, headset and media keys, microphones, touchpads and the extra
HID collections of gaming keyboards and mice (the dev PC lists over 30). The
`dinput.dll` proxy now always wraps `IDirectInput::EnumDevices` (vtable slot
4), `CreateDevice` (3) and `IDirectInput7::CreateDeviceEx` (9):

- devices of type `DIDEVTYPE_DEVICE` are not offered to the game
  (`[input] other_devices=1` restores the stock behaviour);
- `[input] controllers=0` leaves only the system keyboard and mouse;
- every device is logged once with its type and whether it was offered
  (`dinput: device "Razer Spectre" (other device, type 00010001) not offered
  to the game`);
- opening a controller is logged before and after, and runs under a guard: if
  DirectInput faults inside it, the device is logged (`opening "..." crashed
  DirectInput`) and the open fails like an unplugged device. The fault means
  DirectInput already wrote past its table, so this is a last resort.

**Device-agnostic protection (after 1.7.3).** 1.7.3 still crashed for the same
player, at `CHid_InitAxisClass+0xF6` (another write through a table pointer
for a value cap), so the patch no longer depends on knowing which devices
are bad. `input_probe.cpp`:

1. **Probe.** Before the game's first enumeration, the hook runs
   `rundll32.exe "<game>\dinput.dll",ProbeInputDevices <mode>|<skip list>|<file>`
   (32-bit rundll32, `CREATE_NO_WINDOW`; DllMain does no work in that host;
   `ProbeInputDevices` resolves the real DirectInput only when it runs). The
   mode is `S` (list the controllers and open them: the default), `A`
   (`other_devices=1`: list every device and open controllers and other
   devices), or `T<n>` (list one `DIDEVTYPE`; used for the fallback below).
   The probe creates each device it opens, sets the joystick data format, the
   cooperative level (hidden window), acquires, polls and reads it. It writes
   each step to the file before taking it; a crash is recorded by its own
   unhandled-exception filter (`crash C0000005 dinput.dll+0x...`) and ends
   the process without Windows Error Reporting. The hook keeps the device the
   probe stopped on from the game and runs another round without it (up to 4
   rounds, 6 s each), so the devices after it are checked too. Measured: the
   `S` round opens and reads the Logitech Extreme 3D in about 0.7 s (process
   start, DirectInput, enumeration); an `A` round opened 28 devices in 0.3 s.
   The result is cached in `[probe]` of `mw4hook-input.ini` keyed by a
   DirectInput-free fingerprint of the attached raw-input devices (and the
   `other_devices` mode); `[probe-blocked]` stores devices the probe found
   bad. With the same devices on the next launch the probe is skipped
   (`input: device set unchanged; reusing the previous probe result`).
2. **Crash memory** (`mw4hook-input.ini` next to the game). Before the game
   opens a controller it is written to `[opening]` and removed when the open
   returns. An entry left there means the game closed during that open: at
   the next start it moves to `[skip]` and the device is not offered again
   (`input: the game closed while opening "..." last time; it is skipped from
   now on`). Delete the file to try the device again (this also clears the
   cached probe result). Uninstall removes it. This also covers machines
   where the probe cannot run.
3. The guard above, and `[input] controllers=0`.

Every decision is logged: `dinput: device "..." (controller, ...) not offered
to the game: DirectInput failed opening it in the probe (C0000005
dinput.dll+0x123F9)`.

**The full listing no longer costs the joystick (issue #40).** A player's
Logitech headset and receiver made DirectInput crash while listing the
devices. The probe then reported the listing as unsafe and the game was given
the keyboard and mouse only, so Options > Controls greyed the joystick out.
The game now asks DirectInput for one type at a time:

- keyboard and mouse (the system devices), then
- controllers (`DIDEVTYPE_JOYSTICK`) when `[input] controllers=1`.

`EnumDevices(0)` (the stock walk of every HID device) is used only with
`[input] other_devices=1`, which is opt-in. The default path never touches
the other HID devices, so a headset or receiver cannot cost the player the
joystick. With `other_devices=1`, an `A` listing that fails falls back to
`S` and `T1`, so a broken other device still cannot cost the controllers.
The probe measures the same thing before the game sees it; if the controllers
cannot even be listed on their own, the game gets the keyboard and mouse only
and the log says why (`input: the controllers cannot be listed safely ...`).

Gamepads are controllers too: the Xbox 360 Controller for Windows enumerates
as `DIDEVTYPE_JOYSTICK` (subtype gamepad, `00010404`) and is listed next to
the joystick in Options > Controls. The filter is by DirectInput device type,
not by vendor or model, so any joystick, gamepad or wheel is offered; the
headset/microphone collections stay in `DIDEVTYPE_DEVICE` and are not.

**Gamepad axes (`[input] gamepad_layout=1`; issue #42).** A gamepad reports
its right stick as `Rx`/`Ry` and its triggers as `Z`/`Rz`, not where MW4
expects a joystick. The `GetDeviceState` hook rebuilds the buffer for a
`DIDEVTYPEJOYSTICK_GAMEPAD` device (the Xbox 360 pad is subtype 4):

- left stick X stays X: Turn Left/Right, as in MW5;
- the stock pad axes for pitch/torso/throttle are neutralised: on this pad
  **Z and Rx both drive the game's throttle**, so feeding the right stick into
  either made it accelerate as well as twist. The drive hook writes the torso
  **yaw/pitch rate commands** directly instead: right stick X twists right /
  left, right stick Y pitches up / down;
- the left stick's Y is not given to the game as an axis. The drive hook reads
  it and sets the game's Accelerate/Decelerate held counters, so the throttle
  ramps and holds like W/S, and Throttle Decay works. Centered leaves the
  keyboard counters alone.

The Logitech Extreme 3D is subtype 1 (traditional/unknown), so it keeps the
stock axes. The gamepad's face buttons still use the game's joystick bindings;
the full MW5 button layout is issue #42's follow-up.

**Joystick > None.** The Joystick list gets a **None** item after the devices
(`OM_Controls.script` is rewritten in memory, like the Windowed checkbox).
Selecting it writes `[input] joystick_none=1` and zeroes every joystick's
`GetDeviceState` result (centered axes, no buttons, no throttle), so the
game's own polling cannot move the 'Mech; keyboard and mouse keep working.
The controllers stay in the list, and picking one clears the flag and turns
the joystick back on. The script's remap poller is guarded so the None index
(out of range) is never passed to `js_getbutton`/`js_getaxis`.

### Direct3D: per-frame display rebuild, depth buffer

Found 2026-11-16 by A/B with all display features disabled (the stock game
behaves the same):

- **Per-frame rebuild (frame rate, garbled audio).** GameOS clears through a
  wrapper (`0x00742EF0`, calls `IDirect3DDevice7::Clear`); its viewport setup
  (`0x00716230`) re-runs the **whole windowed DirectDraw/Direct3D setup**
  (`call 0x0070FB90` at `0x00716355`) whenever that Clear fails. GameOS
  renders some 3D elements into a 256x256 texture that has no depth buffer
  and asks to clear depth there; current Direct3D 7 returns
  `D3DERR_ZBUFFER_NOTPRESENT` (`0x88760816`), so the display was rebuilt
  every frame in missions and in the 3D campaign screens. Measured in the
  campaign mission Tharkad - Checkmate: 9-17 fps before, 110-150 fps after;
  the stalls also starved streaming audio. The ddraw proxy hooks
  `IDirect3DDevice7::Clear` (reached via `IDirectDraw7::QueryInterface(
  IID_IDirect3D7)` -> `IDirect3D7::CreateDevice`, vtable slot 10) and, when a
  Clear fails, retries without the stencil flag and then target-only; a
  depth-only Clear on a target without depth is a no-op. `[display]
  clear_fix=0` disables it.
- **Depth buffer not bound (see-through terrain, grey sheets).** GameOS
  attaches the depth buffer to the render target *after* creating the
  Direct3D device. A DX7 device binds the depth buffer attached to its render
  target only at creation or `SetRenderTarget`, so the shell and mission
  devices rendered with no depth test at all (geometry in draw order) and
  every depth Clear failed with `D3DERR_ZBUFFER_NOTPRESENT`. In the Clear
  hook, when that error occurs and the render target has a depth buffer
  attached, the proxy calls `SetRenderTarget` with the same target (binds it)
  and retries. Once per device; afterwards Clear succeeds. `[display]
  depth_fix=0` disables it.
- **Depth buffer precision.** GameOS first asks for a 32-bit depth buffer with
  the Z bits in the high 24 bits (`dwZBitMask 0xFFFFFF00`, 8 stencil bits).
  Current drivers only offer the standard layout (`0x00FFFFFF`), so the
  request fails with `E_NOTIMPL` and GameOS falls back to **16-bit** depth.
  The proxy retries the failed request as standard D24S8 (or D24X8 if no
  stencil was asked for) and reports the created format back. `[display]
  zbuffer_fix=0` disables it.
- **The hooks must be re-applied to every DirectDraw object** (2026-11-17).
  The proxy patches the shared `IDirectDraw7` vtable (`QueryInterface`,
  `CreateSurface`, `GetGDISurface`, `GetAvailableVidMem`). It used to patch
  it once, for the first object. A trace showed the slots holding the
  original functions again for every later `DirectDrawCreateEx` object (the
  display rebuilds at a resolution change and at mission start). So the
  mission device got none of the Direct3D fixes above, and the per-frame
  rebuild and see-through terrain came back. Measured at 1920x1200 in Eaton -
  Merc Alley: 13-15 fps with the hooks lost, 363 fps once
  they were re-applied, with one `SetWindowPos` in place of the rebuild loop.
  The proxy now checks each new object and re-applies the hooks when they
  are gone. It logs `DirectDraw vtable ... had lost its hooks; re-applied`.
  What puts the original vtable back has not been found.
- The Direct3D 7 runtime gives each device its own vtable copy and can switch
  a device to another copy; the production hooks only rely on the `Clear`
  slot (verified to stay hooked on the mission device). The development trace
  (`[debug] d3d_trace=1`) hot-patches `SetTexture`/`SetTextureStageState`
  and re-patches the current vtable from there; it logs render states, draw
  categories, texture checksums, and supports a draw filter and a one-frame
  pixel probe through `mw4hook-d3dfilter.txt` (see `ddraw_proxy.cpp`).

### MW5-style controls (opt-in, `[controls] mw5=1`) and Throttle Decay

Issue #13. Both off by default. `mw5=1` gives the faster W/S and the MW5 key
layout; **Throttle Decay** is a separate On/Off switch on Options > Game
(below Splash Damage, included in that tab's Reset), saved as
`[controls] decay=` in `mw4hook.ini`. It is added to `OM_Game.script` in
memory the same way as the Windowed checkbox (option id 202). The drive hook
is installed whenever the hook layer is on, so the switch works at any time;
with `mw5=0` and decay off it changes nothing.

**Driving** (`controls.cpp`). The keyboard drive step `0x0054F2A0`
(thiscall, one `double` = time; called every frame from `0x00550120`) reads
the Accelerate/Decelerate "held" counters (`+0x3E4`/`+0x3E8`, set by the
command handlers `0x00559120`/`0x005591E0`) and steps the working throttle
`+0x2D8` (float, -1..1) by ±0.02 every 0.05 s; at its end the value is stored
in `+0x564` for the next frame. Per-mech minimums (`+0x64C`, `+0x650`) make
it skip the band around 0. A 5-byte detour runs the step, then:

- (`mw5=1`) repeats the game's own W/S step once (twice the rate: 0 → full
  in about 1.1 s instead of 2.5 s); only small changes, so presets are
  untouched,
- (Throttle Decay on) with W/S released, eases the throttle to 0 in both
  directions (`t·e^(-dt/0.35 s)`, snapping to 0 below the mech's minimum
  forward/reverse throttle: about 0.6 s from full forward, 0.45 s from full
  reverse). Only a throttle set with W/S decays; one set by a number-key
  preset, X, or a joystick holds until W/S is used again,
- S keeps running from forward through 0 into reverse, as in MW4.

**Key layout.** With `mw5=1`, the DEFAULT button in Options > Controls
(`ShellControlSetDefault`, 100) first restores MW4's factory layout, then the
hook assigns an MW5-style layout through the game's own
`ShellControlAssignValue` (101: row, column, key `<<8`, modifier `<<8`, all
passed as pointers; the game keeps only the virtual-key code and Shift = 2 /
Ctrl = 4 flags, and removes a key from any other command it was on). The
bindings therefore behave and save exactly like a manual remap (the game
handles chat, Shift/Ctrl). With `mw5=0` DEFAULT gives MW4's factory layout as
before. MW4's factory layout is not WASD (`=`/`-` throttle, arrows turn,
J jump jets); MekTek pilot profiles ship with their own WASD layout.

| Action | Key | | Action | Key |
|---|---|---|---|---|
| Turn left / right | A / D | | Target under reticule / next enemy / previous enemy | R / T / Shift+T |
| Throttle up / down | W / S | | Target next friendly | Q |
| **Full stop** (Set Throttle To 0%) | **X** | | Fire groups 1–6 | 1–6 |
| **Power** (Shutdown/Startup) | **P** | | Throttle 20–90% / 100% | Numpad 2–9 / Numpad 0 |
| Startup 'Mech | Shift+P | | Pitch torso up / down, twist left / right | ↑ / ↓ / ← / → |
| Jump jets | Space | | Look left / right | Shift+← / Shift+→ |
| Centre torso to legs | C | | Chain fire (Toggle Group Firing Mode) | Backspace |
| Crouch | Shift+C | | Toggle Forward/Reverse | `\` |
| Flush coolant | F | | Select next weapon | Ctrl+P |
| Override auto shutdown (heat) | O | | Screen snapshot | F12 |
| Show mission objectives | Shift+O | | Night vision (light amplification) | N |
| Battle grid (radar/map) | B | | Next nav point | Shift+N |
| Toggle zoom window | Z | | Toggle radar range | Shift+R |

The same step turns the mouse on and puts the Mouse X Axis on the torso, as
in MW5 (`SetMouse` 213 = 1, `SetMouseXAxis` 225 = 2; that list is 0 None,
1 Turning, 2 Torso). MW4's factory default leaves the mouse X axis on None.

**New pilots.** A pilot created in the Roster starts from MekTek's template
profile. Its Controls list shows a WASD layout, but a mission plays with
MW4's factory keys (W/S do nothing, `=` accelerates). That reproduces in the
stock game, and Options > OK alone does not fix it. The hook remembers a
pilot created with `ShellCreateNewPilot` (18). When that pilot is next
selected (`ShellSelectPilot` 19, called by START and the roster list), it
applies the layout and saves (`ShellSaveOptions` 51), as DEFAULT + OK would:
MW4's layout, or with `mw5=1` the MW5 layout plus mouse on / X axis = Torso.

Two traps found along the way:

- Calling the layout during creation itself hangs the game.
- `ShellControlAssignValue` mails the Options > Controls screen
  (`OM_Controls`) to redraw the row; with that screen closed, the game tries
  to load it in the middle of the callback and hangs. Outside the screen the
  hook calls the handler's core directly instead (`0x004FCA50`, thiscall on
  the controls object; pilot index, row, virtual key, modifier flag 1 / 2 /
  4 / 0x10). All of it is read from the handler's own instructions (pattern
  `C1 FA 08 83 FA 1B 0F 84` at `0x0051AFC8`); nothing is hard-coded and no
  code is changed.

Verified: a new pilot in Instant Action accelerates with W and stops with X.
The mouse setters (213, 225) do not touch the screen and are called normally.

Everything else keeps MW4's factory key (Center Legs To Torso Shift+Space,
chat Y/U, lance orders F1–F10, group toggles Shift+1–6, `[`/`]`, V view).
The Controls list names keys by scan code, so the arrow keys are shown as
"Num 8/2/4/6" (the numpad presets show the same names); both work as bound.

Verified in the campaign mission Tharkad - Checkmate: X stops, Numpad 5 = 50%,
Numpad 0 = 100%, P shuts down and starts up, W/S rates as above; with Throttle
Decay on, full forward and full reverse ease to 0 after release, a Numpad 5
preset holds, and a W tap from it decays again.

### Mouse aim point (`[aim] track_pointer=1`, part of the MW5 controls; issue #15)

It is installed together with the MW5-style controls: a first install sets
`track_pointer` to the same choice as `mw5`, and changing the MW5 checkbox
in the installer aligns it again. An update keeps the installed
`track_pointer` value, so it cannot turn the aim point (and with it the
Gyro Aim switch) off on its own. There is no in-game switch for the aim
point itself.

**Stock behavior.** The mouse sets a torso turn *speed*. The per-frame mouse
step (`0x0054EDA0`) adds each frame's motion × sensitivity (`+0x17C`) to an
accumulator (`+0x554` X, `+0x558` Y, clamped to ±1). That accumulator is
the torso rate command, and it drains by `clamp(acc, ±maxchange) × 4 × dt`,
but by at least `minchange` per frame (`options.ini [mouse] minchange=0.015 /
maxchange=0.75`). So:

- the torso keeps turning after the mouse stops (the accumulator empties
  over time),
- fast motion saturates at ±1, so a flick lands short,
- the minimum drain is per frame, so at 150 fps small movements disappear
  about 5× faster than at 30 fps (issue #3).

**With `track_pointer`.** The mouse moves an **aim point**: an angle from
the legs, in radians, resolution independent. In aim mode the mouse step's
motion is taken and the stock accumulators are kept at 0. After the drive
step (which computes the torso keys and auto-centering), the hook:

- moves the aim point by motion × sensitivity × 0.116 rad per slider unit
  (`[aim] sensitivity` multiplies it), in the same directions as the stock
  mouse, including the game's Y invert;
- clamps it to the mech's own twist and pitch limits, so it **stops at the
  limit** and nothing piles up beyond it. The limits are the ones the game's
  torso update (`0x005F3C30`) clamps with: it gets the 'Mech's torso data
  from the torso state's sub-object at `+0x78` (virtual `[1]`, no
  arguments) and clamps the yaw / pitch to ±`+0x63C` / ±`+0x640` (twist /
  pitch rate at `+0x634` / `+0x638`). Measured: Vulture 2π / 50°,
  Hunchback 120° / 50°. Until issue #37 the hook read `mech+0x76C` /
  `mech+0x7C8`, which hold 80° / 30° on both, so every 'Mech's aim point
  stopped at 80° / 30° (they remain the fallback if the torso data cannot
  be read);
- **a torso that turns all the way round** (twist limit ≥ π, the Vulture):
  the update wraps the yaw to ±π (`0x00420FB0`) before it clamps, so such a
  limit never stops the torso. The aim point then has no limit either. It
  wraps like the yaw and may lead the torso by at most π − 0.05 either way,
  so the way round is never in doubt and spinning the mouse does not pile
  up turns for the torso to catch up on;
- steers the torso (`+0x2E4` yaw, `+0x2E0` pitch) with
  `clamp((target - angle) / (rate × τ), ±1)`. That is full rate while far
  away, then proportional, so there is no overshoot. τ = max(2 frames, 60 ms).
  Within 0.0005 rad of the aim point (under a pixel) the command is exactly
  0 (issue #32). The proportional tail never reaches 0 by itself, and the
  game starts the torso twist sound (`sfx_torso.wav`, controller event
  `0x17`) for any yaw command other than exactly 0.0 (`0x0054E0AA`), while
  it only moves the torso for |command| ≥ 0.0001 (`0x0081851C`). The
  leftover command kept the sound playing with the torso standing still.
  `rate` is learned per axis from the torso's response (the measured twist
  rate was 0.78 rad/s and pitch 0.64 rad/s on the test mech), which also
  absorbs the game's zoom speed modifiers.

It works with the game's other torso controls:

- **Auto-centering is off in aim mode** (issue #31). The game's automatic
  centering (`options.ini [special commands] autotorsocenter`; the default 2
  means "after a delay") turns the *legs* toward the torso and, in the same
  step, counter-rotates the torso (`+0x2DC` and `+0x2E4`, `0x0054FD10`). With
  an aim point this read as the 'Mech turning by itself whenever the player
  aimed. The centering block of the drive step reads the mode from one
  global (`mov eax, [0x011D0BC0]` at `0x0054FCB5`, pattern
  `A1 ?? ?? ?? ?? 83 F8 01 0F 84 ?? ?? ?? ?? 8B 96 D0 06 00 00 83 FA 01`),
  so while aim mode is in use the drive hook sets it to 0 for the call and
  restores it afterwards. Nothing in the code is patched and `options.ini`
  is unchanged. Mode 0 still runs the explicit commands: the centering
  state `+0x6D0` (1 / 2) is checked next to the mode, bypasses the delay
  (`+0x6D4` against the tuning value at `+0x8C`), and is cleared when the
  torso is centered. So **Center Legs To Torso** and **Center Torso To
  Legs** keep working.

  `[aim] auto_center=1` restores the earlier behavior: the hook keeps the
  counter-rotation and moves the aim point with it, so the aim holds still
  in the world while the legs catch up (verified on the HUD compass: a 4°
  flick changed the heading 1° → 5°, and it stayed at 5° through 6 s of leg
  centering).
- **Torso keys** (held counters `+0x464`..`+0x470`) and **Center Torso**
  (`+0x6D0`) drive the torso as usual. The aim point follows the torso while
  they are in use.
- **The joystick's Y (pitch) and Z (twist) axes** drive the same commands.
  While either axis is moved, the hook leaves that command alone instead of
  replacing it with the aim steering, and moves the aim point to the torso,
  so the stick pitches and twists as usual; with the stick centered the
  mouse aim takes over again. Before this the aim code replaced `+0x2E0`
  every frame, so a joystick could not look up or down while the aim point
  was in use (the default with the installer's MW5 controls).
- Turning the legs (A/D) carries the aim point along, as in the stock game,
  unless Gyro Aim is on (below).

**Gyro Aim** (issue #17). An On/Off switch on Options > Game, below Throttle
Decay. It is only added when `track_pointer` is installed, uses option id 203
and is saved as `[aim] gyro=` (off by default; the installer keeps it on
Update). While the legs turn, from A/D or Center Legs To Torso (or
auto-centering with `[aim] auto_center=1`), the aim point keeps
its direction in the world:

- The legs' heading is read from the mech's rotation matrix:
  `atan2(mech+0xFC, mech+0xF4)`, mirrored at `+0x114` / `+0x11C`, with
  + = left like the torso yaw. It was found by diffing the mech before and
  after a held turn.
- Each frame the legs' turn is taken off the torso's twist angle directly
  (`torso+0x19C`, clamped to the twist limit), and the aim point moves with
  it. So the torso holds its world direction like a gyro-stabilized turret,
  however fast the legs turn.
- The legs turn in the frame's update after the drive step, and the frame
  is drawn after that. Taking off only the turn measured since the last
  step (1.7.1 and earlier) drew the aim one frame of leg turn off. That
  amount changes with each frame's length, so the view shook while A/D was
  held (issue #33): over a 0.8 s turn the drawn aim slid 0.032 rad and a
  56 ms frame threw it 0.013 rad. Now this frame's turn is predicted and
  taken off in the same step, plus whatever the last prediction missed.
  The legs turn by rate × their turn command (controller `+0x2DC`, set by
  A/D and the Center Legs commands) × the frame time; the rate is learned
  from the last frame (0.957 rad/s on the test Archer, the same at every
  command and frame time).
- At the twist limit the aim point stops and the torso is carried with the
  legs (a torso that turns all the way round never reaches one). With Gyro
  Aim on, this also replaces the auto-centering compensation above.
- Mouse aiming still twists at the mech's own rate.
- **Turning toward the aim point** (issue #57, `[aim] gyro_carry=1`, the
  default). When the legs turn the way the aim point lies from the torso
  (aim point left of the torso, legs turning left), that part of the legs'
  turn is not taken off: it carries the torso toward the aim point, so the
  torso closes on it at legs + twist rate, the top speed it has with Gyro
  Aim off. The carried amount is capped at the remaining gap
  (`aim point − yaw`, wrapped for a full-turn torso), so the torso never
  passes the aim point; once on it, the torso holds its world direction
  again. The aim point itself still holds its world direction. Legs turning
  away from the aim point are cancelled in full as before. Yaw only;
  `gyro_carry=0` restores the full cancel. The `gyro:` trace logs `gap=` and
  `carry=`.

A first version used a counter-rotation *command* instead. That is capped at
the mech's twist rate, so on a held turn (legs turning faster than the torso
can twist) the aim slid. Only light taps on A/D held.

**Fairness.** The torso's world direction is held at the legs' full turn
rate, which can exceed the mech's own twist rate. Turning and aiming add up:
the aim can sweep faster than without Gyro Aim. That is why it is a visible
gameplay option, not an install-time choice. Multiplayer behavior (the
twist angle is set on the player's own mech) is untested.

Verified (Instant Action, holding the turn keys, a mech with an 80° limit):

- A held for 1.5 s turned the legs about 80° in 1.2 s (faster than this
  mech's twist rate). The world aim stayed at −2.2757 rad, unchanged to the
  last digit, until the torso reached the limit; from there it was carried.
- D held for 4 s: the aim held until the opposite limit, then the torso was
  carried.
- Auto-centering afterwards brought the legs back while the aim held
  exactly.
- Switched Off in the menu: saved as `gyro=0`, and the aim turned with the
  legs as in the stock game.

Verified with the prediction (2026-11-17, Instant Action, Eaton - Merc
Alley, Archer, about 24 fps), measuring the torso's world direction in each
drawn frame:

- A and D held 0.8 s, and 150 ms taps: the drawn aim did not change at all
  (0.00000 rad spread). Only the first turn after the mission starts, before
  the rate is learned, showed one 0.008 rad step on its first frame.
- A held 2.5 s: the aim held exactly until the twist limit, then was carried
  with the legs at their turn rate, with no jitter.
- After a mouse flick the yaw command settled to exactly 0 (it stayed at a
  tiny non-zero value before the issue #32 fix).

Applies only with the mouse on and Mouse X Axis = Torso (the MW5 layout sets
both). Otherwise, or with `track_pointer=0`, the stock code runs unchanged.

**Marker** (`[aim] marker=1`, default with `track_pointer`). In aim mode the
`ddraw.dll` proxy always draws a small green circle with a dark outline at
the aim point, also when the reticle is on it. It is drawn on the
finished mission frame just before present, using `IDirectDrawSurface7::Blt`
colour fills, and scaled with the frame height. The aim offset comes from
the dinput proxy's export `Mw4AimMarker`. The angle-to-pixel scale was
measured from frames a known twist apart, because GameOS transforms vertices
itself and Direct3D's projection is unused: `x = w/2 × 2.02 × tan(yaw)`,
`y = h/2 × 2.32 × tan(pitch)` (about 53° horizontal field of view; the zoom
view is a separate inset).

While the torso is still turning toward the aim point, a **green line** runs
from the reticle (the view centre) to the circle's edge (issue #23). It is
drawn with one GDI `LineTo` on the frame's DC, a dark pen first and the green
pen on top, and is hidden once the circle is within 1.5 radii of the reticle.

Verified in Tharkad - Checkmate (fresh extraction, `track_pointer=1`):

| Test | Result |
|---|---|
| 300 counts instant / over 300 ms | both end at −0.3480 rad, no overshoot |
| −300 counts over 1 s / over 100 ms | both end at 0.0000 |
| 3 s idle | no drift |
| 3000 counts left | aim point stops at +1.3963 (the limit); 1200 back lands at 0.0043 |
| pitch, 2000 counts | stops at −0.5236 (the limit) |
| 20° flick | compass 4° → 23°; marker shown while turning |

Twist limits (issue #37, 2026-11-20, Instant Action, Eaton - Merc Alley):

| Test | Result |
|---|---|
| Vulture, stock torso keys (before the fix) | the torso turns all the way round, yaw wrapping at ±π; the torso data reads 6.2832 / 0.8727, `mech+0x76C` 1.3963 |
| Vulture, 30000 counts left | the torso turned left past ±π and stopped on the aim point 4.65 rad (266°) from the start; the aim point led by at most π − 0.05 |
| Vulture, 1500 counts right | turned right across −π, stopped on target (+2.91) |
| Vulture, pitch | stops at −0.8727 (50°; was 30°) |
| Vulture, Gyro Aim, A held 7 s | the legs turned more than a full circle; the torso's world direction held at −2.2857 throughout |
| Hunchback, 30000 counts left / pitch | stops at +2.0944 (120°; was 80°) / −0.8727 |

### Default camouflage for new pilots (`[mechlab] default_camo`; issue #19)

Every 'Mech a pilot gets takes that pilot's own skin setting. That covers
the campaign's starting 'Mechs, purchases and salvage. The setting is
MekTek's per-pilot default, Options > Multiplayer > Skin.

- **The bug:** a pilot created in the Roster starts from MekTek's template
  profile with skin '7', "7-Ops - Pink". So every 'Mech of a new unit came out
  pink, although the Multiplayer screen's own default is "None".
- **Skin codes:** a code is the first character of MekTek's camouflage name
  in MechLab (`chassis.script` hard-codes the names): '7' is Pink and '_' is
  None. The 'Mech keeps it as one byte at `+0x278`.
- **Why a detour:** the pilot's skin (`[[player]+0x44 ^ K]+0x24 → +0x30`)
  is loaded only with its campaign, in the same step that creates the
  starting 'Mechs, so it cannot be set earlier. Setting it at the pilot's
  first selection hit an unloaded object, and setting it later came after the
  'Mechs already existed.
- **The detours:** the two places that copy the skin into a new 'Mech
  (`0x00625E36` / `0x00625964`: `mov al,[ecx+30h]; lea ecx,[esi+2Ch]`) are
  detoured with register-preserving stubs. For a pilot just created in the
  Roster (marked on its first selection, together with its controls), the
  first time one of its 'Mechs is created, the pilot's skin is set to
  `default_camo` (default None) right before it is read.
- **Scope:** from then on that pilot's 'Mechs and its saved setting use it,
  and the player can still change it on Options > Multiplayer. Selecting a
  different pilot first cancels it. Existing pilots are never touched.
- **Verified:** a new pilot's campaign MechLab showed its starting Flea as
  **None** with stock paint (the log showed the skin switched from '7' to
  '_'). Without the fix the same Flea showed "7-Ops - Pink".

**Salvage (issue #29).** Salvaged 'Mechs are created by the mission
scripts' `addmechinstancesalvage` / `...damaged` / `...crippled` (ABL
natives `0x0057BD50` / `0x0057CAB0` / `0x0057CBB0`, registered at
`0x0066A61F`...), which all create the 'Mech with `0x00625B90`, so they pass
through the hooked copy at `0x00625E36`; nothing writes the skin byte
afterwards. They came out pink because the pilot's skin reads as the
template's '7' again after a mission, while the choice was applied only once
(at the pilot's first new 'Mech; purchases in the same session still had
it). Now, for a pilot with a recorded choice (`[camo]`, from Join Regiment
or Update), every new 'Mech whose skin would be '7' gets that choice. Any
other skin (for example one picked on Options > Multiplayer > Skin) is left
alone, and existing 'Mechs keep their paint. Salvage is random, so this was
verified by reading the code path, not by a scripted test.

**Choosing it in Join Regiment.** Roster > New > Join Regiment gets a
**Camouflage** list below Difficulty.

- **How it is added:** `JoinRegimentModal.script` is rewritten in memory
  like the Options tabs; it fits with 58 bytes spare. The list uses the
  dialog's own droplist style and MekTek's 52 MechLab names, and starts at
  `default_camo` (None).
- **Layout:** OK and Cancel move down 25 pixels to make room, still inside
  the frame. The list is hidden when the dialog renames a pilot (Update).
- **On OK:** the script passes the choice to the hook (option id 204,
  `ShellSetOptionValue`) just before `ShellCreateNewPilot`, and that pilot's
  'Mechs get it as above.
- **Verified:** with "1-Ops - Red" picked, the new pilot's starting Flea
  was red and its MechLab showed "1-Ops - Red".

**Across restarts, and Update.** The pending setup is kept per pilot in
`mw4hook-pilots.ini` next to the game, so it survives quitting between
creating a profile and starting it. Uninstall deletes the file. Its
sections:

| Section | Meaning |
|---|---|
| `[new_controls]` | Layout still to apply |
| `[camo_pending]` | Camouflage code to apply at the pilot's next new 'Mech |
| `[camo]` | The pilot's chosen camouflage |

Each pilot selection (`ShellSelectPilot`) arms that pilot's entries, and an
entry is removed once applied.

The Camouflage list also shows in Roster > **Update**. It opens at the
pilot's recorded choice (option 205; None if there is none). A change
becomes the pilot's default for 'Mechs it gets from then on, and existing
'Mechs keep their paint. Leaving the list alone changes nothing, and
renaming a pilot carries its records over.

Verified:

- A Wolf's Dragoons pilot was created with "1-Ops - Red" and the game quit
  before starting. After a restart, its starting Cougar was red. The earlier
  in-memory version lost this on restart, which is how Dragoons came out
  pink in play testing.
- Update on that pilot opened at "1-Ops - Red". Changing it to
  "2-Ops - Gold" queued Gold for its next new 'Mech.

### Full company in campaign missions (`[campaign] full_company=1`; issue #21)

Opt-in (an installer checkbox, off by default, experimental). Campaign
missions that allow lancemates allow the full company of **7** (8 'Mechs with
the player): the pre-mission screen opens the **Secondary Lance** column and
those lancemates drop at the mission's `SecondaryLanceStart` drop zone. Every
campaign mission already has that drop zone; MekTek's own campaign uses it
for its two-lance missions. Solo missions stay solo. The following limits
include the player. Full company affects only the campaign.

| Mission | Mission ID | Campaign off | Campaign on | Instant Action Mission Play |
|---|---:|---:|---:|---:|
| Tharkad - Checkmate | 31352 | 4 | 4 | 8 |
| Hesperus 2 - Escort | 31334 | 4 | 4 | 8 |
| New Avalon - Spaceport | 20612 | 4 | 4 | 8 |
| New Avalon - Hacker Run | 20613 | 4 | 8 | 8 |

Each campaign mission has a record built from the campaign definition's
`NumLancemates` key (compiled at 3.1c `0x0059AEB6`); the count is at
`record+0x40`. Everything that limits a mission's lance reads it there:

- Shell command 30, `ShellCampaignGetMissionRegionData` (`0x00514CF0`),
  argument 7: the number of lancemate slots the pre-mission screen builds;
- the lance tonnage (`0x00626A70`): slots 0-3 are the first lance, 4-7 the
  second, walked up to `NumLancemates`; with the stock 3 the second lance
  never counts;
- the launch.

All of them get the record from one lookup, `CampaignMissionById`
(`0x0059A960`: walk the campaign's mission list for `record+0x38 == id`). The
hook detours its first 7 bytes (`mov ecx,[ecx+10h]; mov edx,[esp+4]`),
lets it run, and raises a count of 1-6 to 7 for eligible missions only
with Full company enabled. Hacker Run follows that setting (owner decision
2026-12-27). The lookup hook stays installed with either setting so the
campaign can restore one lance after a player turns Full company off.
All four faction definitions in stock 3.1c `props.mw4` specify three
lancemates for those IDs. Skipping expansion alone still left the secondary
lance available on an existing Spaceport campaign (2026-12-27).

The existing shell callback marks the duration of command 30 on its
thread. During that call the lookup reduces counts of 4-7 to 3 in memory
for Checkmate, Escort and Spaceport, and for Hacker Run when Full company
is off. The callback also
applies the mission limits above to cached slot counts returned to
`CampaignScreen.script` in argument 7. The script copies that value to
`selectedMissionPilotCount`, which `preMission.script` uses to build the
roster. Title-only calls share a dummy variable across outputs and skip
the output adjustment. Mission Play sets seven in its own records and
doesn't use the campaign region request. No save or archive is edited.

The game's own rules still apply: the Secondary Lance needs a lance commander
(a pilot who can lead; launch error 3307 otherwise), and the lancemates come
from the company's roster, so the extra lance needs hired pilots and 'Mechs.
Missions are not rebalanced for the extra 'Mechs.

Verified (2026-11-17) on an existing campaign save, Eaton - Merc Alley (stock
`NumLancemates` 3): the log shows `campaign: mission 31323 lancemates 3 -> 7`,
the Secondary Lance column accepts a commander, and in the mission the HUD's
lance roster lists the secondary lancemate under the divider (Rufus, Shredder
| Hannibal).

### Full-strength Solaris opponents (issue #39)

The optional installer checkbox sets `[campaign] solaris_full_strength=1`
in `mw4hook.ini`. The default is 0. In the Light and Medium matches of
the Coliseum, Factory and Jungle, the mission script destroys four fuel
tanks beside the waiting opponents. In Coliseum Light this happens at
lines 152–155 of `Colsm01_Light.abl`. The next line starts timer 10,
which `enemies.abl` waits for before teleporting the active round's
opponents into the arena. Campaign and Mission Play use the same scripts.

On 3.1c the existing archive member hook at `0x00419150` checks the six
main ABL paths in `RESOURCE\MISSIONS\{colsm,fact,jungle}0{1,2}.mw4`.
In the decompressed buffer it requires the four consecutive calls
`Destroy(ebu_boom1);` through `Destroy(ebu_boom4);` followed by
`StartTimer(10);`. It replaces the first two characters of each call
with `//`, leaving the timer, line numbers and buffer length intact.
The log entry `script: Solaris ... skipped 4 opening blasts` identifies
the mission. No health values, saves or archives are edited.

Offline check on a fresh 3.1c extraction (2026-12-19) ran the compiled
rewrite on 50 scripts across all 16 Solaris missions. Only the six
expected scripts changed, eight bytes each. The CLI checks covered the
default, enabling, updating, disabling and uninstall (1,716/1,716 files
matched). In-game damage and timing still need play verification.

### Instant Action Mission Play and drop positions

All 55 Mission Play scenarios allow the player plus seven lancemates,
regardless of `[campaign] full_company`. Wave and Basic Training use
separate definitions that the hook leaves alone.

On `MW4Mercs.exe` 51.03.01.0030 (SHA-256
`72bbb1ba3e5e5e7dc7607ca403f3d9aca301d0b16814a6b577bda7ec5c922b41`),
the existing `#VBD` member hook at `0x00419150` reads the private buffer
for `campaigns\instantaction.campaign` in `props.mw4`. It checks the 51
paths, the 180-byte records and the tail before changing the list. With
`[instant_action] all_missions=1` (default, #88), it appends Checkmate,
Wolf Trial, Griffon Base and Grand Championship. The DWORD at record
offset 8 is `NumLancemates`. The hook remembers which rows had zero and
sets every count to seven. Turning off the four extra scenarios keeps the
original 51 rows with seven slots each.

`DropZoneNextPosition` at `0x004E61F0` (six bytes `81 EC A0 00 00 00`)
cycles the marker list at `zone+0x174`. The detour only adjusts calls
from the lancemate spawn site at `0x00533520`, matched by return address.
The existing shell callback at `0x00506770` clears placement on mission
type selection (54) and results (88). At launch only Mission Play resubmits
the selected mission row (71). Campaign region selection (30) enables the
empty-zone fallback only with the campaign option on.

- An empty `SecondaryLanceStart` returns the zone's own location, which
  can be far away. Use the first lance's positions shifted 40 m sideways,
  increasing the distance after each pass through the positions.
- The 21 originally solo maps may have only one start marker. Wolf Trial
  returned the same spot three times. Place the seven lancemates around
  the first returned position on a 30 m grid, leaving the centre free.
  These offsets do not check for obstacles.

Verified on fresh 3.1c extractions (2026-12-18). With the campaign option
on, Fooby's Checkmate save showed a disabled Secondary Lance and launched
with three lancemates. With the option off, Mission Play launched Wolf
Trial, Coliseum - Light and Checkmate with seven distinct lancemate
positions each. The Solaris HUD listed seven Archers. An offline check of
the transformed list found seven slots on all 55 rows and on all 51 with
the extension disabled.

### Vanilla campaign pilots (`[campaign] vanilla=1`; issue #48)

Roster > New (Join Regiment) has a **Vanilla Campaign** checkbox right of the
Camouflage list, off by default. A pilot created with it ticked gets a
campaign whose **Free Market** sells only the 'Mechs and weapons of the
original 2002 game. Instant Action has no market and is unchanged; pilots
created without the box, and every pilot made before the patch, are stock.
The box is not offered in Roster > Update: the choice is made once, at
creation. `[campaign] vanilla=0` removes the box and the filter.

The Command Center shows **Vanilla Campaign** below Sponsor Regiment when
the selected pilot has the filter enabled. Standard campaigns leave that
line blank. The hook rewrites `mercsshellscripts\CommandCenter.script` in
memory. The company panel reads the market's option 210 during initialization
and draws the label below the regiment in the same gold as the company
name and MRBC Rating.

The pilot's choice lives in `mw4hook-pilots.ini` beside the executable.
Keep that file with any backup of `RESOURCE\Pilots`. Restoring the saves
alone loses the choice. An in-place patch update keeps the file, while
uninstall removes it. Restoring the matching file with the game closed
reinstates the filter the next time the pilot is selected.

What counts as original (spec in the issue): the 44 'Mechs of the retail
game and its two 'Mech Paks, and Microsoft's 71 weapons. MekTek numbers them
first in `mercsshellscripts\MechLabHeaders_MERCS.h`, so the market's item ids
give the answer directly:

| Item ids (market chits) | Kind | Vanilla |
|---|---|---|
| 0-16, 26-27 | lasers, PPC, ER PPC; Flamer, Clan Flamer | kept |
| 17-25, 28-50 | MekTek energy and missile weapons (Light PPC, ATM, ...) | removed |
| 51-78 | LRM 5 ... Artillery Beacon | kept |
| 79-99, 125 | MekTek ballistic and battle armor weapons | removed |
| 100-123 | AC/5 ... Long Tom | kept |
| 131-149 | equipment (jump jets, AMS, heat sinks, ...): all original | kept |
| 150 + 0-43 | 'Mechs `M_ArcticWolf` ... `M_Zeus` (with the 'Mech Paks) | kept |
| 150 + 44-127 | MekTek 'Mechs, battle armor, infantry | removed |
| 450 and up | personnel | kept |

**Where.** `mechbay\FreeMarket.script` (in `props.mw4`) fills each list page
with one `$$FM_CallbackHandler$$` call (`inventoryPageCallback`: market or
player, 'Mechs by class, weapons by type, personnel) into `ids[]` and five
parallel arrays, then builds the rows; a purchase takes the item id from the
row (`MarketMultiColumnListbox.script`, `column[0]`). The archive member hook
(`shellscript.cpp`, `InjectVanillaMarket`) inserts a block right after that
call: for the **market** list (`id == MARKET_INVENTORY_LIST_ID`, not the
player's inventory) it asks the hook whether the selected pilot is a vanilla
pilot (`ShellGetOptionValue` 210) and, if so, compacts the arrays to the
allowed ids and lowers `nOfItems`. Hidden items have no row, so they cannot
be bought. The page then reports both counts (`ShellSetOptionValue` 211) for
the log: `vanilla: free market page 7 items -> 6 (original-game only)`.

**The checkbox.** `JoinRegimentModal.script` gets the stock `s_checkbox`
(`checkbox_15x15_4state.tga`, which toggles itself and draws its label) at
490,398. OK passes its state just before `ShellCreateNewPilot`
(`ShellSetOptionValue` 209; state 2 = ticked); after the pilot is created
the hook records it in `mw4hook-pilots.ini`, `[vanilla] <pilot>=1` (written
as 0, i.e. removed, for a pilot created without it, so a deleted pilot's
name does not pass its flag on). Selecting a pilot (`ShellSelectPilot`)
loads its flag; a rename moves it. The Camouflage list (issue #19) had left
99 bytes of room in that script, so its rewrite now also drops the spaces
next to `=` and `,` and inside `( )` outside strings (`Compact(..., tight)`),
which leaves 268 bytes after the checkbox.

**Pilot identity across updates (2026-12-26).** Setup updates keep
`mw4hook-pilots.ini`. A pilot could still appear to lose Vanilla after a
restart. On 3.1c the create, select and rename callbacks (18, 19 and 21)
pass the address of a string pointer for each name. The hook sometimes
read the address bytes themselves as a short name. In one session the
second selection used `C8 87 EF 34` as the key and loaded Standard even
though the correct pilot still had `vanilla=1`. The hook now follows the
pointer and copies the names before calling the shell. This also keeps
camouflage and control settings tied to the same pilot.

An isolated x86 check reproduced the lookup with address `0x34EF87C8`,
then verified Vanilla → Standard → Vanilla across two pilots with a
roster refresh. Only the patch's `dinput.dll` and its install record
changed in the existing 3.3.3 install. All 93 pilot files and the pilot
settings file stayed byte-identical. The core manifest matched 32/32
before and after. The game was not launched.

Not covered (owner, 2026-11-27): campaign salvage never contains MekTek's
items, so the market is the only list filtered; 'Mechs and weapons a pilot
already owns are kept; lancemates' 'Mechs are mission-supplied.

Verified (2026-11-29, fresh extraction, `mw4patch.exe install`): a new Kell
Hounds pilot with the box ticked logs `#209 2` and `vanilla: new pilot
'vanilla': vanilla campaign`; its Free Market lists 6 'Mechs (Chimera, Flea,
Hellspawn, Osiris, Raven, Wolfhound) and 31 weapons, where a pilot created
without the box sees 7 'Mechs including MekTek's **Dasher** and 32 weapons.
After quitting and restarting the game the vanilla pilot's market is still
filtered, and Roster > Update shows no checkbox. Regression scenario VAN-1
(`docs/REGRESSION.md`).

Verified on 2026-12-19 with a saved campaign restored into a fresh 3.1c
extraction. The Command Center showed the label only with Vanilla enabled.
The market kept 18 of 31 chassis, 62 of 70 weapons and all 15 personnel.
The same campaign in standard mode showed no label and no filtering.

### Selected resolution

The Resolution dropdown is filled by `ShellGetSupportedResolutions` from a
29-entry `(width, height)` table (`0x0081DCC0`). The game's own index-to-size
map used at mission start (`0x0052C9D6`) disagrees with that table for some
entries (index 2 shows 960x600 but applies 800x600; index 20 applies nothing),
so the hook keeps the selected size itself, applies it to mission requests,
keeps the game's copy (`0x0081B9EC/F0`) in sync, and writes `screenwidth` /
`screenheight` after the game's own save.

3.1c's `ShellSetOptionValue(MWO_SCREENRESOLUTION)` falls through into the
`MWO_USEEXTENDEDVISIBILITY` case and overwrites that option with the
resolution index. The hook preserves Use Extended Visibility across the call.

### Leaving the MechLab

A queued GUI message can still need `$$ML_CallbackHandler$$` after
`ShellClearMechLabScreen` (command 3) unregisters it. The failure was
reported at `MechBay_main.script` line 649. With the shell callback and
archive hooks active, the requesting thread now runs cleanup when it loads
a destination screen (Free Market, Command Center, Main Menu, Instant
Action, Multiplayer, pre-mission or Solaris pre-mission), or before
another MechLab initialization (2 or 12). Helper scripts cannot trigger
cleanup. Without the archive hook or a unique cleanup signature, the
original callback runs immediately.

The target is `MW4Mercs.exe` 51.03.01.0030, SHA-256
`72bbb1ba3e5e5e7dc7607ca403f3d9aca301d0b16814a6b577bda7ec5c922b41`.
The three signatures below each matched once in the saved diagnostic
memory image. Addresses identify the observed sites only.

| Function | Observed VA | Original bytes / pattern | Behavior |
|---|---|---|---|
| MechLab cleanup | `0x00508370` | `8B 0D ?? ?? ?? ?? 85 C9 0F 84 9C 00 00 00 A1 ?? ?? ?? ?? 8B 15 ?? ?? ?? ?? 53 56 8B 00 33 C2 8B 50 14 8B F2` | Called through the matched address, bytes unchanged |
| Script unregister A | `0x006C31A0` | `55 8B EC 81 EC 00 01 00 00 53 56 57 83 C9 FF BF ?? ?? ?? ?? 33 C0 F2 AE F7 D1 2B F9 8D 95 00 FF FF FF 8B C1 8B F7` | Diagnostic jump, trampoline replays 9 bytes |
| Script unregister B | `0x006C3000` | `81 EC 00 01 00 00 83 C9 FF 33 C0 8D 54 24 00 53 55 56 57 BF ?? ?? ?? ?? F2 AE F7 D1 2B F9 8B C1 8B F7 C1 E9 02 8B FA` | Diagnostic jump, trampoline replays 6 bytes |

`[debug] script_diag=1` enables the unregister detours and logs parser
state, registrations and callback locations. It defaults off. The earlier
diagnostic log showed 20 Free Market and five Command Center transitions
with one cleanup each. The narrower screen filter still needs in-game
verification.

### MechLab text bounds (`[mechlab] text_bounds=1`, #189)

On 3.1c (`51.03.01.0030`, executable SHA-256
`72bbb1ba3e5e5e7dc7607ca403f3d9aca301d0b16814a6b577bda7ec5c922b41`),
the existing member fetch hook edits the decompressed private copy of
`mercsshellscripts\mechbay\MechBay_main.script` in memory.
`RESOURCE\core.mw4` (SHA-256
`cf6ab4813c23b9883fc4db5dd6f32119ed8f40022ba9a1103ef885e62f267758`)
stays intact. No new executable patch site is involved.

The original tonnage numbers start at y=28+15. Their 8-point MicroStyle
digits extend beyond y=50. The offset changes from 15 to 11. The About
fallback text and cost at x=182 and 400 move from y=534 to 542 to clear
the upper frame. The three Chassis rows now use offsets 16, 32 and 48
instead of 12, 30 and 48. Labels, values and hover regions stay paired.
The five lines must each match once before any edit is applied.

All 128 entries in `MechDescriptions.script` join a localized chassis name
and a description with a newline. In About, the name at x=182 uses the
same `descfont` as Per Cycle Cost and the description. Gold `0xffFFCD62`
distinguishes it from the green text. Its right margin ends at 398 before
the cost column begins at 400. Class, its value, the name and the cost
share the first row at y=542. Both stat columns use a 12-pixel pitch,
keeping Tech at y=578. The six changed stat positions must each match
once. The script wraps the description at word boundaries within
454 pixels. Up to three lines start at y=554 with 12 pixels between lines.
Four lines start at y=553 with 10 pixels between lines so the last line
clears the bottom border. A missing separator leaves the original text
together. Only the adjacent `chassis_description` and `chassis_info`
sections are compacted. If the anchors differ or the edit does not fit,
the position fixes still apply. ComStar and Free Market use the original
strings. Set `text_bounds=0` to restore the original positions and style.

Offline checks (2026-12-21) against the original 87,088-byte script
preserved its length and verified the fallback with a missing section.
A fresh 3.1c extraction at 1600×1200 in Instant Action showed Catapult
and Battlemaster IIC with separate gold headings, a clear cost column
and all two and four lines of their respective descriptions visible.
Close returned to Instant Action. Campaign still needs a visual check.

The 2026-12-22 alignment update replaces the separate bold title style.
The original Class value started at y=536, within the panel's upper
shading. The previous title at y=544 sat below the cost at y=540.
Focused 1920×1200 checks on a fresh extraction showed the first ink at
the same screen row for Class, its value, the name and the cycle cost on
Atlas, Battlemaster IIC and Catapult. The regular font displays literal
underscores in some MekTek names, including `Battlemaster_IIC`.

### MechLab preview rotation (`[mechlab] rotation_seconds=10`)

The preview makes one revolution every ten seconds by default. The game
adds 0.02 radians on each update, which makes the model spin faster when
the menu frame rate rises. The hook advances the current yaw by one turn
times the elapsed fraction of the configured period. It skips gaps longer
than half a second to avoid a jump when returning to the bay. Set
`rotation_seconds=0` before launch to restore the original per-update step.

On `MW4Mercs.exe` 51.03.01.0030 (SHA-256
`72bbb1ba3e5e5e7dc7607ca403f3d9aca301d0b16814a6b577bda7ec5c922b41`),
the MechLab update at `0x00615E30` extracts the angles from the model's
transform, advances yaw and normalizes the angles. `display.cpp` requires
the unique `mechlab_preview_yaw` pattern including the normalization and
matrix construction calls. At `0x00615E8F` it replaces only
`D9 44 24 0C D8 05 D8 67 78 00` with
`8D 4C 24 0C E8 <rel32 to PreviewYaw> 90` in memory. The original
`fstp` stores the result. The shared constant, mission controls and
frame rate are unchanged.

On 2026-12-19, a fresh 3.1c install in Instant Action → MechLab measured
10.00 seconds per turn in both 1024×768 windowed mode (520 updates per
second) and 2256×1504 borderless mode (258 updates per second). The
measurements used the model's yaw over 20 and 13 seconds respectively.
Frames captured about 0.2 seconds apart showed the first matching
orientation after 9.96 seconds.

### MechLab weight-class filter (`[mechlab] class_filter=1`; issue #28)

The MechLab's Chassis tab gets a **Class** droplist beside the chassis list,
laid out like a form row: "Type:" over the list (now two thirds of the row)
and "Class:" over the droplist (the last third): All / Light / Medium /
Heavy / Assault / Elemental. **Elemental** holds everything whose name starts
with `-` (battle armour: -Elemental, -Golem, ...) or `~` (Clan and IS
infantry) and is listed last, as the least likely choice. The droplist only
offers the classes present in the list, so in the campaign it shows just
the classes of the company's 'Mechs. It narrows the chassis list -
in Instant Action and multiplayer the **Type** list (one row per chassis,
about 130 with MekTek's 'Mech paks, alphabetical, 17 rows at a time and no
mouse wheel), in the campaign the list of the company's 'Mechs. The choice is
kept for the session (hook option 206). Choosing a class loads that class's
first 'Mech, as picking it in the list would ("All" keeps the current one);
picking from a filtered list loads the 'Mech exactly as before.

The list is `cm_mechlistbox` (`cm_listboxes.script`). The rest of the
MechLab works with the widget's row numbers (`nSelected`, `list_item[]`) in
about 40 places, so the filter is inside the widget rather than in
`chassis.script`:

- The widget keeps a list of visible rows, `vis[0..vis_count)`, built in
  `GUI_INIT`. Scrolling, the thumb, the keys, the highlight and the drawing
  use `vis_count` and `vis[row]` (every `list_size` use in the widget except
  its declaration is renamed `vis_count`); a pick sets `nSelected =
  vis[lit]`, the original row.
- With `filter_class < 0` - the default, and always in the other screens that
  use the widget (pre-mission, Command Center, campaign screen) - `vis` is
  the identity and every handler starts with `vis_count = list_size`, so the
  widget behaves exactly as stock.
- A row starting with `-` or `~` is class 4 (Elemental). Otherwise its
  class: the row name and the chassis names (string 4500 + id of
  `ScriptStrings_MERCS.dll`) are compared without spaces, `_` and `-` (the
  list writes "Black Heart" and "-Elemental" where the strings say
  "Blackheart" and "Elemental"; `equal$` ignores case), longest prefix first,
  and the class is MekTek's own `mechWeightClassArray[id]` from
  `MechWeight.script` (the MechBay's `mech_info` object,
  `@MechBay_main@mechinfo`). Rows with no match (a 'Mech renamed to
  something else) stay visible in every class. The normalised chassis names
  are built once, the first time a filter is used. With `count_classes`
  set (by `chassis.script`) the widget classifies every row on each
  `GUI_INIT` into `row_class[]` and `class_present[0..4]`, from which the
  droplist is built.
- `chassis.script`: the list's `itemWidth` goes from 269 to 170 and the
  droplist (75 + 16 wide, label "Class:") is added at x 216 on the list's
  row (y 135, `boxy + 55` in the campaign), after the Camouflage list. Its
  handler stores the choice (`ShellSetOptionValue` 206), sets
  `filter_class`, re-initialises the list and, for a class, mails the list
  -77: the widget then picks its first visible row through its own pick path
  (it mails the MechLab as a click does), so the 'Mech loads normally. The
  droplist is hidden and shown with the rest of the tab (added next to the
  list in the tab's `GUI_DEACTIVATE` / `GUI_ACTIVATE`); without that it
  stayed on screen over the Weapons tab.

Both scripts are rewritten in memory when they are decompressed (member
fetch hook); if an anchor is not found the file is left stock.

Verified (2026-11-17), Instant Action MechLab: Light lists the battle armour
and light 'Mechs (Brigand, Commando, Cougar, Flea, ...), Medium (Arctic Wolf,
Assassin II, Black Hawk, Centurion, Chimera, ...), Heavy (Archer, Ares,
Argus, Avatar, Black Heart, ...); picking Avatar from the Heavy list loaded
Avatar (70 t); choosing Assault loaded Annihilator 4CUAC20 (100 t) and the
Type list showed only assault chassis. Campaign MechLab: Light shows
osiris1, wolfhound2 and wolfhound3 and hides chimera4.

### Main Menu badge (`[frontend] badge=1`; issue #24)

The Main Menu shows a two-line badge in the empty recessed plate at the
bottom left of the frame, opposite MekTek's badge: **MODERNIZED** (muted
yellow, the frame's hazard-stripe colour) over **PATCH v1.6.0** (grey). The
version is `tool_version` from the install record (`mw4patch-install.ini`)
next to the game, so it always shows the installed release; a development
install without a record shows just "PATCH".

It is added the same way as the Windowed checkbox: when
`mercsshellscripts\MainMenu.script` is decompressed, the member fetch hook
inserts two `s_Text` labels after `initialize(mt_unk_button)` and an
`#include` of `c_Text.script` (where `s_Text` lives; the Main Menu does not
include it, and without it the menu stops on a script error). The labels use
the menus' smallest MicroStyle font, font 55 (`microstyle8bold`), centred in
a 90-pixel box at x 27, y 514 / 526, depth 120 - over the straight part of
the grey plate, clear of its yellow trim (the 10- and 14-pixel fonts ran
into it or were cut off). Depth: higher is in front, and the frame is at
100, so the plate is frame art; at depth 40 the labels were hidden behind it.
The text is part of the 800x600 menu picture, so the menu upscaler scales it
with everything else. `[frontend] badge=0` leaves the Main Menu as it was.

### Windowed checkbox

The Video tab is `mercsshellscripts\OM_Video.script` in `RESOURCE\props.mw4`
(gosScript source compiled at runtime; it is **not** in `core.mw4`).
`shellscript.cpp` wraps the `#VBD` archive member fetch (`0x00419150`). After
the game decompresses that script into its own buffer, the text is rewritten
**in place at the same length**: full-line comments are dropped and alignment
whitespace collapsed (CRLF line endings kept), which frees room for the added
lines; a leading marker comment absorbs the remaining length. Buffer pointers
and size fields are never touched, and `props.mw4` is not modified. If an
anchor is missing or the text would not fit, the script is left as shipped.

The added lines create the checkbox and label, read the state in `GUI_INIT`,
toggle it in `GUI_MAILBOX`, and keep it in step in `GUI_EXECUTE` (so
Alt+Enter updates the box). Like the script's own `dRes`, a `dWin` variable
records the setting when the tab opens, and the Reset button's handler sets it
back next to `dRes`. The rewritten script uses all but 14 bytes of the buffer.

The Resolution dropdown lists the hook's 29 general sizes (issue #38),
not the game's 29-entry table or the retail game's five.
The list opens where it was last scrolled, each arrow click scrolls two rows,
and like every shell button an entry only takes a click after the pointer has
rested on it briefly (normal for this UI; automated tests must hover first). They talk to the hook through the game's own
`ShellGetOptionValue`/`ShellSetOptionValue` with option id 200
(`kMwoWindowed`; the game's ids are 0-34). The hook answers that id before the
game's handler sees it.

### Patch sites (all located by unique byte patterns)

| Site | 3.1c VA | Change |
|---|---|---|
| `gos_SetScreenMode` | `0x0070F8B0` | 9-byte detour |
| `Shell_CallbackHandler` | `0x00506770` | 6-byte detour |
| `#VBD` member fetch | `0x00419150` | 7-byte detour (shell scripts; sharper HUD images and roster names) |
| fullscreen 16-bit (renderer path) | `0x0070FECC` | `0x10` -> `0x20` |
| fullscreen 16-bit (last resort) | `0x007100F0`, `0x007100FA` | `0x10` -> `0x20` |
| `HUDNumberText::GetIndex` | `0x00563A70` | 7-byte detour (1440/2160 use the 1600/2400 text sets) |
| HUD component draws | vtable slot 0 of 25 HUD classes (found by RTTI) | wrapped: 4:3 panel layout (#43) |
| GameOS draw functions | `0x00713E50`, `0x00713E80`, `0x00713EC0`, `0x00713F70`, `0x00744500` | 5/6-byte detours: panel shift, smooth HUD lines (#43); where a movie texture is drawn (#52) |
| HUD image queue / flush | `0x00562260`; call at `0x00561F53` | 7-byte detour; call target replaced (#43) |
| 3D viewport | `0x00488DA0` | 6-byte detour: HUD 3D views keep their 4:3 width (#43) |
| movie `OpenFile` / `SetState` / `GetSampleTimes` | `0x007508B0`, `0x00750700`, `0x00750B40` | 6/7/6-byte detours: movie events (#52) |
| movie object constructor / destructor | `0x00731FC0`, `0x007324B0` | 9-byte detours: a movie's stream, texture and surface (#52) |
| movie draw | call at `0x00731DFB` | call target replaced: where a mode-0 movie is drawn (#52) |
| Direct3D 7 2048 check | `d3dim700.dll`, both `B8 00 08 00 00 39` sites | immediate `0x800` -> `-1` in memory (no system file change) |
| `IDirect3DDevice7::Clear` | ddraw.dll vtable slot 10 | retry failed Clear without stencil / depth |
| `IDirectDraw7::CreateSurface` | ddraw.dll vtable slot 6 | retry failed 32-bit depth request as D24S8/D24X8 |
| `IDirectDrawSurface7::Blt` | ddraw.dll vtable slot 5 | present scaling; window DC off the main monitor; aim marker |
| keyboard drive step | `0x0054F2A0` | 5-byte detour (MW5 throttle, Throttle Decay, aim point) |
| mouse step | `0x0054EDA0` | 5-byte detour (aim point; pass-through when off) |
| new-'Mech skin copy | `0x00625E39`, `0x00625967` | 6-byte detours (a new pilot's default camouflage) |
| campaign mission lookup | `0x0059A960` | 7-byte detour (full company, opt-in) |
| drop zone next position | `0x004E61F0` | 6-byte detour (Mission Play and optional campaign lance placement) |
| `gos_Malloc` current heap | `0x006FAA19` | 11 bytes: a null current heap falls through to the default heap (#47) |
| GameOS error handler | `0x006FF600` | 9-byte detour (logs the error text, #47) |
| ABL routine call | `0x00667D40` | none: a vectored exception handler logs faults inside it (#44) |
| `IDirectSoundBuffer` | vtable slots 4, 9, 11, 12, 13, 15-20 | restore lost buffers, answer as idle (#44) |
| `IDirectSound` | dsound.dll `DirectSoundCreate` (5-byte detour), vtable slots 2, 3, 5, 6 | background audio, lost-device recovery (#26, #46) |

The last three are COM vtable hooks inside the `ddraw.dll` proxy; nothing in
`MW4Mercs.exe` is patched for them.

The globals the hook reads (fullscreen flag `0x0124067C`, bpp `0x01240670`,
device `0x01240674`, resolution table, selected size) are taken from operands
inside those patterns, not hard-coded. None of these sites are in the
resource-loader regions hashed by the multiplayer join handshake.

## Configuration (`mw4hook.ini`)

```ini
[window]
enabled=1     ; window layout (framed / borderless), Alt+Enter
relaunch=1    ; relaunch once if -window is missing
[display]
enabled=1     ; mission size, 32-bit, never exclusive fullscreen
checkbox=1    ; add the Windowed checkbox to Options > Video
clear_fix=1   ; (default, not in the shipped ini) stop the per-frame rebuild
zbuffer_fix=1 ; (default, not in the shipped ini) 24-bit depth instead of 16
depth_fix=1   ; (default, not in the shipped ini) bind the attached depth buffer
resolution_hack=1 ; (default, not in the shipped ini) remove D3D7's 2048 px limit
[controls]
mw5=0         ; faster W/S + DEFAULT applies the MW5 key layout
decay=0       ; Throttle Decay (also Options > Game; written there)
[aim]
track_pointer=0 ; mouse moves an aim point; the torso turns to it and stops
sensitivity=1.0 ; aim point speed (x the game's mouse sensitivity slider)
marker=1        ; small circle at the aim point (always shown in aim mode)
gyro=0          ; Gyro Aim (Options > Game; written there)
gyro_carry=1    ; with Gyro Aim: legs turning toward the aim point carry the torso (#57)
[mechlab]
rotation_seconds=10 ; seconds per preview turn, 0 restores the stock spin
class_filter=1 ; MechLab Class droplist (All/Light/Medium/Heavy/Assault)
default_camo=None ; a new pilot's camouflage (code char, or None; empty = Pink)
[campaign]
full_company=0 ; Enable for 7 lancemates on eligible missions, including Hacker Run.
vanilla=1      ; Roster > New: Vanilla Campaign box (original 'Mechs/weapons in the Free Market)
[instant_action]
all_missions=1 ; add the four missing Mission Play maps (all maps allow 7 lancemates)
[hud]
sharp=1       ; sharper HUD images (2x below 960 px tall, 4x from there)
names=1       ; roster 'Mech names redrawn from the MicroStyle font
aspect=1      ; HUD panels keep their 4:3 shape on wider screens (#43)
smooth=1      ; HUD slanted lines drawn anti-aliased (#43)
[sound]
background=1  ; keep the audio playing when the window is not focused
recover=1     ; (default, not in the shipped ini) survive a lost DirectSound device:
              ; a new DirectSound on the same device, else silent buffers (#46);
              ; lost existing buffers are restored or answered as idle (#44)
[gameos]
heap_fallback=1 ; (default, not in the shipped ini) null current heap -> default heap,
                ; so GameOS' error dialog shows the real error (#47)
[input]
controllers=1   ; (default, not in the shipped ini) open joysticks, gamepads, wheels;
                ; they are listed on their own, so other HID devices cannot hide them
other_devices=0 ; (default, not in the shipped ini) also offer other HID devices (stock);
                ; the game then walks every HID device, as the stock game did
[frontend]
stretch=1     ; scale the picture into the window
badge=1       ; Main Menu "MODERNIZED / PATCH vX.Y.Z" badge (bottom left)
native_res=1  ; D3D11 only, render the shell at up to 3x resolution (#76, #172)
[log]
enabled=1     ; mw4hook-<pid>.log and mw4hook-ddraw-<pid>.log in mw4hook-logs\
```

The logs are in `mw4hook-logs\` in the game folder (owner, 2026-12-09).
When the game starts, the dinput hook moves any logs older builds left in
the game folder there and keeps the last three sessions: a session is a
process that ran the game (it has a ddraw log; the short process that only
relaunches with `-window` does not count); logs of processes older than the
third newest session (and its relaunch, up to a minute before it) are
deleted.

`mw4hook-ddraw-<pid>.log` records the present rate every 5 seconds
(`present: N fps, blit avg/max, longest gap`), failed Clears and depth-buffer
creation; useful in player bug reports.

Development only (not shipped):

```ini
[debug]
automation=1  ; in-process test driver + frame capture (see below)
dump_image=1  ; write the unpacked image to mw4hook-image-<pid>.bin
sound_lost=N  ; GameOS' DirectSound loses every buffer from the Nth on (#46)
sound_lost_all=1 ; with sound_lost: its replacement too (silent buffers);
                 ; with sound_lost_play: Restore fails too
sound_lost_play=S ; every existing buffer is lost S s after start (-1: with abl_crash) (#44)
abl_crash=S   ; damage the ABL frame's return address after S s: the #44 crash
d3d_trace=1   ; log render states, draw categories, texture checksums (ddraw_proxy.cpp)
d3d_census=1  ; count every DirectDraw/Direct3D 7 call by caller and phase (#70,
              ; docs/D3D11.md); tools/Invoke-Mw4D3DCensus.ps1 runs it
```

## Build and install

```powershell
pwsh ./src/hook/build.ps1        # artifacts/hook/dinput.dll, ddraw.dll, mw4hook.ini
pwsh ./src/patcher/build.ps1     # artifacts/mw4patch.exe (embeds the above)
pwsh ./tools/Reset-Mw4TestInstall.ps1 -Force   # 7-Zip, or Windows' tar.exe
.\artifacts\mw4patch.exe install "MekTek\Mechwarrior Mercenaries - Mektek Mekpak" --yes
```

## Testing without touching the desktop

AntiHack denies external `PROCESS_VM_READ`, and driving the real cursor or
capturing the screen interferes with whoever is using the machine. With
`[debug] automation=1` the hook drives the game from inside the process:

- a virtual cursor replaces `GetCursorPos`/`SetCursorPos`,
- clicks/keys are posted as window messages (the game keeps mouse buttons in
  its key bitmap, filled by the window procedure) and injected into the
  DirectInput state; `altenter` posts Alt+Enter,
- the app-active flags are held on so input is processed while unfocused,
- `shot` saves the presented frame (after scaling) from the ddraw proxy.

```powershell
pwsh ./tools/Send-Mw4Automation.ps1 -Install $install -ShotDir out `
    -Command 'activate','smove 387 303','click','wait 3000','shot options.bmp'
```

`smove` takes coordinates in the scaled picture (800x600 in menus).
`key <vk> <ms> <n>` presses a key n times (droplists take Up/Down/Enter, so
a row can be picked exactly: Up to the top, Down n, Enter).

With automation on the hook also logs what a test needs to check (all of
it off without `[debug] automation=1`; used by `tools/Test-Mw4Regression.ps1`,
`docs/REGRESSION.md`):

| Log line | Meaning |
|---|---|
| `script: load <name>.script` | a shell screen script was loaded (screen checkpoints) |
| `shell: <cmd> -><result> <args>` | selected shell calls: 1 Instant Action screen, 5 player 'Mech, 7 time, 18/19 pilot create/select, 49 set option, 54 action type, 55/56 lancemate skill/'Mech, 71 map, 74 difficulty, 88 mission result (mission, pilot, deaths, kills, result > 0 = success, type, difficulty) |
| `shell: 4 row <n> '<name>'`, `shell: 114 row ...` | the Instant Action 'Mech droplists (player, lancemates), row by row |
| `mechlab: filter <class>, <n> rows`, `mechlab: row '<name>' class <c>` | the MechLab chassis list's visible rows after a Class choice (the list script reports them through option 207/208, which the hook consumes) |
| `controls: t=... throttle ... keys ..` | throttle changes |
| `aim: t=... heading=... world=... gyro=.. cmd0=..` | aim point, torso, legs heading, world aim; `cmd0=1` means the yaw command is exactly 0 (no torso twist sound, issue #32) |
| `gyro: ... drawn_world=...` | Gyro Aim: the torso's world direction in each drawn frame |
`click <ms>` holds the button that long (default 150; list arrows auto-repeat
while held, `click 40` scrolls one step). `movewin x y` moves the window.
With automation on, every shell script the game loads is also saved to
`mw4hook-scripts\` in the game folder (as shipped, before any rewrite).
`setwindowed 0|1` calls the same backend as the checkbox.
`tools/Invoke-Mw4Ui.ps1` reports the window size and style in physical pixels.

## Evidence (fresh `MekTek.rar` extraction via tar.exe, patched with `mw4patch.exe`)

- Intro movies fill the 1024x768 window, centered (were off-center/cropped).
- Main menu and MechLab: original layout, MechLab mech centered in the bay
  (was cut off), cursor on the hovered item.
- `windowed=false` at launch: borderless 2560x1440 window, no display mode
  change, menu pillarboxed 4:3, cursor on target.
- Borderless: MechLab and an Instant Action mission stay borderless (was:
  reverted to windowed). The 1024x768 mission is scaled to 1920x1440.
- Alt+Enter in the mission: framed, centered 1024x768 window, mission 1:1,
  `windowed=true` saved.
- Exclusive fullscreen on this machine (stock and hooked): the 800x600 and
  640x480 mode switches fail; GameOS re-initializes DirectDraw repeatedly and
  falls back to a window or hangs. This is why exclusive fullscreen is no
  longer used.

## Known limitations / not yet verified

See `docs/KNOWN-ISSUES.md` for the full list. In short: mission rendering
artifacts and garbled audio are pre-existing or unconfirmed; AntiHack and
multiplayer are untested; the 100-cycle toggle test is still to do.

## Uninstall

- `mw4patch.exe uninstall` removes `dinput.dll`, `ddraw.dll`, `mw4hook.ini`
  and the windowed shortcut and restores `options.ini` and the old shortcut.
- No game file on disk is changed; all patches are in memory.
- Not rolled back: what the game saved while patched (pilot profiles,
  campaign progress, key bindings such as the MW5 layout, chosen
  camouflage). Settings changed in `options.ini` after install are lost
  when the install-time backup is restored.
