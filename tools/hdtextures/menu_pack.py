"""Pack the approved #189 PNGs for Ctrl+F10. No artwork belongs in Git."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import struct

import numpy as np
from PIL import Image

import vbd

# Boundaries measured on the 3.1c GameOS menu atlas (A4R4G4B4).
LEVELS = [21, 38, 55, 72, 88, 104, 120, 136, 151, 167, 182, 197, 212, 227, 242]
ENTRY = struct.Struct("<IIII198Q")


def signature(pixels):
    # Same four taps and FNV-1a over BGRA words as menu_icons.cpp.
    words = np.ascontiguousarray(pixels[:, :, [2, 1, 0, 3]]).view("<u4")[:, :, 0]
    tag = 0
    taps = ((6, 26), (5, 2), (9, 30), (0, 12))
    if len({words[y, x] for y, x in taps}) == 1:
        raise ValueError("Uniform thumbnail signature")
    for y, x in taps:
        tag = (tag * 16777619 ^ int(words[y, x])) & 0xffffffff
    value = 14695981039346656037
    # Hash each possible visible prefix including the transparent black
    # padding GameOS writes at the bottom of a clipped list item.
    hashes = [0] * 198
    h, w = words.shape
    for i, row in enumerate(words):
        for word in row:
            value = ((value ^ int(word)) * 1099511628211) & 0xffffffffffffffff
        if i >= 9:
            hashes[i] = value * pow(1099511628211, (h-i-1)*w, 1 << 64) & 0xffffffffffffffff
    return tag, w, h, tuple(hashes)


def pack(archive, approved, out):
    items = json.loads((approved / "selection.json").read_text(encoding="utf-8"))
    members = {m.name: m for m in vbd.members(archive)}
    entries, images, prefixes = {}, {}, {}
    size = 0
    if len({i["key"] for i in items}) != 277 or len(items) != 277:
        raise ValueError("Expected the 277 approved thumbnails")
    with archive.open("rb") as f:
        for item in items:
            key = item["key"]
            raw = vbd.read_member(archive, members[item["source"]], f)
            png = (approved / (key + ".png")).read_bytes()
            if (hashlib.sha256(raw).hexdigest() != item["source_sha256"] or
                    hashlib.sha256(png).hexdigest() != item["preview_sha256"]):
                raise ValueError(f"{key}: original or approved image changed")
            src = np.asarray(Image.open(io.BytesIO(raw)).convert("RGBA"))
            hd = Image.open(io.BytesIO(png)).convert("RGBA")
            h, w = src.shape[:2]
            if hd.size != (4*w, 4*h) or not np.array_equal(
                    np.asarray(hd)[:, :, 3], src[:, :, 3].repeat(4, 0).repeat(4, 1)):
                raise ValueError(f"{key}: incorrect size or transparency")
            data = hd.tobytes("raw", "BGRA")
            if data not in images:
                images[data] = size
                size += len(data)
            stock = np.searchsorted(LEVELS, src, side="right").astype(np.uint8) * 17
            sig = signature(stock)
            if entries.setdefault(sig, images[data]) != images[data]:
                raise ValueError(f"{key}: ambiguous original")
            for value in sig[3][9:h]:
                if prefixes.setdefault(value, images[data]) != images[data]:
                    prefixes[value] = None
    out.parent.mkdir(parents=True, exist_ok=True)
    start = 8 + len(entries)*ENTRY.size
    with out.open("wb") as f:
        f.write(struct.pack("<4sI", b"MIC2", len(entries)))
        for (tag, w, h, hashes), offset in sorted(entries.items()):
            # Two weapons may have identical top rows. Keep those cuts stock.
            safe = [v if prefixes.get(v) == offset else 0 for v in hashes]
            if not safe[h-1]:
                raise ValueError("Ambiguous full thumbnail")
            f.write(ENTRY.pack(tag, w, h, start + offset, *safe))
        for data in images:
            f.write(data)
    print(f"{len(items)} thumbnails, {len(images)} images, {len(entries)} signatures, {out.stat().st_size} bytes")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("approved", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    pack(args.archive, args.approved, args.out)
