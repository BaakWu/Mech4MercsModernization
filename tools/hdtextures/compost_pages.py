"""The far ground from the near ground's layers (issue #69, owner 2026-12-09).

    compost_pages.py <game dir> <work dir> <pack dir> --map trop01 [--texconv PATH] [--ss 2]

Beyond the ring the game composites at run time it draws the map's baked
pages (textures\\maps\\<map>\\dd\\<map>_dd_<level>_<cell>.tga, mosaics
<map>_L0 / <map>_L1 in the manifest). The pack held those pages upscaled by
the detail model: another source than the near ground, so the two met at a
visible line (Halloran V - Escort) and the distance had another look. This
draws every page cell again with the map's compost build in the pack
(compost.py: the upscaled colour layers, the masks, the lightmap, the tint
and offset fitted against those same pages), tile by tile, the same blend as
the hook's near ground (compost.compose), supersampled --ss times and
reduced. Then the page's own colour is put back (--match-page, on by
default): the drawn cell keeps only its fine detail (itself less its
reduction to the original page size), added to the original page scaled up.
The recipe's tint is one fit for the whole map, so where a map is mostly
grass it pulled red out of the gravel (trop01 bank, 2026-12-09: 120,101,77
-> 113,99,76, owner: "this patch magically turns green" as the ground left
the near ring); with the page's colour the far ground matches the original
at every distance and scales back to it exactly. The pack's page files are replaced (a hard link is removed first,
so other packs keep theirs); the index keys stay, so the hook finds them as
before. A map the owner approved is refused (frozen.json) without
--unfreeze.
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
import time

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build  # noqa: E402
import compost as C  # noqa: E402

BS = "\\"


def read_dds(texconv, path, tmp):
    subprocess.run([texconv, "-nologo", "-y", "-ft", "png", "-m", "1", "-o", tmp, path], check=True,
                   stdout=subprocess.DEVNULL)
    png = os.path.join(tmp, os.path.splitext(os.path.basename(path))[0] + ".png")
    a = np.asarray(Image.open(png).convert("RGBA"), np.float32) / 255
    os.remove(png)
    return a


def _resize(a, size, method):
    return np.stack([np.asarray(Image.fromarray(np.ascontiguousarray(a[..., c]), "F").resize(size, method))
                     for c in range(a.shape[2])], -1)


def match_page(img, orig):
    """The drawn cell's fine detail on the original page's colour (0..1)."""
    h, w = orig.shape[:2]
    big = img.shape[1], img.shape[0]
    orig = orig[..., :3].astype(np.float32) / 255
    low = _resize(img, (w, h), Image.BOX)  # what the drawn cell scales back to
    return np.clip(img + _resize(orig - low, big, Image.BILINEAR), 0, 1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("game")
    ap.add_argument("work")
    ap.add_argument("pack")
    ap.add_argument("--map", required=True)
    ap.add_argument("--texconv", default=os.environ.get("TEXCONV", "texconv.exe"))
    ap.add_argument("--ss", type=int, default=2, help="supersampling per axis")
    ap.add_argument("--levels", default="L1,L0")
    ap.add_argument("--only-cells", default=None, help="test: comma list of L1 cells 'c:r'")
    ap.add_argument("--no-match-page", dest="match_page", action="store_false",
                    help="keep the recipe's colour instead of the original page's")
    ap.add_argument("--unfreeze", action="store_true")
    a = ap.parse_args()
    name = a.map.lower()
    fz = os.path.join(a.work, "frozen.json")
    if not a.unfreeze and os.path.exists(fz) and name in json.load(open(fz)).get("maps", []):
        raise SystemExit(f"{name} is approved (frozen.json): its pages are not redrawn (--unfreeze to override)")
    cdir = os.path.join(a.pack, "compost", name)
    recipe_txt = open(os.path.join(cdir, "compost.txt")).read().splitlines()
    tint = offset = None
    pic_files = {}
    for line in recipe_txt:
        f = line.split()
        if f and f[0] == "tint":
            tint = [float(x) for x in f[1:4]]
        elif f and f[0] == "offset":
            offset = [float(x) for x in f[1:4]]
        elif f and f[0] == "pic":
            pic_files[int(f[1])] = (f[2], f[3])

    # The recipe as compost.py builds it (same order of pictures).
    index = C.archive_index(a.game)
    fgd_key = next(k for k in index if k.endswith(BS + name + ".fgd"))
    tcf_key = "textures" + BS + "composttexture" + BS + name + ".index.tcf"
    files = C.read_members(a.game, name, {fgd_key, tcf_key}, index)
    meta = C.tcf(files[tcf_key].decode("latin1"))
    feats, placed, tiles = C.fgd(files[fgd_key])
    units = tiles * C.TILE_UNITS
    feats = {n: f for n, f in feats.items() if f["colour"] in meta and (not f["mask"] or f["mask"] in meta)}
    placed = [p for p in placed if p[0] in feats]
    steps = C.recipe(feats, placed, units, meta)
    used = sorted({s["colour"] for s in steps} | {s["mask"] for s in steps if s["mask"]})
    if len(used) != len(pic_files):
        raise SystemExit(f"recipe has {len(used)} pictures, compost.txt {len(pic_files)}: rebuild with compost.py")
    files.update(C.read_members(a.game, name, {"textures" + BS + "composttexture" + BS + p + ".bid" for p in used},
                                index))
    with_alpha = {s["colour"] for s in steps if s.get("flags", 0) & C.F_ALPHA}
    pics = {}
    tmp = tempfile.mkdtemp(prefix="mw4pages-")
    for i, p in enumerate(used):
        typ, w, h = meta[p]
        orig = C.bid(files["textures" + BS + "composttexture" + BS + p + ".bid"], typ, w, h, alpha=p in with_alpha)
        fn, kind = pic_files[i]
        if kind == "colour" and fn.startswith("c"):
            hd = read_dds(a.texconv, os.path.join(cdir, fn), tmp)
            pics[p] = hd if (p in with_alpha and orig.ndim == 3 and orig.shape[2] > 3) else hd[..., :3]
        else:
            pics[p] = orig  # masks and the lightmap as the hook uses them

    man = build._manifest(a.work)
    only = None
    if a.only_cells:
        only = {tuple(int(v) for v in c.split(":")) for c in a.only_cells.split(",")}
    done = 0
    t0 = time.time()
    for level in a.levels.split(","):
        key = f"{name}_{level}"
        if key not in man["mosaics"]:
            print(f"  no mosaic {key}")
            continue
        m = man["mosaics"][key]
        per_cell = tiles // m["cols"]  # tiles across one page cell
        out_px = m["tile"] * build.SCALE  # the pack's page size
        tile_px = out_px // per_cell
        for cell, pid in sorted(m["cells"].items()):
            c, r = (int(v) for v in cell.split(","))
            if only is not None and (level != "L1" or (c, r) not in only):
                continue
            img = np.zeros((out_px, out_px, 3), np.float32)
            n = tile_px * a.ss
            for j in range(per_cell):
                for i in range(per_cell):
                    tx, ty = c * per_cell + i, r * per_cell + j
                    t = C.compose(pics, steps, tx, ty, n, units, tint, offset)
                    if a.ss > 1:
                        t = t.reshape(tile_px, a.ss, tile_px, a.ss, 3).mean(axis=(1, 3))
                    img[j * tile_px:(j + 1) * tile_px, i * tile_px:(i + 1) * tile_px] = t
            if a.match_page:
                img = match_page(img, build.load_src(a.work, pid)[0])
            png = os.path.join(tmp, pid + ".png")
            Image.fromarray(np.clip(img * 255 + 0.5, 0, 255).astype(np.uint8)).save(png)
            dds = os.path.join(a.pack, pid + ".dds")
            if os.path.exists(dds):
                os.remove(dds)  # a hard link to other packs' file: not written through
            subprocess.run([a.texconv, "-nologo", "-y", "-f", "BC7_UNORM", "-m", "0", "-dx10", "-o", a.pack, png],
                           check=True, stdout=subprocess.DEVNULL)
            os.remove(png)
            done += 1
        print(f"  {key}: {m['cols']}x{m['rows']} cells, {tile_px} px a tile", flush=True)
    print(f"{name}: {done} page files drawn from the compost build ({time.time() - t0:.0f} s)")


if __name__ == "__main__":
    main()
