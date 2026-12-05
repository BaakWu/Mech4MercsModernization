"""Terrain compositing data for the upscaled pack (issue #69).

    compost.py <game dir> <work dir> <pack dir> --map eaton01 [--texconv PATH] [--model PATH]

The ground near the camera is not drawn from the baked terrain pages but
composited by the game at run time (options.ini compositing=3, the game's
"Compost" library): for each tile of a 32 x 32 grid over the map, 128 or
256 px, from the map's Compost layers (textures\\composttexture\\*.bid) as
the map's .fgd lists them. The pack cannot match those tiles by their
pixels, so the hook composites them again on the GPU at 4x from upscaled
layers (src/hook/hdtex_pack.cpp, d3d11_render.cpp ComposeTerrain). This
writes what it needs into <pack>\\compost\\<map>\\:

    compost.txt   the recipe (format below)
    c<i>.dds      colour layers, upscaled 4x (the pack's method: the detail
                  model, fine detail x1.2, shrink-back check), BC7, mips
    m<i>.dds      masks and the lightmap as they are (BGRA8)

Measured on eaton01 (2026-12-04; 30 tiles the game composited, dumped with
[debug] tex_dump, rebuilt within 4-5 / 255 on average):
  - tile (tx, ty) covers map units [tx*256, tx*256+256) of 8192 (both axes),
    the same block as 64 px of the level-1 page mosaic (correlation 0.996 to
    1.000; rows top first as the page);
  - the .fgd's placed list is drawn in order: the background colour, then
    each entry: colour (repeating once per 256 units) blended over by its
    mask (linear: c = c * (1 - m) + colour * m); map-wide entries (flag 4)
    sample their mask over the whole map, half a texel in; patches stretch
    theirs over size * 256 units from their (x, y) corner;
  - then times the lightmap (map-wide, half a texel in) and a per-map tint
    (fitted here against the baked pages, which hold the same blend);
  - every .bid level is stored with a 1-texel border ((w+2) x (h+2)).

compost.txt:
    map <name>
    size <units across the map> <tiles across>
    tint <r> <g> <b>
    pic <i> <file> <kind: colour|mask|light>
    bg <colour pic>
    layer <colour pic> <mask pic> <x0> <y0> <x1> <y1> <mask offset, texels> <mask size>
        (the mask spans x0..x1, y0..y1 map units; map-wide: the whole map)
    light <pic> <mask offset> <size>
    sig <tx> <ty> <hex: 8 x 8 RGB of the baked page block, rows top first>
"""

import argparse
import os
import re
import struct
import subprocess
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build  # noqa: E402
import vbd  # noqa: E402

MAP_UNITS = 8192
TILES = 32
TILE_UNITS = MAP_UNITS // TILES
MASK_OFFSET = 0.5
SIG = 8


def read_archive(game, name):
    arc = os.path.join(game, "RESOURCE", "MAPS", name + ".mw4")
    out = {}
    with open(arc, "rb") as f:
        for m in vbd.members(arc):
            low = m.name.lower()
            if not (low.endswith(".bid") or low.endswith(".fgd") or low.endswith(".tcf")):
                continue
            f.seek(m.offset)
            if f.read(6) == b"secure":
                continue
            out[low.replace("/", "\\")] = vbd.read_member(arc, m, f)
    return out


def tcf(text):
    pics = {}
    for blk in re.findall(r"\[(\d+)\]\s*Name=(\S+)\s*Type=(\d+)\s*Width=(\d+)\s*Height=(\d+)", text):
        pics[blk[1].lower()] = (int(blk[2]), int(blk[3]), int(blk[4]))
    return pics


def bid(raw, typ, w, h):
    """Level 0 without its border: RGB float32 0..1 (Type 1, ARGB1555) or grey float32."""
    w2, h2 = w + 2, h + 2
    if typ == 1:
        px = np.frombuffer(raw[:w2 * h2 * 2], "<u2").reshape(h2, w2).astype(np.uint32)[1:-1, 1:-1]
        return np.dstack([((px >> 10) & 31) / 31.0, ((px >> 5) & 31) / 31.0, (px & 31) / 31.0]).astype(np.float32)
    return (np.frombuffer(raw[:w2 * h2], np.uint8).reshape(h2, w2)[1:-1, 1:-1] / 255.0).astype(np.float32)


def fgd(d):
    """(features {name: dict}, placed [(name, x, y, flag)]); layout in the module docstring of
    the scratch notes: version 6 (eaton01)."""
    pos = 0

    def u32():
        nonlocal pos
        v = struct.unpack_from("<I", d, pos)[0]
        pos += 4
        return v

    def sstr(nul):
        nonlocal pos
        n = u32()
        s = d[pos:pos + n].decode("latin1")
        pos += n + (1 if nul and n else 0)
        return s

    if u32() != 6:
        raise ValueError("unknown .fgd version")
    feats = {}
    for _ in range(u32()):
        u32()
        name = sstr(False)
        blk = d[pos:pos + 33]
        pos += 33
        colour = sstr(True)
        mask = sstr(True)
        pos += 8
        kind, a, b = struct.unpack_from("<3I", d, pos)
        pos += 12
        feats[name] = dict(size=(struct.unpack_from("<I", blk, 2)[0], struct.unpack_from("<I", blk, 6)[0]),
                           colour=colour.lower(), mask=mask.lower(), kind=kind)
    hdr = struct.unpack_from("<5I", d, pos)
    pos += 20
    if hdr[2] != TILES or hdr[3] != TILES:
        raise ValueError(f"unexpected grid {hdr}")
    placed = []
    for _ in range(hdr[4]):
        u32()
        name = sstr(True)
        x, y, flag = struct.unpack_from("<3H", d, pos)
        pos += 14
        placed.append((name, x, y, flag))
    return feats, placed


def recipe(feats, placed):
    """[(kind, colour, mask, x0, y0, x1, y1)] in drawing order; the light last."""
    out, light = [], None
    for name, x, y, flag in placed:
        f = feats[name]
        if name == "background" or (not f["mask"] and f["kind"] != 0):
            out.append(("bg", f["colour"], None, 0, 0, MAP_UNITS, MAP_UNITS))
        elif f["kind"] == 0:
            light = ("light", f["colour"], None, 0, 0, MAP_UNITS, MAP_UNITS)
        elif flag & 4:
            out.append(("layer", f["colour"], f["mask"], 0, 0, MAP_UNITS, MAP_UNITS))
        else:
            sx, sy = f["size"][0] * TILE_UNITS, f["size"][1] * TILE_UNITS
            out.append(("layer", f["colour"], f["mask"], x, y, x + sx, y + sy))
    if light:
        out.append(light)
    return out


def sample(a, mx, my, wrap):
    import cv2
    border = cv2.BORDER_WRAP if wrap else cv2.BORDER_REPLICATE
    return cv2.remap(a, (mx - 0.5).astype(np.float32), (my - 0.5).astype(np.float32), cv2.INTER_LINEAR,
                     borderMode=border)


def compose(pics, steps, tx, ty, n, tint=(1, 1, 1)):
    """The game's blend of tile (tx, ty) at n x n (numpy; for the tint fit and checks)."""
    p = (np.arange(n) + 0.5) / n * TILE_UNITS
    wx, wy = np.meshgrid(tx * TILE_UNITS + p, ty * TILE_UNITS + p)
    c = np.zeros((n, n, 3), np.float32)
    for kind, colour, mask, x0, y0, x1, y1 in steps:
        if x1 <= tx * TILE_UNITS or x0 >= (tx + 1) * TILE_UNITS or y1 <= ty * TILE_UNITS or y0 >= (ty + 1) * TILE_UNITS:
            continue
        col = pics[colour]
        if kind == "light":
            s = col.shape[0]
            c = c * sample(col, wx / MAP_UNITS * s + MASK_OFFSET, wy / MAP_UNITS * s + MASK_OFFSET, False)
            continue
        cs = col.shape[0]
        layer = sample(col, wx / TILE_UNITS * cs, wy / TILE_UNITS * cs, True)
        if kind == "bg":
            c = layer
            continue
        m = pics[mask]
        ms = m.shape[0]
        u, v = (wx - x0) / (x1 - x0), (wy - y0) / (y1 - y0)
        off = MASK_OFFSET if (x1 - x0) == MAP_UNITS else 0.0
        w = sample(m, u * ms + off, v * ms + off, False)
        w = w * ((u >= 0) & (u < 1) & (v >= 0) & (v < 1))
        c = c * (1 - w[..., None]) + layer * w[..., None]
    return c * np.asarray(tint, np.float32)


def upscale_colour(model, img, boost=1.2):
    """4x of a repeating colour layer (wrap padding), then the fine-detail boost (0: none; the
    pack's 'Mechs use 1.2, on sand it read as speckle, owner 2026-12-04); the shrink-back check
    falls back to plain, then to Lanczos."""
    import torch
    pad = build.PAD
    src8 = np.clip(img * 255 + 0.5, 0, 255).astype(np.uint8)
    x = np.pad(src8, ((pad, pad), (pad, pad), (0, 0)), mode="wrap")
    t = torch.from_numpy(x).permute(2, 0, 1)[None].cuda().to(torch.bfloat16) / 255
    with torch.no_grad():
        o = model(t)[0].float().clamp(0, 1).permute(1, 2, 0).cpu().numpy() * 255
    o = o[pad * 4:-pad * 4, pad * 4:-pad * 4]
    for c in ([build.boost_detail(o, (boost, 2.0))] if boost else []) + [o]:
        cand = np.clip(c + 0.5, 0, 255).astype(np.uint8)
        if build.shrink_error(cand, src8, None) <= build.SHRINK_LIMIT:
            return cand
    h, w = src8.shape[:2]
    return np.asarray(Image.fromarray(src8).resize((w * 4, h * 4), Image.LANCZOS))


def write_bgra(path, grey_or_rgb):
    a = np.clip(grey_or_rgb * 255 + 0.5, 0, 255).astype(np.uint8)
    if a.ndim == 2:
        a = np.dstack([a, a, a])
    rgba = np.dstack([a, np.full(a.shape[:2], 255, np.uint8)])
    build.write_dds_bgra(path, [rgba])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("game")
    ap.add_argument("work")
    ap.add_argument("pack")
    ap.add_argument("--map", required=True)
    ap.add_argument("--texconv", default=os.environ.get("TEXCONV", "texconv.exe"))
    ap.add_argument("--model", default=build.DETAIL_MODEL)
    ap.add_argument("--boost", type=float, default=0.0, help="fine-detail boost of the colour layers (0: none)")
    a = ap.parse_args()
    name = a.map.lower()
    files = read_archive(a.game, name)
    pics_meta = tcf(files["textures\\composttexture\\" + name + ".index.tcf"].decode("latin1"))
    feats, placed = fgd(files["maps\\" + name + "\\" + name + ".fgd"])
    steps = recipe(feats, placed)
    used = sorted({s[1] for s in steps} | {s[2] for s in steps if s[2]})
    pics = {}
    for p in used:
        typ, w, h = pics_meta[p]
        pics[p] = bid(files["textures\\composttexture\\" + p + ".bid"], typ, w, h)
    out = os.path.join(a.pack, "compost", name)
    os.makedirs(out, exist_ok=True)

    # The tint: the baked level-1 pages hold the same blend (64 px a tile).
    man = build._manifest(a.work)
    page = build.mosaic_src(a.work, man["mosaics"][name + "_L1"]).astype(np.float32) / 255
    bs = page.shape[0] // TILES
    rng = np.random.default_rng(69)
    tiles = [tuple(t) for t in rng.integers(0, TILES, (24, 2))]
    num, den = np.zeros(3), np.zeros(3)
    for tx, ty in tiles:
        c = compose(pics, steps, tx, ty, 256)
        c = np.asarray(Image.fromarray(np.clip(c * 255, 0, 255).astype(np.uint8)).resize((bs, bs), Image.BOX),
                       np.float32) / 255
        g = page[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs]
        num += (c * g).reshape(-1, 3).sum(0)
        den += (c * c).reshape(-1, 3).sum(0)
    tint = num / den
    err = []
    for tx, ty in tiles[:6]:
        c = compose(pics, steps, tx, ty, 256, tint)
        c = np.asarray(Image.fromarray(np.clip(c * 255, 0, 255).astype(np.uint8)).resize((bs, bs), Image.BOX),
                       np.float32) / 255
        err.append(np.abs(c - page[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs]).mean() * 255)
    print(f"tint {tint.round(3)}, against the pages {np.mean(err):.2f} / 255")

    # Pictures: colour layers upscaled, masks and light as they are.
    import torch
    torch.backends.cudnn.enabled = False
    from spandrel import ModelLoader
    model = ModelLoader().load_from_file(a.model).model.cuda().eval().to(torch.bfloat16)
    index, lines, todo_bc7 = {}, [], []
    for i, p in enumerate(used):
        typ = pics_meta[p][0]
        is_light = any(s[0] == "light" and s[1] == p for s in steps)
        is_colour = typ == 1 and not is_light
        if is_colour:
            fn = f"c{i}.dds"
            png = os.path.join(out, f"c{i}.png")
            Image.fromarray(upscale_colour(model, pics[p], a.boost)).save(png)
            todo_bc7.append(png)
            kind = "colour"
        else:
            fn = f"m{i}.dds"
            write_bgra(os.path.join(out, fn), pics[p])
            kind = "light" if is_light else "mask"
        index[p] = i
        lines.append(f"pic {i} {fn} {kind}")
        print(f"  {fn} {p} ({kind})", flush=True)
    if todo_bc7:
        subprocess.run([a.texconv, "-nologo", "-y", "-f", "BC7_UNORM", "-m", "0", "-wrap", "-dx10", "-o", out]
                       + todo_bc7, check=True, stdout=subprocess.DEVNULL)
        for png in todo_bc7:
            os.remove(png)
    body = [f"map {name}", f"size {MAP_UNITS} {TILES}", "tint %.4f %.4f %.4f" % tuple(tint)] + lines
    for kind, colour, mask, x0, y0, x1, y1 in steps:
        if kind == "bg":
            body.append(f"bg {index[colour]}")
        elif kind == "light":
            body.append(f"light {index[colour]} {MASK_OFFSET} {pics[colour].shape[0]}")
        else:
            off = MASK_OFFSET if (x1 - x0) == MAP_UNITS else 0.0
            body.append(f"layer {index[colour]} {index[mask]} {x0} {y0} {x1} {y1} {off} {pics[mask].shape[0]}")
    for ty in range(TILES):
        for tx in range(TILES):
            blk = page[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs]
            s = np.asarray(Image.fromarray(np.clip(blk * 255 + 0.5, 0, 255).astype(np.uint8)).resize((SIG, SIG), Image.BOX))
            body.append(f"sig {tx} {ty} {s.tobytes().hex()}")
    with open(os.path.join(out, "compost.txt"), "w") as f:
        f.write("# MW4 terrain compositing (issue #69), tools/hdtextures/compost.py\n")
        f.write("\n".join(body) + "\n")
    print(f"{out}: {len(used)} pictures, {len(steps)} steps")


if __name__ == "__main__":
    main()
