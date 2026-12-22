"""Build local 4x MechLab / market icon previews for review (#189)."""

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import subprocess

import numpy as np
from PIL import Image, ImageFilter

import build
import vbd


ICON = re.compile(r"mercsshellscripts\\(?:mechpaks\\)?mechbay\\graphics\\"
                  r"(weapon|mech|personnel)_(\d+)\.tga", re.I)
PROPS = "de67d25ab75aebab111265f0d9fb8abd149825d3898456de7e081b5af179a2aa"
S = build.SCALE
PAD = build.PAD


def prepare(archive, work, weapons_only=False):
    with archive.open("rb") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != PROPS:
            raise ValueError("Expected the 3.1c RESOURCE/props.mw4")
    items = []
    with archive.open("rb") as f:
        for member in vbd.members(archive):
            match = ICON.fullmatch(member.name)
            if not match:
                continue
            group, number = match.groups()
            if weapons_only and group.lower() != "weapon":
                continue
            raw = vbd.read_member(archive, member, f)
            key = Path(member.name.replace("\\", "/")).stem.lower()
            if "mechpaks" in member.name.lower():
                key = "mp_" + key
            src = Image.open(io.BytesIO(raw)).convert("RGBA")
            src.save(work / "original" / (key + ".png"))
            pixels = np.asarray(src)
            rgb = build.bleed(pixels[:, :, :3], pixels[:, :, 3])
            # Each cell has its own context. Never pad an icon with part of its neighbour.
            padded = np.pad(rgb, ((PAD, PAD), (PAD, PAD), (0, 0)), mode="edge")
            Image.fromarray(np.rint(padded).astype(np.uint8)).save(work / "in" / (key + ".png"))
            items.append(dict(key=key, group=group.lower(), number=int(number),
                              source=member.name, sha256=hashlib.sha256(raw).hexdigest(),
                              width=src.width, height=src.height))
    if not items or len({item["key"] for item in items}) != len(items):
        raise ValueError("Empty or ambiguous icon list")
    return sorted(items, key=lambda i: (i["group"], i["number"], i["key"]))


def upscale_weapons(work, gpu):
    """Use the line-art weights with the eight flip/rotation passes averaged."""
    engine = Path(os.environ.get("REALESRGAN_DIR", r"C:\tools\realesrgan-ncnn-vulkan")).resolve()
    (work / "out").mkdir()
    args = [engine / "realesrgan-ncnn-vulkan.exe", "-i", work / "in", "-o", work / "out",
            "-n", "realesrgan-x4plus-anime", "-s", str(S), "-f", "png", "-j", "2:4:2", "-x"]
    if gpu is not None:
        args.extend(["-g", str(gpu)])
    subprocess.run(args, cwd=engine, check=True)


def finish(work, item, strong=False):
    name = item["key"] + ".png"
    src = Image.open(work / "original" / name).convert("RGBA")
    w, h = src.size
    hi = (w * S, h * S)
    with Image.open(work / "out" / name) as result:
        if result.size != ((w + 2 * PAD) * S, (h + 2 * PAD) * S):
            raise ValueError(f"Unexpected upscaler output for {name}")
        edge = PAD * S
        ai = np.array(result.convert("RGB").crop((edge, edge, edge + hi[0], edge + hi[1])))
    rgb = np.asarray(src.convert("RGB"))
    alpha = np.asarray(src.getchannel("A"))
    # Restore source luminance and colour per texel. The model contributes
    # subpixel detail, never the text, original borders or opacity mask.
    original = np.repeat(np.repeat(rgb, S, axis=0), S, axis=1)
    group = item["group"]
    if group == "weapon":
        if strong:
            # Limit sharpening to the artwork. Do this before restoring the
            # small bitmap lettering so the filter cannot distort the codes.
            ai = np.array(Image.fromarray(ai).filter(
                ImageFilter.UnsharpMask(radius=2, percent=85, threshold=3)))
        ai[-11*S:] = original[-11*S:]  # weapon code
        ai[:10*S, :10*S] = original[:10*S, :10*S]  # Clan marker
    elif group == "personnel":
        ai[:, -10*S:] = original[:, -10*S:]  # vertical ID
    else:
        for side in (slice(0, S*2), slice(-S*2, None)):
            ai[side] = original[side]
            ai[:, side] = original[:, side]
    blocks = ai.astype(np.float32).reshape(h, S, w, S, 3)
    delta = rgb.astype(np.float32) - blocks.mean(axis=(1, 3))
    # Keep as much line smoothing as possible within the pack's shrink limit.
    # Correct smoothly first, so outlines don't acquire a 4x4 block pattern.
    if strong and group == "weapon":
        delta[alpha == 0] = 0
        smooth = np.stack([np.asarray(Image.fromarray(c).resize(hi, Image.Resampling.BICUBIC))
                           for c in delta.transpose(2, 0, 1)], axis=-1)
        smooth[-11*S:] = 0
        smooth[:10*S, :10*S] = 0
        blocks += smooth.reshape(blocks.shape) * 0.48
        # Keep the model away from the key colour hidden under the frame.
        # Fade into the untouched label bands and corner instead of leaving
        # a hard seam. Support weapons have a second code above the picture.
        y, x = np.indices((h, w))
        distance = np.minimum.reduce([x, w-1-x, y, h-11-y, np.maximum(x, y)-9])
        if h in (52, 62, 72):
            distance = np.minimum(distance, y-13)
        weight = np.clip(distance / 3, 0, 1).astype(np.float32)[:, None, :, None, None]
        blocks[:] = blocks * weight + original.reshape(blocks.shape) * (1-weight)
        delta = rgb.astype(np.float32) - blocks.mean(axis=(1, 3))
        corrections = (0, 0.15, 0.3, 0.45, 0.6, 0.75, 0.9, 1.0)
    else:
        corrections = (0.82,)
    for amount in corrections:
        corrected = blocks + delta[:, None, :, None, :] * amount
        enhanced = np.clip(corrected.reshape(ai.shape).round(), 0, 255).astype(np.uint8)
        err = build.shrink_error(enhanced, rgb, alpha)
        if err <= build.SHRINK_LIMIT:
            break
    if strong:
        item["correction"] = amount
    item["fallback"] = err > build.SHRINK_LIMIT
    if item["fallback"]:
        enhanced = original
    item["error"] = round(build.shrink_error(enhanced, rgb, alpha), 3)
    image = Image.fromarray(enhanced)
    image.putalpha(src.getchannel("A").resize(hi, Image.Resampling.NEAREST))
    image.save(work / "preview" / name)


def gallery(work, items):
    template = Path(__file__).with_name("menu_icons.html").read_text(encoding="utf-8")
    # Avoid file:// fetch restrictions when the gallery is opened directly.
    catalog = json.dumps(items, separators=(",", ":")).replace("<", "\\u003c")
    (work / "index.html").write_text(template.replace("/*ICON_DATA*/[]", catalog), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game", type=Path)
    parser.add_argument("work", type=Path, help="New local directory under artifacts")
    parser.add_argument("--gpu", type=int)
    parser.add_argument("--strong-weapons", action="store_true",
                        help="Build just weapon icons using the line-art 4x model")
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    for folder in ("original", "in", "preview"):
        (work / folder).mkdir()
    items = prepare(args.game / "RESOURCE" / "props.mw4", work, args.strong_weapons)
    if args.strong_weapons:
        upscale_weapons(work, args.gpu)
    else:
        build.cmd_upscale(str(work), args.gpu)
    for item in items:
        finish(work, item, args.strong_weapons)
    (work / "icons.json").write_text(json.dumps(items, indent=2), encoding="utf-8")
    gallery(work, items)
    print(f"{len(items)} previews, {sum(i['fallback'] for i in items)} stock fallbacks")


if __name__ == "__main__":
    main()
