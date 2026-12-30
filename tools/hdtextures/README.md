# Upscaled textures (issue #69)

How the upscaled texture pack is made. The pack is made from the game's own
textures and is never committed: the work folder (`hd-textures-work\`) and
the pack (`hd-textures\`) are gitignored. The hook side (Direct3D 11 backend
only) is in `src/hook/hdtex_pack.cpp` and `docs/D3D11.md`, "Upscaled
textures". Owner decision and conditions: `AGENTS.md` (2026-12-04, #69).

Needs Python 3 with `numpy` and `Pillow`,
[Real-ESRGAN ncnn-vulkan](https://github.com/xinntao/Real-ESRGAN/releases)
(v0.2.5.0; `REALESRGAN_DIR`, default `C:\tools\realesrgan-ncnn-vulkan`) and
DirectXTex `texconv.exe` (`TEXCONV`, or `--texconv`). Both use the GPU.

### Local menu previews (#189)

With Python 3.11 or newer, Pillow, NumPy and Real-ESRGAN, run either
command with a new output directory. Open its `index.html` locally.

```text
python tools\hdtextures\menu_icons.py "<game dir>" artifacts\menu-review
python tools\hdtextures\menu_icons.py "<game dir>" artifacts\weapon-review --strong-weapons
```

The second command runs only the weapon tiles through the 4x line-art
model with flip and rotation averaging. It preserves bitmap codes and
alpha, then adjusts color correction per icon to keep the mean shrink
error at or below 6/255. Check symbol shapes visually as well.
Both commands read the original 3.1c archive and write local previews.
They leave the installed game and texture pack untouched.

### Approved menu thumbnails (#189)

Use the reviewed v4 PNGs and their `selection.json` together. The previews
above do not reconstruct the approved portrait edits or weapon blend.

```text
python tools\hdtextures\menu_pack.py "<game dir>\RESOURCE\props.mw4" artifacts\menu189-icons\remastered-preview-v4 "<pack>\menu-icons.bin"
```

The builder checks both source and PNG SHA-256 values, dimensions and
alpha masks, then writes 272 unique BGRA images for 277 entries. The
index includes the GameOS 4-bit channel conversion and signatures for
clipped list items. Keep all artwork, selections and packs local.
`bundle_list.py` includes this optional file when staging the HD texture
set. The existing installer verifies it and tracks it for uninstall.
Ctrl+F10 switches all three lists with the rest of Remastered.

Campaign deployment uses an RGB565 conversion of the 22-frame lancemate
strip. Regenerate the hook's lookup table from the verified 3.1c archive
with the command below. It records only tags and hashes. The pack format
and approved images stay unchanged.

```text
python tools\hdtextures\deployment_signatures.py "<game dir>\RESOURCE\props.mw4" src\hook\deployment_signatures.inc
```

To include Spectre and Castle, pass a second reviewed selection folder.
It contains `Spectre-port.png`, `Castle-port.png` and `selection.json`
with the same source and preview hashes as the v4 selection and the original
six-digit IDs (002729 and 533161). Both images use a 152×192 portrait and
a 40×192 ID strip. The extra six signatures share two images in the MIC2
pack. The existing v4-only command still builds the original file.

```text
python tools\hdtextures\menu_pack.py "<game dir>\RESOURCE\props.mw4" artifacts\menu189-icons\remastered-preview-v4 "<pack>\menu-icons.bin" --command-portraits artifacts\menu189-icons\command-portraits-v3\selection
```

The approved 2026-12-26 revision (with the corrected Spectre and Castle
command portraits) produces 274 distinct images with 278 signatures. Its
menu-icons.bin SHA-256 is
`3ba2f452ad1937863c52986489845392b83b04f3648462cb5d164f20c202ca13`.
This supersedes the earlier 2026-12-25 build
(`a25770afd63fbcf561709d1dae3be495f9abbea336f4e0c24797d4195fc2e0ec`),
whose Spectre and Castle portraits were wrong.

### Texture pack build

```text
python tools\hdtextures\build.py extract "<game dir>" hd-textures-work
python tools\hdtextures\build.py prepare hd-textures-work
python tools\hdtextures\build.py upscale hd-textures-work
python tools\hdtextures\build.py finish  hd-textures-work hd-textures [--ai 0.65]
```

| Step | What it does |
|---|---|
| `extract` | Reads every `.tga` in `RESOURCE\*.mw4` and the `MAPS`, `MISSIONS` and `UserMissions` archives (`vbd.py`: the `#VBD` layout and the game's LZW, `MW4Mercs.exe` `0x006FC220`) plus loose `Content\Textures`. Drops duplicates. Leaves out the frontend, the HUD and fonts, textures under 16 px, and MekTek-protected members (`secure` header; not decrypted). Terrain tiles are stitched per map and level (cell letters count from the far corner: column = last − second letter, row = last − first letter; fitted by edge continuity). |
| `prepare` | Real-ESRGAN inputs: the colour under transparent texels filled from opaque neighbours (no key-colour fringe), 16 px padding (wrap; mirror for terrain; edge for sky panels, which meet other panels: wrap drew a seam line). |
| `upscale` | `realesrgan-x4plus` (the movies' model), 4x. Resumable. About 0.5 s per 256x256 texture on an R9700. |
| `upscale --detail` | A detail model through PyTorch (`spandrel` loads it; ROCm or CUDA; bfloat16, tiled 384 px with 32 px context) into `--out` (work folder). Default `4x-PBRify-UpscalerV4` (Kim2091, CC0, DAT2, made for 2000s game textures; PBRify_Remix release v1.7.2). `--sky` does the sky panels only, `--alpha` the alpha pictures (`prepare-alpha`) into `out-alpha`, `--only <file>` a scope (one unit per line). About 1.3 s per 288x288 tile on an R9700. |
| `prepare-alpha` | The alpha of textures with alpha as a grey picture (`in-alpha`), for `upscale --detail --alpha`. |
| `sigs` | `sigs.txt` for an existing pack (also a merged one) from its `index.txt`: the 8x8 colour signatures the hook falls back to when the game changes a texture's tone (`finish` writes it too). |
| `finish` | Crops, mixes the AI result with a Lanczos upscale (`--ai`, default 0.65: x4plus alone smooths grass grain away), puts the alpha back (hard cut-outs re-thresholded), builds the mip chain (alpha re-thresholded per level), texconv (BC7; BC3 with alpha, which keeps alpha 0 exact for the game's alpha test), `index.txt`, `camo.txt`. Resumable. With `--detail-dir` (and `--sky-dir` for the sky panels) the detail model's picture is used as it is wherever it passes the shrink-back check (scaled back to the original size, mean difference per channel at most 6; otherwise the x4plus mix, logged in `shrink-fallback.log`); `--model-alpha` takes the alpha from `out-alpha`; `--raw-dir` keeps a variant's uncompressed files apart; `--only` builds a pack of a scope. |

Why the detail model (2026-12-04, owner: the pack was "too conservative"):
x4plus smooths soft art further (on Eaton's terrain it is 6.5 away from
the original when scaled back, PBRify 1.2 to 2.8), so the pack looked like
the original. PBRify draws cracks, grass and grit that the original only
hints at, and keeps closer to it. On sky panels it draws a cloth-like
cross-hatch: those come from another model (`--sky-dir`). Alpha: Lanczos
kept the original's pixel staircase on cut-out and mask outlines (the 'Mech
shadow is `textures\shadowmask.tga`, 64x64, projected onto the ground and
stretched to a few hundred pixels); 4x-UltraSharp draws them as clean edges.

Sprites (`finish --sprite-dir out-ultrasharp --alpha-blur 2`, owner
2026-12-04): textures with alpha other than the 'Mech skin bases and the
shadow mask take their colour from 4x-UltraSharp without the fine-detail
boost (boosted PBRify made foliage glitter); 1-bit cut-outs keep the
upscaled alpha softened (radius 2) and smooth on every mip level, marked
`c` in `index.txt` (the hook cuts at one half); `<name>_mipN` files are
made from the sharpest level of the same sprite.

Terrain near the camera (`compost.py`, 2026-12-04): the game composites the
ground near the camera at run time (`options.ini` `compositing=3`, its
"Compost" library) from each map's `textures\composttexture\*.bid` layers as
the map's `.fgd` lists them, one tile of a 32 x 32 grid at a time (128 or
256 px), so no file of the pack can match those tiles. `compost.py <game>
<work> <pack> --map <map>` writes `<pack>\compost\<map>\`: the colour layers
upscaled 4x (the detail model, fine detail x1.2, shrink-back check), the
masks and lightmap as they are, and `compost.txt` (the recipe, a tint fitted
against the map's baked pages, and an 8 x 8 signature of every tile's page
block). The hook recognises a composited tile by its signature and blends it
again on the GPU at 4x (`docs/D3D11.md`). The blend (measured on eaton01, 30
dumped tiles rebuilt within 4-5 / 255): background colour, then the `.fgd`
placed list in order, each colour (repeating once per tile) over the result
through its mask (map-wide masks half a texel in; patches stretched over
size x 256 units from their corner), times the lightmap and the tint. Every
`.bid` level has a 1-texel border.

Owner, 2026-12-08 (Tharkad Overlord): the colour layers without the
fine-detail boost (`--boost 0`, the default). A boost up to 2.0 (each layer
the strongest that passes the shrink-back check, `--boost` is that ceiling)
looked "not bad but not better"; a detail layer (each layer's own fine
contrast repeated finer) was invisible and was removed. `compost.txt` also
lists the map's baked page files (`pages`): the hook matches composited
tiles against the map being played only (since 2026-12-09 named by the
game's own map files, below; before, taken from the first page it
replaced). Every map: one `compost.py` run per map of the manifest's
mosaics (`hd-textures-work\compost-v2.log`). The recipe rules (`compost.py`
`recipe`, `bid`) were fitted against every map's baked pages on 2026-12-08:
the feature list's order; colours one texel a map unit; masks and
self-masked pictures at 2^k units a texel (map-sized ones half a texel in);
pictures cut by their own alpha; mirroring bits (a 0..3); unmasked pieces
with a & 0xC0 == 0xC0 multiplied in (scorch and skid marks); map-sized
overlays left out; type-2 pictures grey in the high byte with alpha in the
low byte; the bake adds an ambient offset after the tint (fitted, >= 0).
The measure (`map_error`, `--check` fits and measures only) is the whole
map composited at twice the page resolution against the level-1 pages.

Signatures: the hook recognises the game's composited tiles by 8 x 8
colour signatures. `--page-sigs` takes them from the baked page blocks (as
Overlord and Eaton were built); without it they come from our own
composite of the recipe. Look-alike tiles (uniform floors) are told apart
by nearness to the last tile recognised, else the best is taken. `--check`
replays the hook's rule (`hook_recognised`). `--resig` rewrites tint,
offset and signatures of an existing build.

**The all-maps run did not hold up in play (owner, 2026-12-08).** 63 maps
were built at once with composite signatures, each within 8 / 255 of its
pages offline, and in game Overlord and Eaton looked far worse: washed-out
ground, tiles of other maps pasted in, trees and pages taken for ground
tiles. The offline fit against the baked pages had not checked what the
game actually draws. The playable pack went back to the Overlord / Eaton
builds (`compost_morning.py`, the reader those were made with). Since then
maps are done **one at a time with the owner's feedback**, and a map counts
only after an in-game check against the game's own tiles:
`compost_verify.py` rebuilds every tile a `[debug] tex_dump=1` run dumped
(`hdtex: tile dump` lines) from the recipe and compares (Eaton 12-04: 4-5 /
255). Halloran V - Offshore (carps01, 2026-12-09) was the first: 43 tiles
recognised, all carps01, 6.4 / 255 (worst 13.8) until a masked piece's
colour was made to start at the piece's corner (it had started at the
map's), then 4.5 (worst 6.3); that rule also improved the page fit of every
map tried (thark01 2.18 -> 1.68, hesp03 2.66 -> 1.50). The owner played it
and found the ground "significantly better".

The offline results of the all-maps run, kept for reference: 63 maps have
a recipe, every one within 8 / 255 of its pages (most 2-4; the hardest
desert02 7.7, colsm01/02 6.7).
`gladiatorpit2terrain` (recipe `gladp02.fgd`, `--fgd gladp02`) and
`mr_pyramids_pro` (`pyramids.fgd`): their pages hold detail none of their
layers has (20.9 / 14.2 from the layers; layout and colour match, blurred
7.6 / 6.4). A map whose layer composite misses the gate is drawn from its
own upscaled level-1 pages instead (`--page-pack`, the pack's 4x pages
copied into its compost folder, one picture step per page cell; no light,
tint or offset): 4.2 / 3.3, the game's tiles still recognised by the
layer composite's signatures (100%). `base_22`'s layers are
loose files in `Content\Textures\CompostTexture\` (read after the
archives). The other 24 maps have no `.fgd` anywhere: no run-time
compositing, their near ground is the baked pages (upscaled in the pack).

**Approved and frozen (owner, 2026-12-09).** Tharkad Overlord (thark01),
Eaton (eaton01: Merc Alley, A and B and four more missions) and Halloran V -
Offshore (carps01: four missions) are approved in play; their textures
"are considered good and shouldn't be touched anymore; if we find other
maps that share them we should only update the new textures".

Halloran V - Checkpoint (mission hallor02, its own terrain carps02) followed
the same day: `compost.py --map carps02 --page-sigs` (1.71 / 255 against
its pages, 100% of tiles recognised; the ice layer taken from Overlord's
approved build) into `hd-textures-checkpoint1`, the halloran5 pack with
that one compost folder added. The owner played it and approved it.

Eaton - Governor's Mansion (eaton02: also Wernke - Country Life, Manor
House and its assault): the unboosted build (1.55 / 255, 100%) was too
plain for the owner ("could be more aggressively scaled to add detail");
`--boost 2.0` made the grass good but the sand "too noisy and aggressive".
Approved: `--boost 2.0 --layer-boost scrub04_color_sand=0` (`--layer-boost
LAYER=B` sets one layer's ceiling), pack `hd-textures-eaton02c`. So the
boost is decided map by map, layer by layer, with the owner; no boost
remains the starting point.

Eaton - Bandit Hideaway (eaton03, night; the last Eaton map), approved
without a boost (1.95 / 255), pack `hd-textures-eaton03`. Two fixes came
out of it:

- The runway-end light strips (`a = 0x80`, type 1: lit dots on black,
  alpha 0) were drawn as covering pieces, black boxes. The game adds them
  onto the ground (the baked pages show the dots on the tarmac): recipe
  step kind 7 (`ADD`, `a & 0x1C0 == 0x80`; the hook's `ps_compost` adds
  it). Only light strips match (eaton03, swamp01, volcan03); roads,
  craters and medians are `0x180`, type 2, cut by their alpha as before.
- `textures\lightspot.tga` (the searchlight pool on the ground, shared)
  had a hard orange-brown rim from the detail model: an orange ring round
  every searchlight at night. Replaced by a smooth bicubic 4x (shrink-back
  0.13): soft light gradients gain nothing from the model.

`--check` no longer leaves an empty `compost\<map>` folder in the pack it
is given (it had put five in approved packs).

Halloran V - Escort (hallor03), approved without a boost (1.95 / 255),
pack `hd-textures-hallor03`. Two fixes came out of it:

- **The map comes from the game's own files.** The hook used to take the
  map from the first baked page it replaced. The owner's pilot uploads
  every texture in a changed tone, so pages are found by colour signature,
  and a plain green Escort page matched a plain green Eaton page: the hook
  drew 40 of Escort's ground tiles from eaton01's recipe ("unacceptably
  enhanced"). Now the dinput proxy's archive member hook sees the map's
  `Textures\CompostTexture\<map>.index.tcf` and `maps\<map>\<map>.fgd`
  being read and reports the map to the ddraw proxy (`Mw4TerrainMap`,
  logged as `script: terrain map ...` and `hdtex: map ... (from the game's
  map files)`); then the pages no longer set the map, a signature match to
  another map's page is refused, and a map without a build keeps the
  game's own near ground.
- **Base roads are multiplied in.** Every self-masked picture other than a
  background or lightmap (base roads and markings: hallor03, hallor04,
  hesp03, hesp04, mountn01, mountn03, styk01, talon02, trop01, volcan01,
  volcan03, eaton02) has `a & 0xC0 == 0xC0`, is near white with the
  markings dark, and has alpha 0. Cut by that alpha it drew nothing (the
  owner: "base doesn't seem to stay with how it used to look"). Recipe
  step kind 8 multiplies it in (hallor03 2.19 -> 1.95 / 255). eaton02 was
  approved with the old rule; the owner checked its roads and keeps it.

Halloran V - Industry Raid (hallor04), approved without a boost (2.52 /
255), pack `hd-textures-hallor04`: 10 of its 13 colour layers were already
approved elsewhere. Every Halloran V and Eaton mission is done. The record
now:

```
python tools\hdtextures\freeze.py <game> hd-textures-work hd-textures-hallor04 thark01 eaton01 carps01 carps02 eaton02 eaton03 hallor03 hallor04
python tools\hdtextures\frozen_layers.py <game> hd-textures-work
```

`freeze.py` writes `frozen.json`: the eight maps, their 20 missions, and
5,905 texture ids, every texture of the shared archives (vehicles,
buildings, 'Mechs, effects: seen on every map) and of those maps' and
missions' own archives, with their terrain pages. `frozen_layers.py`
writes `frozen-layers.json`: the 70 approved ground layers by name (found by
shrinking each approved picture back and matching it to the map's original
layers). The tools hold to it: `build.py finish` leaves frozen textures as
they are, `merge.py` stops if an override would replace one (or an approved
map's compost build), and `compost.py` refuses to rebuild an approved map and
copies a shared layer's approved picture instead of upscaling it again
(`--unfreeze` / `MERGE_UNFREEZE=1` only on the owner's word).

`mission_maps.py <game> <pack>` lists which terrain map each mission plays
on: 32 maps for the 78 missions, all composited at run time; the work is
one build per map, not per mission.

Textures with alpha (2026-12-09, found by the owner on Halloran V: parked
cars drawn black, the crane and oil rig lattices stepped):

- `bleed` filled the colour under alpha 0 from its neighbours on every
  texture. Where that colour holds painted detail the alpha is a mask the
  game draws through, not transparency (the cars `_1acbr1`, the cockpit dash
  `cdash1`): kept as it is now (`hidden_detail` >= 2; flat key colours
  measure 0-2 and are still filled).
- `mip_chain` scaled RGBA with Pillow, which works premultiplied: every
  alpha-0 texel came out black on every level below 0. Colour and alpha are
  now scaled apart. Check a fix on every level, not only level 0.
- `finish --binary-edge 3`: a 1-bit mask that is not a sprite (lattices,
  railings) gets its outline from the original alpha (cubic 4x, blurred 3,
  cut at one half): straight braces where the original has a painted
  staircase. UltraSharp's alpha drew them lumpy.
- Many textures had never had their UltraSharp alpha (`out-alpha`); every
  texture with alpha in the playable pack now has it.
- Rebuilding a texture must keep its index flag: vehicles and buildings
  were built without the sprite options (`a`), sprites with them (`c`).
  The playable test pack `hd-textures-halloran5` has every texture with
  alpha re-finished this way (2,346), flags identical to the old pack.

`halve_pages.py <work> <pack> <out pack>` (2026-12-08): a copy of the pack
with the baked terrain pages at 2x (each page without its top mip level, so
nothing is encoded again; every other file hard-linked). The pages are 5.9
of the pack's 9.3 GB and, with every map's near ground composited again,
are drawn only beyond that ring. Pending the owner's in-game comparison.

Scoped test (owner, 2026-12-04: settle the method on one mission before the
whole set): `hd-textures-work\scope-eaton-madcat.txt` holds the 175 units
Instant Action's Eaton - Merc Alley uses with a Mad Cat (taken from the
`hit` lines of two dump runs, plus the Mad Cat's base and every
camouflage); `tools\Invoke-Mw4HdTextures.ps1 -MadCat` plays it.

`index.txt`: one line per lookup key, `<key> <file>.dds o` or
`<key> <file>.dds a <alpha key>`. The key is what the backend computes from
the pixels the game uploads: a polynomial hash of the top four bits of R, G,
B (they survive GameOS' 16-bit formats). GameOS also scales colours by
255/256 (`x * 255 >> 8`) before it converts, so each texture has a key for
its pixels and one for the scaled pixels (and the same with transparent
texels zeroed). Textures with alpha also carry the same hash of the alpha
(GameOS uploads it unchanged): black masks with their picture in the alpha
only, the 'Mech shadow `textures\shadowmask.tga` among them, shared one
colour key, and the shadow drew another mask. A key two different pictures
share is left out (69 keys, mostly flat sky panels and footprints).

`camo.txt`: the skins the game paints at run time (a MechLab camouflage
other than None and Blue, which the archives carry ready-made as
`textures\<code>1a<mech><mip>.tga`). The game mixes the 'Mech's base
`textures\@a<mech>0.tga` with the camouflage `textures\skin<code>0.tga`:
`skin = camo * (1 - alpha) + base * alpha` (measured 2026-12-04 on the
Elemental with Gold and None, within the 16-bit rounding) and uploads one
512x512 16-bit texture. It paints every level the same way from that
level's files (checked on dumped 128/64/32/16 px skins of distant 'Mechs,
2026-12-04, issue #84), so the file holds every level (0 = 512 .. 5 = 16)
of each base's and camouflage's texels at 1024 fixed points, all naming
the level-0 picture's upscaled `.dds`; the hook recognises the pair from
them and mixes the skin again from the two upscaled pictures
(`docs/D3D11.md`).

Every 'Mech (issue #84): `scope-mechs.txt` holds every 'Mech base level 0
(128), every camouflage level 0 (58) and every ready-made skin (441, all
levels; most are vehicles), and is built with the same commands as the
Eaton scope (PBRify into `out-pbrify`, UltraSharp into `out-alpha`, then
`finish --detail-dir out-pbrify --sky-dir out-ultrasharp --model-alpha
--boost 1.2/2 --raw-dir dds-raw-mechs --only scope-mechs.txt`). The
result is merged over the playable pack with `merge.py` (the override's
files and index/camo lines win) and `build.py sigs` rebuilds `sigs.txt`
from the merged `index.txt`.
`tools/Test-Mw4HdMechs.ps1` plays the check: every 'Mech of the Instant
Action list with several camouflages in the MechLab, every camouflage on
one 'Mech, and the Eaton mission, once per pilot (`-Pilot cvb`,
`-Pilot Bubblewhip`, whose tone differs), reporting any 'Mech or
camouflage the hook does not recognise.

Checking the keys in the game: `tools\Invoke-Mw4HdTextures.ps1 -Dump`
(`[debug] tex_dump=1`) writes every uploaded texture the pack does not have
to `texdump\`. First run (2026-12-04: menus, MechLab, Instant Action on
Carse, which uses Eaton's terrain): 603 distinct uploads, 52 with a key in
the set (all 22 Eaton terrain tiles uploaded, buildings, cacti). A
nearest-picture search found no other upload with a matching source file:
the rest are the frontend and HUD (left out), text the game draws itself
and textures it composes at run time. The dump run also logs each texture
replaced (`hit <key>`); `textures\@a*` / `skin*` never appear there, the
painted skins do (as misses before `camo.txt`).
