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


# GameOS channel thresholds measured against the campaign strip on two
# pilot profiles. Every second green boundary is a red/blue boundary.
RAMPS = (
    (6, 11, 16, 21, 25, 30, 34, 38, 43, 47, 51, 55, 60, 64, 68, 72,
     76, 80, 84, 88, 92, 96, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136,
     140, 144, 147, 151, 155, 159, 163, 167, 170, 174, 178, 182, 186, 189, 193, 197,
     201, 204, 208, 212, 216, 219, 223, 227, 231, 234, 238, 242, 245, 249, 253),
    (5, 9, 14, 18, 22, 26, 30, 35, 39, 43, 47, 51, 55, 59, 63, 67,
     71, 75, 79, 83, 87, 91, 95, 99, 103, 107, 111, 115, 119, 123, 127, 131,
     135, 139, 143, 147, 151, 155, 159, 163, 167, 171, 175, 178, 182, 186, 190, 194,
     198, 202, 206, 210, 214, 218, 221, 225, 229, 233, 237, 241, 245, 249, 253),
)


def rgb565(frame, ramp):
    pixels = np.full_like(frame, 255)
    for channel, levels in enumerate((ramp[1::2], ramp, ramp[1::2])):
        value = np.searchsorted(levels, frame[:, :, channel], side="right")
        # Match Expand() in d3d11_render.cpp.
        pixels[:, :, channel] = (value * 255 + len(levels) // 2) // len(levels)
    return pixels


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


def pack(archive, approved, out, command_portraits=None):
    items = json.loads((approved / "selection.json").read_text(encoding="utf-8"))
    members = {m.name: m for m in vbd.members(archive)}
    entries, images, prefixes = {}, {}, {}
    size = 0
    if len({i["key"] for i in items}) != 277 or len(items) != 277:
        raise ValueError("Expected the 277 approved thumbnails")
    sources = [(approved, item) for item in items]
    if command_portraits:
        extra = json.loads((command_portraits / "selection.json").read_text(encoding="utf-8"))
        expected = {"Spectre-port": "002729", "Castle-port": "533161"}
        if len(extra) != 2 or {i["key"]: i["pilot_id"] for i in extra} != expected:
            raise ValueError("Expected Spectre and Castle with their original IDs")
        for item in extra:
            if item["source"] != "mercsshellscripts\\graphics\\" + item["key"] + ".tga":
                raise ValueError(f"Unexpected portrait source for {item['key']}")
            sources.append((command_portraits, item))
    with archive.open("rb") as f:
        for folder, item in sources:
            key = item["key"]
            raw = vbd.read_member(archive, members[item["source"]], f)
            png = (folder / (key + ".png")).read_bytes()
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
            # These two standalone portraits share one image per pilot across
            # the normal list conversion and both opaque deployment uploads.
            variants = [stock]
            if folder == command_portraits:
                variants.extend(rgb565(src, ramp) for ramp in RAMPS)
            for pixels in variants:
                sig = signature(pixels)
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
    print(f"{len(sources)} thumbnails, {len(images)} images, {len(entries)} signatures, {out.stat().st_size} bytes")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("approved", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--command-portraits", type=Path, help="Reviewed Spectre and Castle selection folder")
    args = parser.parse_args()
    pack(args.archive, args.approved, args.out, args.command_portraits)
