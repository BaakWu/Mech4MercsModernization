"""The approved maps' upscaled ground layers by name (owner, 2026-12-09).

    frozen_layers.py <game dir> <work dir>

For each map in <work>\\frozen.json (freeze.py), every colour picture of its
compost build in the approved pack is shrunk back to each of the map's
original layers' sizes and matched against them (the builds do not record
the layer names; thark01 and eaton01 were made with compost_morning.py).
Writes <work>\\frozen-layers.json: {layer name: [approved .dds, error]}.
compost.py takes a layer from there instead of upscaling it again, so a
layer shared with an approved map looks the same on every map.
"""
import json
import os
import subprocess
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import compost  # noqa: E402


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    game, work = sys.argv[1:3]
    fz = json.load(open(os.path.join(work, "frozen.json")))
    texconv = os.environ.get("TEXCONV", "texconv.exe")
    index = compost.archive_index(game)
    out = {}
    tmp = os.path.join(work, "frozen-layers-png")
    os.makedirs(tmp, exist_ok=True)
    for name in fz["maps"]:
        folder = os.path.join(fz["pack"], "compost", name)
        txt = open(os.path.join(folder, "compost.txt")).read().split("\n")
        files = [ln.split()[2] for ln in txt if ln.startswith("pic ") and ln.split()[3] == "colour"]
        fgd_key = next(k for k in index if k.endswith("\\" + name + ".fgd"))
        tcf_key = "textures\\composttexture\\" + name + ".index.tcf"
        mem = compost.read_members(game, name, {fgd_key, tcf_key}, index)
        meta = compost.tcf(mem[tcf_key].decode("latin1"))
        feats, placed, tiles = compost.fgd(mem[fgd_key])
        layers = sorted({f["colour"] for f in feats.values() if f["colour"] in meta and meta[f["colour"]][0] in (1, 2)})
        mem.update(compost.read_members(game, name, {"textures\\composttexture\\" + p + ".bid" for p in layers}, index))
        orig = {p: compost.bid(mem["textures\\composttexture\\" + p + ".bid"], *meta[p])[..., :3] for p in layers
                if "textures\\composttexture\\" + p + ".bid" in mem}
        for fn in files:
            png = os.path.join(tmp, f"{name}_{fn[:-4]}.png")
            if not os.path.exists(png):
                subprocess.run([texconv, "-nologo", "-ft", "png", "-y", "-o", tmp, os.path.join(folder, fn)],
                               check=True, capture_output=True)
                os.replace(os.path.join(tmp, fn[:-4] + ".png"), png)
            up = Image.open(png).convert("RGB")
            best = None
            for p, o in orig.items():
                h, w = o.shape[:2]
                if up.size[0] != w * 4 or up.size[1] != h * 4:
                    continue
                small = np.asarray(up.resize((w, h), Image.BOX), np.float32) / 255
                e = float(np.abs(small - o).mean() * 255)
                if best is None or e < best[1]:
                    best = (p, e)
            if best and best[1] < 6.0:
                prev = out.get(best[0])
                if not prev or best[1] < prev[1]:
                    out[best[0]] = [os.path.join(folder, fn), round(best[1], 2)]
                print(f"  {name} {fn}: {best[0]} ({best[1]:.2f})")
            else:
                print(f"  {name} {fn}: no layer matches ({best})")
    with open(os.path.join(work, "frozen-layers.json"), "w") as f:
        json.dump(out, f, indent=1, sort_keys=True)
    print(f"{len(out)} approved layers by name")


if __name__ == "__main__":
    main()
