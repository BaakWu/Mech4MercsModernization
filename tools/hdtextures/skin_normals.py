"""Normal maps for the painted 'Mech skins (issue #173, per-pixel lighting).

    skin_normals.py <pack> <out dir> [--size 1024] [--only @amad,...] [--model PATH]
                    [--texconv PATH] [--previews]
    skin_normals.py <pack> <out dir> --files LIST [--size 1024] ...

For every base skin of the pack's camo.txt (level 0, the whole upscaled
picture of a 'Mech's skin before its camouflage is painted on), runs
PBRify's 1x normal model (normals.py: PBRify_Remix 1.7.2, 1x-PBRify_NormalV3,
CC0) and writes <out>\\<family>.dds: BC5 (x, y; the hook rebuilds z), with
mips, <size> across. <family> is the base's file name without its level
digit (textures\\@amad0.tga -> @amad): the game paints each mip level of a
skin from that level's base, and all of them share one normal map.

--files: normal maps for the plain pack files named in LIST (one per line,
or hook log lines "hdtex: lit without a normal map: <id>.dds (w x h)": the
textures the per-pixel lighting drew without one), written as <out>\\<id>.dds
(the hook looks for the pack file's own name). Up to --size across, never
more than the upscaled picture.

Convention (measured on the model's output, 2026-12-10): x along +u, y along
+v (the picture's down), each the negative height slope. The hook's
[graphics] lighting_relief scales it; a negative value turns it over.

Only the game's own art goes in (the upscaled base), as for the textures.
The output folder is local and not committed (like hd-textures-*).
"""
import argparse
import os
import subprocess
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import normals  # noqa: E402


def bases(pack):
    """(family, dds) of the level-0 base skins in camo.txt."""
    out = {}
    with open(os.path.join(pack, "camo.txt"), encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.split()
            if len(parts) < 5 or parts[0] != "base" or parts[1] != "0":
                continue
            name = parts[4].replace("/", "\\").split("\\")[-1]
            stem = os.path.splitext(name)[0]
            family = stem[:-1] if stem and stem[-1].isdigit() else stem
            out.setdefault(family.lower(), parts[3])
    return sorted(out.items())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pack")
    ap.add_argument("out")
    ap.add_argument("--size", type=int, default=1024)
    ap.add_argument("--only", default="")
    ap.add_argument("--model", default=normals.DEFAULT_MODEL)
    ap.add_argument("--texconv", default=os.environ.get("TEXCONV", "texconv.exe"))
    ap.add_argument("--previews", action="store_true", help="also write <family>_lit.png sheets")
    ap.add_argument("--files", default="", help="plain pack files (list or hook log) instead of the skins")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    work = os.path.join(a.out, "work")
    os.makedirs(work, exist_ok=True)
    only = {s.strip().lower() for s in a.only.split(",") if s.strip()}
    if a.files:
        import re
        names = []
        with open(a.files, encoding="utf-8", errors="replace") as f:
            for line in f:
                # A hook log: only its "lit without a normal map" lines.
                if "hdtex:" in line and "lit without a normal map" not in line:
                    continue
                m = re.search(r"([0-9a-f]{16})\.dds", line)
                if m and m.group(1) not in names:
                    names.append(m.group(1))
        todo = [(n, n + ".dds") for n in names if os.path.exists(os.path.join(a.pack, n + ".dds"))]
    else:
        todo = [(f, d) for f, d in bases(a.pack) if not only or f in only]
    print(f"{len(todo)} textures", flush=True)
    model = normals.load_model(a.model)
    for i, (family, dds) in enumerate(todo, 1):
        target = os.path.join(a.out, family + ".dds")
        if os.path.exists(target):
            continue
        stem = os.path.splitext(dds)[0]
        png = os.path.join(work, stem + ".png")
        if not os.path.exists(png):
            subprocess.run([a.texconv, "-ft", "png", "-y", "-o", work, os.path.join(a.pack, dds)],
                           check=True, capture_output=True)
        rgb = np.asarray(Image.open(png).convert("RGB"))
        normal = normals.run_model(model, rgb)  # 0..1, xyz
        n = normal * 2 - 1
        size = min(a.size, n.shape[0], n.shape[1])
        if n.shape[0] != size or n.shape[1] != size:
            # Average the vectors down (the slope detail stays, as a mip would).
            chans = [np.asarray(Image.fromarray(n[..., k].astype(np.float32), "F").resize(
                (size, size), Image.BOX)) for k in range(3)]
            n = np.stack(chans, 2)
        n /= np.maximum(np.linalg.norm(n, axis=2, keepdims=True), 1e-6)
        rg = np.zeros((size, size, 3), np.uint8)
        rg[..., 0] = np.clip(n[..., 0] * 127.5 + 128, 0, 255)
        rg[..., 1] = np.clip(n[..., 1] * 127.5 + 128, 0, 255)
        rg[..., 2] = np.clip(n[..., 2] * 127.5 + 128, 0, 255)
        out_png = os.path.join(work, family + ".png")
        Image.fromarray(rg).save(out_png)
        subprocess.run([a.texconv, "-f", "BC5_UNORM", "-m", "0", "-y", "-o", a.out, out_png],
                       check=True, capture_output=True)
        if a.previews:
            c = np.asarray(Image.fromarray(rgb).resize((size, size), Image.LANCZOS)).astype(np.float32) / 255
            nn = rg.astype(np.float32) / 255
            tiles = [c, nn, normals.lit(c, nn, (-0.6, -0.6, 0.55)), normals.lit(c, nn, (0.8, 0.1, 0.45))]
            sheet = np.concatenate([np.asarray(Image.fromarray((t * 255 + 0.5).astype(np.uint8)).resize(
                (512, 512), Image.LANCZOS)) for t in tiles], 1)
            Image.fromarray(sheet).save(os.path.join(a.out, family + "_lit.png"))
        print(f"[{i}/{len(todo)}] {family}: {dds} -> {family}.dds, mean |xy| "
              f"{np.abs(n[..., :2]).mean():.3f}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
