"""The composited terrain rebuild against the game's own tiles (issue #69).

    compost_verify.py <game dir> <work dir> <pack dir> <ddraw log> [<dump dir>] [--out DIR]

A play with [debug] tex_dump=1 writes every composited tile the hook
recognised (`hdtex: tile dump <key> = <map> <tx>,<ty> <w>x<h> gain r g b`,
<dump dir>\\<key>.bmp; default the game's mw4hook-texdump). For each, the tile
is composited again from the map's recipe (compost.py recipe, the ORIGINAL
layers, at the tile's size; tint and offset from the pack's compost.txt,
times the hook's gain) and compared with the game's: the mean absolute
difference per channel (0..255). Also the game's tile against its baked page
block, how far the bake is from what the game draws. Eaton (2026-12-04):
30 tiles within 4-5 / 255.
"""
import argparse
import os
import re
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build  # noqa: E402
import compost  # noqa: E402


def load_recipe(game, work, pack, name, index, cache):
    if name in cache:
        return cache[name]
    txt = open(os.path.join(pack, "compost", name, "compost.txt")).read().split("\n")
    get = lambda k: next((ln.split()[1:4] for ln in txt if ln.startswith(k + " ")), None)  # noqa: E731
    tint = np.float32([float(v) for v in get("tint")])
    off = get("offset")
    offset = np.float32([float(v) for v in off]) if off else np.zeros(3, np.float32)
    fgd_key = next(k for k in index if k.endswith("\\" + name + ".fgd"))
    tcf_key = "textures\\composttexture\\" + name + ".index.tcf"
    files = compost.read_members(game, name, {fgd_key, tcf_key}, index)
    meta = compost.tcf(files[tcf_key].decode("latin1"))
    feats, placed, tiles = compost.fgd(files[fgd_key])
    feats = {n: f for n, f in feats.items() if f["colour"] in meta and (not f["mask"] or f["mask"] in meta)}
    placed = [p for p in placed if p[0] in feats]
    units = tiles * compost.TILE_UNITS
    steps = compost.recipe(feats, placed, units, meta)
    used = sorted({s["colour"] for s in steps} | {s["mask"] for s in steps if s["mask"]})
    files.update(compost.read_members(game, name, {"textures\\composttexture\\" + p + ".bid" for p in used}, index))
    alpha = {s["colour"] for s in steps if s.get("flags", 0) & compost.F_ALPHA}
    pics = {p: compost.bid(files["textures\\composttexture\\" + p + ".bid"], *meta[p], alpha=p in alpha) for p in used}
    man = build._manifest(work)
    page = build.mosaic_src(work, man["mosaics"][name + "_L1"]).astype(np.float32) / 255
    cache[name] = (steps, pics, tiles, units, tint, offset, page)
    return cache[name]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("game")
    ap.add_argument("work")
    ap.add_argument("pack")
    ap.add_argument("log")
    ap.add_argument("dumps", nargs="?", default=None)
    ap.add_argument("--out", default=None, help="write game | ours | page images per tile here")
    a = ap.parse_args()
    dumps = a.dumps or os.path.join(a.game, "mw4hook-texdump")
    rx = re.compile(r"hdtex: tile dump ([0-9a-f]{16}) = (\S+) (\d+),(\d+) (\d+)x(\d+) gain ([\d.]+) ([\d.]+) ([\d.]+)")
    entries = [m.groups() for m in map(rx.search, open(a.log, errors="replace")) if m]
    if not entries:
        raise SystemExit("no 'tile dump' lines (play with [debug] tex_dump=1)")
    index = compost.archive_index(a.game)
    cache, rows = {}, []
    if a.out:
        os.makedirs(a.out, exist_ok=True)
    for key, name, tx, ty, w, h, g0, g1, g2 in entries:
        bmp = os.path.join(dumps, key + ".bmp")
        if not os.path.isfile(bmp):
            continue
        tx, ty, w = int(tx), int(ty), int(w)
        steps, pics, tiles, units, tint, offset, page = load_recipe(a.game, a.work, a.pack, name, index, cache)
        gain = np.float32([float(g0), float(g1), float(g2)])
        game = np.asarray(Image.open(bmp).convert("RGB"), np.float32) / 255
        ours = np.clip(compost.compose(pics, steps, tx, ty, w, units, tint * gain, offset * gain), 0, 1)
        bs = page.shape[0] // tiles
        blk = page[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs]
        game_small = np.asarray(Image.fromarray((game * 255).astype(np.uint8)).resize((bs, bs), Image.BOX),
                                np.float32) / 255
        e_ours = float(np.abs(ours - game).mean() * 255)
        e_page = float(np.abs(game_small - blk).mean() * 255)
        rows.append((name, tx, ty, w, e_ours, e_page))
        if a.out:
            up = lambda x: np.asarray(Image.fromarray((x * 255).astype(np.uint8)).resize((w, w), Image.NEAREST))  # noqa
            Image.fromarray(np.concatenate([(game * 255).astype(np.uint8), (ours * 255).astype(np.uint8), up(blk)],
                                           1)).save(os.path.join(a.out, f"{name}_{tx}_{ty}_{w}.png"))
    by_map = {}
    for r in rows:
        by_map.setdefault(r[0], []).append(r)
    for name, rs in sorted(by_map.items()):
        eo = np.array([r[4] for r in rs])
        ep = np.array([r[5] for r in rs])
        print(f"{name}: {len(rs)} tiles; rebuild vs the game's tile: mean {eo.mean():.1f}, worst {eo.max():.1f} / 255; "
              f"game's tile vs its baked page: mean {ep.mean():.1f} / 255")
        for r in sorted(rs, key=lambda r: -r[4])[:5]:
            print(f"    worst: {r[1]},{r[2]} {r[3]} px: {r[4]:.1f}")


if __name__ == "__main__":
    main()
