"""A copy of a pack with the terrain pages at 2x instead of 4x (issue #69).

    halve_pages.py <work dir> <pack> <out pack>

The baked terrain pages are 63% of the pack (5.9 of 9.3 GB, 2026-12-08).
Where a map's near ground is composited again from upscaled layers
(compost.py), its pages are drawn only beyond that ring, where their 4x top
level is seldom sharp on the screen; maps without compositing keep theirs. This writes each page without its top
mip level: the 2x level already in the file (texconv's box filter of the
4x picture), so nothing is encoded again. Every other file (and the compost
folder) is hard-linked from <pack>, so the copy costs only the pages.
"""
import json
import os
import struct
import sys

BLOCK = {98: 16, 99: 16, 77: 16, 78: 16, 74: 16, 75: 16, 71: 8, 72: 8, 80: 8}  # DXGI format -> bytes a 4x4 block


def halve(src, dst):
    """src without its top mip level; False when it has one level or an unknown format."""
    with open(src, "rb") as f:
        d = f.read()
    if d[:4] != b"DDS " or d[84:88] != b"DX10":
        return False
    h, w = struct.unpack_from("<2I", d, 12)
    levels = struct.unpack_from("<I", d, 28)[0] or 1
    fmt = struct.unpack_from("<I", d, 128)[0]
    if levels < 2 or fmt not in BLOCK or w < 8 or h < 8:
        return False
    top = ((w + 3) // 4) * ((h + 3) // 4) * BLOCK[fmt]
    nw, nh = w // 2, h // 2
    head = bytearray(d[:148])
    struct.pack_into("<2I", head, 12, nh, nw)
    struct.pack_into("<I", head, 20, ((nw + 3) // 4) * ((nh + 3) // 4) * BLOCK[fmt])
    struct.pack_into("<I", head, 28, levels - 1)
    with open(dst, "wb") as f:
        f.write(head)
        f.write(d[148 + top:])
    return True


def main():
    work, pack, out = sys.argv[1:4]
    man = json.load(open(os.path.join(work, "manifest.json")))
    # Only maps whose near ground is composited again (pack\compost\<map>):
    # on the others (no .fgd: most multiplayer and MekTek maps) the pages are
    # the near ground and keep their 4x.
    compost_dir = os.path.join(pack, "compost")
    composited = {m for m in os.listdir(compost_dir)} if os.path.isdir(compost_dir) else set()
    pages = {c + ".dds" for name, m in man["mosaics"].items() if name.rsplit("_L", 1)[0] in composited
             for c in m["cells"].values()}
    print(f"{len(composited)} maps composited, {len(pages)} of their pages to halve")
    os.makedirs(out, exist_ok=True)
    halved = linked = before = after = 0
    for root, _, files in os.walk(pack):
        rel = os.path.relpath(root, pack)
        os.makedirs(os.path.join(out, rel), exist_ok=True)
        for f in files:
            s, t = os.path.join(root, f), os.path.join(out, rel, f)
            if os.path.exists(t):
                os.remove(t)
            if rel == "." and f in pages and halve(s, t):
                halved += 1
                before += os.path.getsize(s)
                after += os.path.getsize(t)
            else:
                os.link(s, t)
                linked += 1
    print(f"{out}: {halved} terrain pages halved ({before / 2**30:.2f} -> {after / 2**30:.2f} GB), "
          f"{linked} files linked")


if __name__ == "__main__":
    main()
