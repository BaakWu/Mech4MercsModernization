"""Terrain compositing data for the upscaled pack (issues #69 and #81).

    compost.py <game dir> <work dir> <pack dir> --map eaton01 [--texconv PATH] [--model PATH]

The ground near the camera is not drawn from the baked terrain pages but
composited by the game at run time (options.ini compositing=3, the game's
"Compost" library): for each tile of the map's compost grid (every map
8x8..32x32 tiles across, 256 units a tile; issue #81), 128 or 256 px, from
the map's Compost layers (textures\\composttexture\\*.bid) as the map's
.fgd (version 6) lists them. A map's layers can live in any map archive
(shared roads, tarmac, craters; e.g. crater01.bid is carried by twenty
archives and arctic05.mw4 is only a texture pack), so every map archive is
searched, the map's own first. The pack cannot match those tiles by their
pixels, so the hook composites them again on the GPU at 4x from upscaled
layers (src/hook/hdtex_pack.cpp, d3d11_render.cpp ComposeTerrain). This
writes what it needs into <pack>\\compost\\<map>\\:

    compost.txt   the recipe (format below)
    c<i>.dds      colour layers, upscaled 4x (the detail model, fine
                  detail x1.2, shrink-back check), BC7, mips
    m<i>.dds      masks and the lightmap as they are (BGRA8)

Measured on eaton01 (2026-12-04; 30 tiles the game composited, dumped with
[debug] tex_dump, rebuilt within 4-5 / 255 on average) and fitted against
every map's baked pages (2026-12-08, `recipe` lists the rules):
  - tile (tx, ty) covers map units [tx*256, tx*256+256) (the same block as
    64 px of the level-1 page mosaic; rows top first as the page);
  - the background, then the features in the feature list's order, each
    colour blended over by its mask (linear: c = c * (1 - m) + colour * m),
    unmasked pieces overwriting their rect, pictures cut by their alpha;
  - then times the lightmap (map-wide, half a texel in) and a per-map tint
    (fitted here against the baked pages, which hold the same blend);
  - every .bid level is stored with a 1-texel border ((w+2) x (h+2)), the
    level-0 picture first (a .bid holds the mip chain after it).

.tcf picture types (the game's Compost library; 1 and 3 verified on
eaton01; 2 checked against the tint fit on ruin03, issue #81):
  1  ARGB1555 colour (5-5-5), with mips   2  RGBA4444 colour, with mips
  3  grey 8-bit, no mips                  5  grey 8-bit, with mips

compost.txt:
    map <name>
    size <units across the map> <tiles across>
    tint <r> <g> <b>
    offset <r> <g> <b>   added after the tint (0..1)
    match 1              the hook takes each tile's broad colour from the
                         game's own tile (reduced to 64 px) and only the fine
                         detail from the rebuild (d3d11_render.cpp ps_tmatch;
                         trop01 2026-12-09: the map-wide tint turned gravel
                         grey-green). Approved maps have none.
    pic <i> <file> <kind: colour|mask|light>
    step <kind> <colour pic> <mask pic or -1> <x0> <y0> <x1> <y1> <mx0> <my0> <mx1> <my1>
         <cox> <coy> <cpx> <cpy> <flags> <mask offset, uv>
        kind 0 background, 1 layer, 3 piece, 4 picture, 5 piece multiplied in,
        7 piece added, 8 picture multiplied in; x0..y1 the rect
        drawn, mx0..my1 the mask's (picture's) rect, co/cp the colour's
        origin and repeat (map units); flags 1/2 colour mirrored x/y, 4/8
        mask mirrored x/y, 16 cut by alpha
    light <pic> <mask offset> <size>
    (older recipes: 'bg <colour pic>' and 'layer <colour> <mask> x0 y0 x1 y1
    <offset, texels> <mask size>', every colour repeating once per 256 units)
    sig <tx> <ty> <hex: 8 x 8 RGB of the baked page block, rows top first>
"""

import argparse
import json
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

TILE_UNITS = 256
MASK_OFFSET = 0.5
SIG = 8


def archive_index(game):
    """{lowercased member name: (archive name, member)} of every Compost
    texture and .fgd of every map archive, the first archive that carries
    the name (a map's own archive is re-read by read_members and wins)."""
    maps_dir = os.path.join(game, "RESOURCE", "MAPS")
    out = {}
    for f in sorted(os.listdir(maps_dir)):
        if not f.lower().endswith(".mw4"):
            continue
        arc = os.path.join(maps_dir, f)
        try:
            ms = vbd.members(arc)
        except Exception as e:  # noqa: BLE001
            print(f"  {f}: {e}", file=sys.stderr)
            continue
        with open(arc, "rb") as fh:
            for m in ms:
                low = m.name.lower().replace("/", "\\")
                if not (low.startswith("textures\\composttexture\\") or
                        (low.startswith("maps\\") and low.endswith(".fgd"))):
                    continue
                fh.seek(m.offset)
                if fh.read(6) == b"secure":
                    continue
                out.setdefault(low, (f[:-4], m))
    return out


def read_members(game, name, wanted, index):
    """{lowercased member name: bytes}: the map's own archive first (its
    copies of the shared layers win), then the other archives; a map whose
    data lives inside another archive (gladp02 in gladiatorpit2terrain.mw4)
    is read from the archive that carries each member."""
    out = {}
    own = os.path.join(game, "RESOURCE", "MAPS", name + ".mw4")
    if os.path.isfile(own):
        with open(own, "rb") as f:
            for m in vbd.members(own):
                low = m.name.lower().replace("/", "\\")
                if low not in wanted:
                    continue
                f.seek(m.offset)
                if f.read(6) == b"secure":
                    continue
                out[low] = vbd.read_member(own, m, f)
    for low in wanted:
        if low in out or low not in index:
            continue
        arc = os.path.join(game, "RESOURCE", "MAPS", index[low][0] + ".mw4")
        with open(arc, "rb") as f:
            out[low] = vbd.read_member(arc, index[low][1], f)
    # Loose files under Content\ (base_22's layers and its picture list are
    # not in any archive: Content\Textures\CompostTexture\).
    for low in wanted:
        if low in out:
            continue
        loose = os.path.join(game, "Content", *low.split("\\"))
        if os.path.isfile(loose):
            with open(loose, "rb") as f:
                out[low] = f.read()
    return out


def tcf(text):
    pics = {}
    # Names can hold spaces ('v ash', 'cracked mud': trop01, hesp02).
    for blk in re.findall(r"\[(\d+)\]\s*Name=([^\r\n]+?)[ \t]*\r?\n\s*Type=(\d+)\s*Width=(\d+)\s*Height=(\d+)", text):
        pics[blk[1].lower()] = (int(blk[2]), int(blk[3]), int(blk[4]))
    return pics


def bid(raw, typ, w, h, alpha=False):
    """Level 0 without its border: float32 0..1. Type 1 ARGB1555 (5-5-5;
    with alpha: a fourth channel, the 1-bit alpha), type 2 RGBA4444 (red in
    the high nibble, alpha in the low), types 3 and 5 grey 8-bit (the mip chain follows level 0 in the .bid; only level
    0 is read)."""
    w2, h2 = w + 2, h + 2
    if typ == 1:
        px = np.frombuffer(raw[:w2 * h2 * 2], "<u2").reshape(h2, w2).astype(np.uint32)[1:-1, 1:-1]
        ch = [((px >> 10) & 31) / 31.0, ((px >> 5) & 31) / 31.0, (px & 31) / 31.0]
        if alpha:
            ch.append((px >> 15) & 1)
        return np.dstack(ch).astype(np.float32)
    if typ == 2:
        px = np.frombuffer(raw[:w2 * h2 * 2], "<u2").reshape(h2, w2).astype(np.uint32)[1:-1, 1:-1]
        # RGBA4444, red in the high nibble (2026-12-10, Styk - Peace Talks:
        # the median pieces are a green grass strip in a rounded alpha, the
        # craters brown scorch in a soft star; read before as a grey high byte
        # and a low-byte alpha they were flat grey under a noisy alpha, and
        # the owner saw washed-out grass and no scorch marks). Grey pictures
        # (train101's base roads) come out nearly as before.
        ch = [((px >> 12) & 15) / 15.0, ((px >> 8) & 15) / 15.0, ((px >> 4) & 15) / 15.0]
        if alpha:
            ch.append((px & 15) / 15.0)
        return np.dstack(ch).astype(np.float32)
    return (np.frombuffer(raw[:w2 * h2], np.uint8).reshape(h2, w2)[1:-1, 1:-1] / 255.0).astype(np.float32)


def fgd(d):
    """(features {name: dict}, placed [(name, x, y, flag)], tiles): version
    6; the grid is 8x8..32x32 tiles, 256 units a tile (hdr[1] is 8).
    A feature: name, a 33-byte block (size x, y: 16.16 fixed-point tiles,
    0x8000 = 0.5 tile = 128 units; bytes 17 and 21: k, the mask's map units
    a texel as 2^k), colour and mask picture names, 8 zero bytes, then kind
    (not used here), a (flags, below) and a hash. A placement: name, x, y
    (map units), flag (4: the mask spans the map), 8 zero bytes."""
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
        kind, a, _ = struct.unpack_from("<3I", d, pos)
        pos += 12
        sx, sy = struct.unpack_from("<2I", blk, 0)
        feats[name] = dict(colour=colour.lower(), mask=mask.lower(), kind=kind, a=a, order=len(feats),
                           k=(blk[17], blk[21]), units=(sx / 256.0, sy / 256.0))
    hdr = struct.unpack_from("<5I", d, pos)
    pos += 20
    tiles = hdr[2]
    if hdr[3] != tiles or tiles < 4 or tiles > 64 or hdr[1] != 8:
        raise ValueError(f"unexpected grid {hdr}")
    placed = []
    for _ in range(hdr[4]):
        u32()
        name = sstr(True)
        x, y, flag = struct.unpack_from("<3H", d, pos)
        pos += 14
        placed.append((name, x, y, flag))
    return feats, placed, tiles


# Step kinds (compost.txt 'step', the hook's ps_compost).
BG, LAYER, LIGHT, PATCH, PICTURE, MUL = 0, 1, 2, 3, 4, 5  # 6: the hook's ambient offset draw
ADD = 7  # a piece added onto the ground (a & 0x1C0 == 0x80: runway light strips)
PICMUL = 8  # a picture multiplied into the ground (base roads: a & 0xC0 == 0xC0)
GATE = 8.0  # / 255: a map whose composite misses its pages by more is drawn from its upscaled pages
# Step flags: colour mirrored in x / y, mask mirrored in x / y, cut by alpha.
F_CX, F_CY, F_MX, F_MY, F_ALPHA = 1, 2, 4, 8, 16


def recipe(feats, placed, units, meta):
    """Steps (dicts) in drawing order, the light last. Rules (issues #69 and
    #81; fitted against every map's baked pages, 2026-12-08):
      - the feature list's order (the map's layer stack: arctic03 lists
        'snow ... under', 'rock main', 'snow ... over'), each feature's
        placements in their own order;
      - a colour picture repeats every (its size in pixels) map units, one
        texel a unit (a 256 px layer once per 256-unit tile; 64 px city
        streets, 128 px tarmac and concrete more often), from the map's
        corner for map-wide layers (flag 4) and the background, from the
        piece's corner for every piece, masked or not (an unmasked one
        overwrites its rectangle);
      - a mask lies at 2^k units a texel from the feature's corner (map-wide
        with flag 4: from the map's corner); colsm01's 768 px dirt mask at
        8 units a texel spans 6144 of the map's 4096 units;
      - colour == mask: a picture at 2^k units a texel, multiplied in with
        a & 0xC0 == 0xC0 (talon02's bases, hesp03's base roads: near white,
        alpha 0), else cut by its own 1-bit alpha; with a & 0x4000 (or
        'light' in its name) the lightmap; desert07's background is such a
        picture, opaque;
      - the background is the feature named 'background' (its mask, a map
        colour picture on hesp03, is not used); else the unmasked feature
        the size of the map;
      - a bits 0 / 1 mirror the colour in x / y, bits 2 / 3 the mask."""
    out, light, bg = [], None, None
    for name, x, y, flag in sorted(placed, key=lambda p: feats[p[0]]["order"]):
        f = feats[name]
        sx, sy = f["units"]
        kx, ky = f["k"]
        a = f["a"]
        selfm = bool(f["mask"]) and f["mask"] == f["colour"]
        is_bg = name.lower() == "background"
        if is_bg and selfm and not a & 0x200:
            # A self-masked background is a picture of the whole map only with
            # a & 0x200 (desert02, desert07, gladp02, pyramids: 0x240, map
            # sized). carse01's (0x40, a 256 px sand texture) repeats like a
            # layer; stretched at 32 units a texel its grain became smooth
            # smears (owner 2026-12-10, Carse - Wolf Trial: "detail is lost";
            # against 42 of the game's tiles 5.2 -> 4.0 / 255, worst 8.7 -> 5.4).
            selfm = False
        if selfm and not is_bg and (a & 0x4000 or "light" in f["colour"]):
            light = dict(kind=LIGHT, colour=f["colour"], mask=None, x0=0, y0=0, x1=units, y1=units)
            continue
        cw, ch = meta[f["colour"]][1], meta[f["colour"]][2]
        flags = (F_CX if a & 1 else 0) | (F_CY if a & 2 else 0) | (F_MX if a & 4 else 0) | (F_MY if a & 8 else 0)
        s = dict(colour=f["colour"], mask=None, flags=flags, cox=0, coy=0, cpx=cw, cpy=ch, a=a,
                 macro=f["mask"] if is_bg and not selfm else None)
        if selfm:
            x0, y0 = (0, 0) if is_bg else (x, y)
            # a & 0xC0 == 0xC0: multiplied into the ground. Every such picture
            # (base roads and markings: hallor03, hesp03, talon02, eaton02's
            # Wernke base...) is near white with its lines dark and alpha 0;
            # cut by that alpha it drew nothing (owner, Halloran V - Escort,
            # 2026-12-09: "base doesn't stay with how it used to look").
            mul = not is_bg and (a & 0xC0) == 0xC0
            s.update(kind=PICMUL if mul else PICTURE, x0=x0, y0=y0, x1=x0 + (cw << kx), y1=y0 + (ch << ky))
            s.update(mx0=s["x0"], my0=s["y0"], mx1=s["x1"], my1=s["y1"])
            if not is_bg and not mul:
                s["flags"] |= F_ALPHA
        elif is_bg:
            s.update(kind=BG, x0=0, y0=0, x1=units, y1=units)
        elif not f["mask"]:
            # a & 0xC0 == 0xC0: an overlay multiplied into the ground (scorch
            # marks, skid marks, colsm01's fist; styk02 20.4 -> 12.3 / 255
            # against covering the ground with it, 2026-12-08).
            # a & 0x1C0 == 0x80: added onto the ground (the runway and taxi
            # light strips of eaton03 and swamp01, type 1, dots on black with
            # alpha 0: the baked pages show the dots on the tarmac, no black
            # box; owner 2026-12-09). Roads, craters and medians are 0x180,
            # type 2, cut by their alpha as before.
            mul = (a & 0xC0) == 0xC0
            add = (a & 0x1C0) == 0x80
            s.update(kind=MUL if mul else ADD if add else PATCH, x0=x, y0=y, x1=x + sx, y1=y + sy, cox=x, coy=y)
            if not mul and not add and meta[f["colour"]][0] == 2:
                s["flags"] |= F_ALPHA  # a type-2 piece is cut by its alpha (the low byte)
        else:
            x0, y0 = (0, 0) if flag & 4 else (x, y)
            x1, y1 = (units, units) if flag & 4 else (x + sx, y + sy)
            mw, mh = meta[f["mask"]][1], meta[f["mask"]][2]
            s.update(kind=LAYER, mask=f["mask"], x0=x0, y0=y0, x1=x1, y1=y1, mx0=x0, my0=y0,
                     mx1=x0 + (mw << kx), my1=y0 + (mh << ky),
                     moff=MASK_OFFSET if x1 - x0 == units else 0.0)
            if not flag & 4:
                # A masked piece's colour starts at the piece's corner too
                # (2026-12-09, against the game's own tiles on carps01:
                # 6.1 -> 4.5 / 255, worst 13.8 -> 6.0; against the pages
                # carps01 2.60 -> 1.76, thark01 2.18 -> 1.68, hesp03 2.66
                # -> 1.50, no map worse).
                s.update(cox=x, coy=y)
        if s["kind"] in (BG, PICTURE) and is_bg:
            bg = s
        else:
            out.append(s)
    # Unmasked features the size of the map besides the background
    # ('sand_red_overlay' on doneg01, 'desert02_cracks'; a & 0x80) are not in
    # the baked pages: left out (desert02 39.9 -> 9.1 / 255 against drawing
    # them over the map, 2026-12-08).
    # A type-2 one cut by its alpha stays, in its place in the feature list
    # (2026-12-10, doneg01's 'sand_red_overlay': left out only because the
    # old type-2 decode made it flat grey; with RGBA4444 against the pages
    # 4.32 -> 1.62 / 255, owner: Griffon Base's ground had lost its grain).
    if bg:
        out = [s for s in out if not (s["kind"] in (PATCH, MUL, ADD) and s["x1"] - s["x0"] >= units and
                                      s["y1"] - s["y0"] >= units and not s["flags"] & F_ALPHA)]
    if not bg:
        # No feature named 'background': the first unmasked one the size of
        # the map is it.
        for i, s in enumerate(out):
            if s["kind"] in (PATCH, ADD) and s["x1"] - s["x0"] >= units and s["y1"] - s["y0"] >= units:
                bg = dict(out.pop(i), kind=BG, cox=0, coy=0)
                break
    return ([bg] if bg else []) + out + ([light] if light else [])


def sample(a, mx, my, wrap):
    import cv2
    border = cv2.BORDER_WRAP if wrap else cv2.BORDER_REPLICATE
    return cv2.remap(a, (mx - 0.5).astype(np.float32), (my - 0.5).astype(np.float32), cv2.INTER_LINEAR,
                     borderMode=border)


def rgb(a):
    """A grey (2D) picture as three channels (other maps' lightmaps and
    masks are grey 8-bit; eaton01's light is colour)."""
    if a.ndim == 2:
        return np.dstack([a, a, a])
    return a


def compose(pics, steps, tx, ty, n, units, tint=(1, 1, 1), offset=(0, 0, 0)):
    """The game's blend of tile (tx, ty) at n x n (numpy; for the tint fit
    and checks; the hook's ps_compost does the same on the GPU)."""
    p = (np.arange(n) + 0.5) / n * TILE_UNITS
    wx, wy = np.meshgrid(tx * TILE_UNITS + p, ty * TILE_UNITS + p)
    c = np.zeros((n, n, 3), np.float32)
    for s in steps:
        col = pics[s["colour"]]
        h, w = col.shape[:2]
        if s["kind"] == LIGHT:
            c = c * sample(rgb(col)[..., :3], wx / units * w + MASK_OFFSET, wy / units * h + MASK_OFFSET, False)
            continue

        if s["x1"] <= tx * TILE_UNITS or s["x0"] >= (tx + 1) * TILE_UNITS or \
                s["y1"] <= ty * TILE_UNITS or s["y0"] >= (ty + 1) * TILE_UNITS:
            continue
        win = (wx >= s["x0"]) & (wx < s["x1"]) & (wy >= s["y0"]) & (wy < s["y1"])
        if s["kind"] in (PICTURE, PICMUL):
            u, v = (wx - s["mx0"]) / (s["mx1"] - s["mx0"]), (wy - s["my0"]) / (s["my1"] - s["my0"])
            u = 1 - u if s["flags"] & F_CX else u
            v = 1 - v if s["flags"] & F_CY else v
            # map-sized pictures half a texel in, as map-wide masks (desert07
            # 3.79 -> 3.15 / 255)
            po = MASK_OFFSET if s["x1"] - s["x0"] >= units else 0.0
            d = sample(rgb(col), u * w + po, v * h + po, False)
            if s["kind"] == PICMUL:
                c = np.where(win[..., None], c * d[..., :3], c)
                continue
            al = (d[..., 3] if s["flags"] & F_ALPHA and d.shape[2] > 3 else 1.0) * win
            c = c * (1 - al[..., None]) + d[..., :3] * al[..., None]
            continue
        # One texel a map unit, from the colour's origin.
        u, v = wx - s["cox"], wy - s["coy"]
        u = -u if s["flags"] & F_CX else u
        v = -v if s["flags"] & F_CY else v
        layer = sample(rgb(col)[..., :3], u * w / s["cpx"], v * h / s["cpy"], True)
        if s["kind"] == BG:
            c = layer
            continue
        if s["kind"] == PATCH:
            if s["flags"] & F_ALPHA and col.shape[2] > 3:
                al = sample(col[..., 3], u * w / s["cpx"], v * h / s["cpy"], True) * win
                c = c * (1 - al[..., None]) + layer * al[..., None]
            else:
                c = np.where(win[..., None], layer, c)
            continue
        if s["kind"] == MUL:
            c = np.where(win[..., None], c * layer, c)
            continue
        if s["kind"] == ADD:
            c = np.where(win[..., None], c + layer, c)
            continue
        m = pics[s["mask"]]
        m = m[..., 0] if m.ndim == 3 else m
        mh, mw = m.shape
        u, v = (wx - s["mx0"]) / (s["mx1"] - s["mx0"]), (wy - s["my0"]) / (s["my1"] - s["my0"])
        u = 1 - u if s["flags"] & F_MX else u
        v = 1 - v if s["flags"] & F_MY else v
        wgt = sample(m, u * mw + s["moff"], v * mh + s["moff"], False)
        wgt = wgt * win * (u >= 0) * (u < 1) * (v >= 0) * (v < 1)
        c = c * (1 - wgt[..., None]) + layer * wgt[..., None]
    return c * np.asarray(tint, np.float32) + np.asarray(offset, np.float32)


def map_error(pics, steps, tiles, units, page, tint, offset):
    """Mean absolute difference (0..255) of the whole map against its baked
    level-1 pages: every tile composited at twice the page block's size and
    boxed down to it (each tile with only the steps that reach it)."""
    TU = TILE_UNITS
    bs = page.shape[0] // tiles
    by_tile = [[[] for _ in range(tiles)] for _ in range(tiles)]
    for s in steps:
        if s["kind"] in (BG, LIGHT):
            for row in by_tile:
                for cell in row:
                    cell.append(s)
            continue
        for ty in range(max(0, int(s["y0"] // TU)), min(tiles - 1, int((s["y1"] - 1e-3) // TU)) + 1):
            for tx in range(max(0, int(s["x0"] // TU)), min(tiles - 1, int((s["x1"] - 1e-3) // TU)) + 1):
                by_tile[ty][tx].append(s)
    total = 0.0
    ours_sig, page_sig = [], []
    ours_img = np.zeros((tiles * bs, tiles * bs, 3), np.float32)
    cell = bs // SIG
    for ty in range(tiles):
        for tx in range(tiles):
            c = compose(pics, by_tile[ty][tx], tx, ty, bs * 2, units, tint, offset)
            c = np.clip(c.reshape(bs, 2, bs, 2, 3).mean((1, 3)), 0, 1)
            blk = page[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs]
            ours_img[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs] = c
            total += float(np.abs(c - blk).mean())
            ours_sig.append(c.reshape(SIG, cell, SIG, cell, 3).mean((1, 3)).ravel() * 255)
            page_sig.append(blk.reshape(SIG, cell, SIG, cell, 3).mean((1, 3)).ravel() * 255)
    ours_sig = np.array(ours_sig)
    return (total / (tiles * tiles) * 255, recognised(ours_sig, np.array(page_sig)), distinct(ours_sig),
            np.clip(ours_sig + 0.5, 0, 255).astype(np.uint8), ours_img)


def hook_recognised(sigs, tiles, seed=69):
    """The share of tiles the hook (hdtex_pack.cpp FindTerrain) recognises
    when the game's tile is our composite with +-1 noise (its 16-bit
    upload), visiting the tiles row by row: the best signature after a
    per-channel gain, at most 6; when the next is not 1.5 times worse, the
    look-alike (within 1.5 / 255 of the best) nearest the last tile
    recognised (within 8 tiles), else the best."""
    rng = np.random.default_rng(seed)
    n = len(sigs)
    ref = sigs.astype(np.float32)
    rm = ref.reshape(n, -1, 3).mean(1)
    last = None
    ok = 0
    for i in range(n):
        u = ref[i] + rng.uniform(-1, 1, ref[i].shape)
        um = u.reshape(-1, 3).mean(0)
        g = np.where(rm > 1, um / np.maximum(rm, 1e-6), 1.0)
        e = np.abs(u.reshape(-1, 3)[None] - ref.reshape(n, -1, 3) * g[:, None, :]).mean((1, 2))
        order = np.argsort(e)
        best = e[order[0]]
        pick = None
        if best <= 6.0:
            pick = order[0]
            if n > 1 and e[order[1]] < best * 1.5 and last is not None:
                close = np.nonzero(e <= best + 1.5)[0]
                d = (close % tiles - last % tiles) ** 2 + (close // tiles - last // tiles) ** 2
                if d.min() <= 64:
                    pick = close[np.argmin(d)]
        if pick is not None:
            last = pick
            # right if it is the tile, or a look-alike (its signature within 2)
            ok += int(pick == i or np.abs(ref[pick] - ref[i]).mean() <= 2.0)
    return ok / n


def distinct(sigs):
    """The share of tiles whose signature is at least 4 / 255 (the 16-bit
    upload's rounding and then some) from every other tile's after the
    per-channel gain: the hook can tell them apart."""
    n = len(sigs)
    m = sigs.reshape(n, -1, 3).mean(1)
    ok = 0
    for i in range(n):
        g = np.where(m > 1, m[i] / np.maximum(m, 1e-6), 1.0)
        e = np.abs(sigs[i].reshape(-1, 3)[None] - sigs.reshape(n, -1, 3) * g[:, None, :]).mean((1, 2))
        e[i] = 1e9
        ok += int(e.min() >= 4.0)
    return ok / n


def recognised(ours, pages):
    """The share of tiles the hook (hdtex_pack.cpp FindTerrain) would match to
    the right tile, our composite standing for the game's run-time tile: per
    candidate a gain per channel (the tiles' mean colours), the mean absolute
    difference of the 8 x 8 cells, taken when at most 6 and the next best at
    least 1.5 times worse."""
    n = len(ours)
    um = ours.reshape(n, -1, 3).mean(1)
    pm = pages.reshape(n, -1, 3).mean(1)
    ok = 0
    for i in range(n):
        g = np.where(pm > 1, um[i] / np.maximum(pm, 1e-6), 1.0)
        e = np.abs(ours[i].reshape(-1, 3)[None] - pages.reshape(n, -1, 3) * g[:, None, :]).mean((1, 2))
        order = np.argsort(e)
        best, second = e[order[0]], e[order[1]] if n > 1 else 1e9
        ok += int(order[0] == i and best <= 6.0 and second >= best * 1.5)
    return ok / n


def pin_to_original(c, src8, wrap=True):
    """c (4x, float 0..255) with the original's broad shading put back: c
    plus the original less c scaled back, scaled up again (bilinear). The
    boost's fine detail stays; what it changed at the original's resolution
    goes, so the result scales back to the original (owner 2026-12-10,
    Tharkad - Resupply: the gravel 'could be better detailed', its boost
    capped at 0.6 by the shrink-back check)."""
    h, w = src8.shape[:2]
    back = np.asarray(Image.fromarray(np.clip(c + 0.5, 0, 255).astype(np.uint8)).resize((w, h), Image.BOX),
                      np.float32)
    diff = src8.astype(np.float32) - back
    p = 2
    diff = np.pad(diff, ((p, p), (p, p), (0, 0)), mode="wrap" if wrap else "edge")
    up = np.stack([np.asarray(Image.fromarray(np.ascontiguousarray(diff[..., k]), "F").resize(
        ((w + 2 * p) * 4, (h + 2 * p) * 4), Image.BILINEAR)) for k in range(3)], -1)
    return c + up[p * 4:-p * 4, p * 4:-p * 4]


def upscale_colour(model, img, boost=1.2, wrap=True, pin=False):
    """4x of a colour layer (wrap padding: it repeats; edge for a picture),
    then the fine-detail boost (0: none; the pack's 'Mechs use 1.2, on sand
    it read as speckle, owner 2026-12-04); the shrink-back check falls back
    to plain, then to Lanczos. Returns (picture, which one and its
    shrink-back error)."""
    import torch
    pad = build.PAD
    src8 = np.clip(img[..., :3] * 255 + 0.5, 0, 255).astype(np.uint8)
    x = np.pad(src8, ((pad, pad), (pad, pad), (0, 0)), mode="wrap" if wrap else "edge")
    t = torch.from_numpy(x).permute(2, 0, 1)[None].cuda().to(torch.bfloat16) / 255
    with torch.no_grad():
        o = model(t)[0].float().clamp(0, 1).permute(1, 2, 0).cpu().numpy() * 255
    o = o[pad * 4:-pad * 4, pad * 4:-pad * 4]
    # The strongest boost up to the asked one that still passes the check
    # (steps of 0.2 down to 0.2; boost b adds b x the fine detail), then none.
    steps = [round(b, 1) for b in np.arange(boost, 0.19, -0.2)] if boost > 0.2 else ([boost] if boost else [])
    tries = [(build.boost_detail(o, (b, 2.0)), f"boost {b:g}") for b in steps] + [(o, "no boost")]
    if pin:
        tries = [(pin_to_original(c, src8, wrap), how + ", pinned") for c, how in tries]
    for c, how in tries:
        cand = np.clip(c + 0.5, 0, 255).astype(np.uint8)
        err = build.shrink_error(cand, src8, None)
        if err <= build.SHRINK_LIMIT:
            return cand, f"{how}, shrink-back {err:.1f}"
    h, w = src8.shape[:2]
    return np.asarray(Image.fromarray(src8).resize((w * 4, h * 4), Image.LANCZOS)), "Lanczos (shrink-back failed)"


def upscale_alpha(a):
    """A picture's alpha at 4x: Lanczos; a 1-bit alpha cut at one half
    (clean edges, still 0 or 255)."""
    up = np.asarray(Image.fromarray(np.clip(a * 255 + 0.5, 0, 255).astype(np.uint8)).resize(
        (a.shape[1] * 4, a.shape[0] * 4), Image.LANCZOS), np.float32)
    if np.isin(np.unique(a), (0.0, 1.0)).all():
        return np.where(up >= 128, 255, 0).astype(np.uint8)
    return np.clip(up + 0.5, 0, 255).astype(np.uint8)  # an 8-bit alpha (type 2) stays smooth


def write_bgra(path, grey_or_rgb):
    a = np.clip(grey_or_rgb * 255 + 0.5, 0, 255).astype(np.uint8)
    if a.ndim == 2:
        a = np.dstack([a, a, a])
    rgba = np.dstack([a[..., :3], np.full(a.shape[:2], 255, np.uint8)])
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
    ap.add_argument("--layer-boost", action="append", default=[], metavar="LAYER=B",
                    help="the boost ceiling for one colour layer by name (repeatable), over --boost")
    ap.add_argument("--check", action="store_true", help="fit and measure against the pages only (no pictures)")
    ap.add_argument("--resig", action="store_true",
                    help="rewrite tint, offset and signatures of the pack's existing compost.txt only")
    ap.add_argument("--fgd", default=None, help="the recipe's name when it differs from the map's pages")
    ap.add_argument("--page-sigs", action="store_true",
                    help="signatures from the baked pages (as Overlord and Eaton) instead of our composite")
    ap.add_argument("--page-pack", default="hd-textures-play7",
                    help="a pack with the 4x level-1 pages (for maps drawn from their pages)")
    ap.add_argument("--unfreeze", action="store_true",
                    help="allow rebuilding a map the owner approved (frozen.json), and upscale its shared layers again")
    ap.add_argument("--pin-layer", action="append", default=[], metavar="LAYER",
                    help="boost this colour layer, then put the original's broad shading back (pin_to_original), "
                         "so a stronger boost still scales back to the original (repeatable)")
    ap.add_argument("--own-layer", action="append", default=[], metavar="LAYER",
                    help="upscale this approved shared layer again for this map only (repeatable); the approved "
                         "maps keep their copy (owner 2026-12-10, Tharkad - Resupply: the riverbed dirt, "
                         "Overlord's approved layer, 'could be enhanced further')")
    a = ap.parse_args()
    name = a.map.lower()
    # The owner's approved maps and their ground layers (freeze.py,
    # frozen_layers.py; 2026-12-09: "considered good and shouldn't be touched
    # anymore; if other maps share them only update the new textures").
    frozen_maps, frozen_layers = set(), {}
    if not a.unfreeze:
        fz = os.path.join(a.work, "frozen.json")
        if os.path.exists(fz):
            frozen_maps = set(json.load(open(fz)).get("maps", []))
        fl = os.path.join(a.work, "frozen-layers.json")
        if os.path.exists(fl):
            frozen_layers = json.load(open(fl))
    if name in frozen_maps and not (a.check or a.resig):
        raise SystemExit(f"{name} is approved (frozen.json): not rebuilt (--unfreeze to override)")
    index = archive_index(a.game)
    # The recipe can carry another name than the map's pages (the
    # gladiatorpit2terrain pages, gladp02.fgd; mr_pyramids_pro, pyramids.fgd).
    recipe_name = (a.fgd or name).lower()
    fgd_key = next((k for k in index if k.endswith("\\" + recipe_name + ".fgd")), None)
    if fgd_key is None:
        raise SystemExit(f"no .fgd for map {name}")
    tcf_key = "textures\\composttexture\\" + recipe_name + ".index.tcf"
    if tcf_key not in index:
        tcf_key = "textures\\composttexture\\" + name + ".index.tcf"
    files = read_members(a.game, name, {fgd_key, tcf_key}, index)
    pics_meta = tcf(files[tcf_key].decode("latin1"))
    feats, placed, tiles = fgd(files[fgd_key])
    units = tiles * TILE_UNITS
    missing_meta = sorted({f[k] for f in feats.values() for k in ("colour", "mask")
                           if f[k] and f[k] not in pics_meta})
    feats = {n: f for n, f in feats.items() if f["colour"] in pics_meta and (not f["mask"] or f["mask"] in pics_meta)}
    placed = [p for p in placed if p[0] in feats]
    steps = recipe(feats, placed, units, pics_meta)
    used = sorted({s["colour"] for s in steps} | {s["mask"] for s in steps if s["mask"]})
    wanted = {"textures\\composttexture\\" + p + ".bid" for p in used}
    files.update(read_members(a.game, name, wanted, index))
    missing = [p for p in used if "textures\\composttexture\\" + p + ".bid" not in files]
    if missing or missing_meta:
        raise SystemExit("missing layers: " + ", ".join(sorted(set(missing) | set(missing_meta))))
    with_alpha = {s["colour"] for s in steps if s.get("flags", 0) & F_ALPHA}
    pictures = {s["colour"] for s in steps if s["kind"] in (PICTURE, PICMUL)}
    pics = {}
    for p in used:
        typ, w, h = pics_meta[p]
        pics[p] = bid(files["textures\\composttexture\\" + p + ".bid"], typ, w, h, alpha=p in with_alpha)
    out = os.path.join(a.pack, "compost", name)
    if not a.check:  # --check writes nothing (it left empty map folders in approved packs)
        os.makedirs(out, exist_ok=True)

    # The tint: the baked level-1 pages hold the same blend (64 px a tile).
    man = build._manifest(a.work)
    page = build.mosaic_src(a.work, man["mosaics"][name + "_L1"]).astype(np.float32) / 255
    bs = page.shape[0] // tiles
    rng = np.random.default_rng(69)
    sample_tiles = [tuple(t) for t in rng.integers(0, tiles, (24, 2))]
    # baked = ours * tint + offset per channel (the bake adds an ambient
    # term: train101's grass has no blue of its own, its page has; fitted
    # 2026-12-08, train101 10.5 -> 7.4 / 255), offset kept >= 0 (the hook
    # adds it).
    cs, gs = [], []
    for tx, ty in sample_tiles:
        c = compose(pics, steps, tx, ty, 256, units)
        c = np.asarray(Image.fromarray(np.clip(c * 255, 0, 255).astype(np.uint8)).resize((bs, bs), Image.BOX),
                       np.float32) / 255
        cs.append(c.reshape(-1, 3))
        gs.append(page[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs].reshape(-1, 3))
    cs, gs = np.concatenate(cs), np.concatenate(gs)
    tint, offset = np.zeros(3), np.zeros(3)
    for ch in range(3):
        lhs = np.stack([cs[:, ch], np.ones(len(cs))], 1)
        g, o = np.linalg.lstsq(lhs, gs[:, ch], rcond=None)[0]
        if o < 0:
            g, o = float((cs[:, ch] * gs[:, ch]).sum() / max((cs[:, ch] ** 2).sum(), 1e-6)), 0.0
        tint[ch], offset[ch] = g, o
    err, rec, dist, sigs, ours_img = map_error(pics, steps, tiles, units, page, tint, offset)
    print(f"map {name}: grid {tiles}x{tiles} ({units} units), {len(used)} layers, {len(steps)} steps", flush=True)
    hook = hook_recognised(sigs, tiles)
    # Where the layers cannot make the pages (gladiatorpit2terrain and
    # mr_pyramids_pro: their pages hold detail no layer has, 2026-12-08), the
    # near ground is drawn from the map's upscaled level-1 pages themselves
    # (the pack's 4x copies, shrink-back checked), one picture per page
    # cell; no light, tint or offset (the pages hold them). The game's tiles
    # are still recognised by the signatures of the layer composite.
    page_cells = None
    if err > GATE:
        mo = man["mosaics"][name + "_L1"]
        t = mo["tile"]
        upt = units / (mo["cols"] * t)  # map units a page pixel
        page_cells = []
        for k, pid in sorted(mo["cells"].items()):
            c, r = (int(v) for v in k.split(","))
            x0, y0 = c * t * upt, r * t * upt
            page_cells.append(dict(kind=PICTURE, colour="__page_" + pid, mask=None, flags=0, cox=0, coy=0,
                                   cpx=t, cpy=t, x0=x0, y0=y0, x1=x0 + t * upt, y1=y0 + t * upt,
                                   mx0=x0, my0=y0, mx1=x0 + t * upt, my1=y0 + t * upt, pid=pid))
            pics["__page_" + pid] = build.load_src(a.work, pid)[0].astype(np.float32) / 255
        after = map_error(pics, page_cells, tiles, units, page, (1, 1, 1), (0, 0, 0))[0]
        print(f"drawn from its upscaled pages: {err:.2f} -> {after:.2f} / 255", flush=True)
        err = after
    print(f"tint {tint.round(3)}, offset {(offset * 255).round(1)}, against the pages {err:.2f} / 255, "
          f"tiles the hook recognises {hook * 100:.0f}% (distinct {dist * 100:.0f}%; by the pages' "
          f"signatures {rec * 100:.0f}%)", flush=True)
    # The hook recognises the game's composited tiles by these signatures:
    # our composite of the same recipe, not the baked pages (on
    # gladiatorpit2terrain the pages hold detail the layers do not, and only
    # 4% of tiles would have matched them).
    sig_lines = [f"sig {i % tiles} {i // tiles} {sigs[i].tobytes().hex()}" for i in range(tiles * tiles)]
    if a.page_sigs:
        # The baked page block of each tile (as for Overlord and Eaton): sharp
        # and particular to the tile. The composite's own signatures are
        # smoother and let other pictures pass for tiles (2026-12-08: pages,
        # trees, other maps' tiles).
        bs = page.shape[0] // tiles
        sig_lines = []
        for ty in range(tiles):
            for tx in range(tiles):
                blk = page[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs]
                sg = np.asarray(Image.fromarray(np.clip(blk * 255 + 0.5, 0, 255).astype(np.uint8))
                                .resize((SIG, SIG), Image.BOX))
                sig_lines.append(f"sig {tx} {ty} {sg.tobytes().hex()}")
    if a.resig:
        path = os.path.join(a.pack, "compost", name, "compost.txt")
        old = open(path).read().split("\n")
        keep = [ln for ln in old if ln and not ln.startswith(("sig ", "tint ", "offset "))]
        head = [ln for ln in keep if ln.startswith(("#", "map ", "size "))]
        rest = [ln for ln in keep if ln not in head]
        body = head + ["tint %.4f %.4f %.4f" % tuple(tint), "offset %.4f %.4f %.4f" % tuple(offset)] + rest + sig_lines
        with open(path, "w") as f:
            f.write("\n".join(body) + "\n")
        print(f"{path}: tint, offset and signatures rewritten")
        return
    if a.check:
        return
    if page_cells is not None:
        import shutil
        body = [f"map {name}", f"size {units} {tiles}", "tint 1 1 1", "offset 0 0 0"]
        for i, s in enumerate(page_cells):
            src = os.path.join(a.page_pack, s["pid"] + ".dds")
            if not os.path.isfile(src):
                raise SystemExit(f"no upscaled page {src} (--page-pack: a pack with the 4x pages)")
            shutil.copyfile(src, os.path.join(out, f"p{i}.dds"))
            body.append(f"pic {i} p{i}.dds colour")
        for i, s in enumerate(page_cells):
            body.append(f"step {PICTURE} {i} -1 {s['x0']:g} {s['y0']:g} {s['x1']:g} {s['y1']:g} {s['mx0']:g} "
                        f"{s['my0']:g} {s['mx1']:g} {s['my1']:g} 0 0 {s['cpx']:g} {s['cpy']:g} 0 0")
        page_files = sorted({c for lv in ("_L0", "_L1") if name + lv in man["mosaics"]
                             for c in man["mosaics"][name + lv]["cells"].values()})
        for k in range(0, len(page_files), 16):
            body.append("pages " + " ".join(f"{c}.dds" for c in page_files[k:k + 16]))
        body += sig_lines
        with open(os.path.join(out, "compost.txt"), "w") as f:
            f.write("# MW4 terrain compositing (issue #69), tools/hdtextures/compost.py: from the upscaled pages\n")
            f.write("\n".join(body) + "\n")
        print(f"{out}: {len(page_cells)} upscaled pages")
        return

    # Pictures: colour layers upscaled (pictures with their alpha), masks
    # and light as they are.
    import torch
    torch.backends.cudnn.enabled = False
    from spandrel import ModelLoader
    model = ModelLoader().load_from_file(a.model).model.cuda().eval().to(torch.bfloat16)
    # Per-layer ceilings over --boost (owner, eaton02: grass boosted, sand not).
    layer_boost = {k.lower(): float(v) for k, v in (x.split("=", 1) for x in a.layer_boost)}
    index_by_pic, lines, todo_bc7 = {}, [], []
    lights = {s["colour"] for s in steps if s["kind"] == LIGHT}
    colours = {s["colour"] for s in steps if s["kind"] != LIGHT}
    for i, p in enumerate(used):
        own = {x.lower() for x in a.own_layer}
        if (p in colours and pics_meta[p][0] in (1, 2) and p in frozen_layers and p not in with_alpha
                and p.lower() not in own):
            # A layer an approved map has: its approved picture, as it is.
            import shutil
            fn = f"c{i}.dds"
            shutil.copyfile(frozen_layers[p][0], os.path.join(out, fn))
            index_by_pic[p] = i
            lines.append(f"pic {i} {fn} colour")
            print(f"  {fn} {p} (colour, the approved layer {frozen_layers[p][0]})", flush=True)
            continue
        if p in colours and pics_meta[p][0] in (1, 2):
            fn = f"c{i}.dds"
            png = os.path.join(out, f"c{i}.png")
            up, how = upscale_colour(model, pics[p], layer_boost.get(p, a.boost), wrap=p not in pictures,
                                     pin=p.lower() in {x.lower() for x in a.pin_layer})
            if p in with_alpha:
                up = np.dstack([up, upscale_alpha(pics[p][..., 3])])
                how += ", 1-bit alpha"
            Image.fromarray(up).save(png)
            todo_bc7.append(png)
            kind = "colour, " + how
        else:
            fn = f"m{i}.dds"
            write_bgra(os.path.join(out, fn), pics[p])
            kind = "light" if p in lights else ("colour (grey)" if p in colours else "mask")
        index_by_pic[p] = i
        lines.append(f"pic {i} {fn} {kind.split(',')[0].split(' ')[0]}")
        print(f"  {fn} {p} ({kind})", flush=True)
    if todo_bc7:
        subprocess.run([a.texconv, "-nologo", "-y", "-f", "BC7_UNORM", "-m", "0", "-wrap", "-dx10", "-o", out]
                       + todo_bc7, check=True, stdout=subprocess.DEVNULL)
        for png in todo_bc7:
            os.remove(png)
    body = [f"map {name}", f"size {units} {tiles}", "tint %.4f %.4f %.4f" % tuple(tint),
            "offset %.4f %.4f %.4f" % tuple(offset)] + lines
    for s in steps:
        if s["kind"] == LIGHT:
            body.append(f"light {index_by_pic[s['colour']]} {MASK_OFFSET} {pics[s['colour']].shape[0]}")
            continue
        mask = index_by_pic[s["mask"]] if s["mask"] else -1
        m = (s.get("mx0", s["x0"]), s.get("my0", s["y0"]), s.get("mx1", s["x1"]), s.get("my1", s["y1"]))
        moff = s.get("moff", 0.0) / pics[s["mask"]].shape[0] if s["mask"] else 0.0
        if s["kind"] in (PICTURE, PICMUL) and s["x1"] - s["x0"] >= units:
            moff = MASK_OFFSET / pics[s["colour"]].shape[0]  # a map-sized picture half a texel in
        body.append(f"step {s['kind']} {index_by_pic[s['colour']]} {mask} {s['x0']:g} {s['y0']:g} {s['x1']:g} "
                    f"{s['y1']:g} {m[0]:g} {m[1]:g} {m[2]:g} {m[3]:g} {s['cox']:g} {s['coy']:g} {s['cpx']:g} "
                    f"{s['cpy']:g} {s['flags']} {moff:.6g}")
    # The map's baked page files: the hook knows which map is loaded from the
    # first page it replaces and matches composited tiles against that map
    # only (every map in the pack is ~90 x 1024 signatures).
    page_files = sorted({c for lv in ("_L0", "_L1") if name + lv in man["mosaics"]
                         for c in man["mosaics"][name + lv]["cells"].values()})
    for k in range(0, len(page_files), 16):
        body.append("pages " + " ".join(f"{c}.dds" for c in page_files[k:k + 16]))
    body += sig_lines
    with open(os.path.join(out, "compost.txt"), "w") as f:
        f.write("# MW4 terrain compositing (issue #69), tools/hdtextures/compost.py\n")
        f.write("\n".join(body) + "\n")
    print(f"{out}: {len(used)} pictures, {len(steps)} steps")


if __name__ == "__main__":
    main()
