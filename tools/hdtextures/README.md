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
512x512 16-bit texture. The file holds each base's and camouflage's texels
at 1024 fixed points; the hook recognises the pair from them and mixes the
skin again from the two upscaled pictures (`docs/D3D11.md`).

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
