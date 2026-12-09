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
[debug] tex_dump, rebuilt within 4-5 / 255 on average):
  - tile (tx, ty) covers map units [tx*256, tx*256+256) (the same block as
    64 px of the level-1 page mosaic; rows top first as the page);
  - the .fgd's placed list is drawn in order: the background colour, then
    each entry: colour (repeating once per 256 units) blended over by its
    mask (linear: c = c * (1 - m) + colour * m); map-wide entries (flag 4)
    sample their mask over the whole map, half a texel in; patches stretch
    theirs over size * 256 units from their (x, y) corner;
  - then times the lightmap (map-wide, half a texel in) and a per-map tint
    (fitted here against the baked pages, which hold the same blend);
  - every .bid level is stored with a 1-texel border ((w+2) x (h+2)), the
    level-0 picture first (a .bid holds the mip chain after it).

.tcf picture types (the game's Compost library; 1 and 3 verified on
eaton01; 2 checked against the tint fit on ruin03, issue #81):
  1  ARGB1555 colour (5-5-5), with mips   2  RGB565 colour, with mips
  3  grey 8-bit, no mips                  5  grey 8-bit, with mips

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
    return out


def tcf(text):
    pics = {}
    for blk in re.findall(r"\[(\d+)\]\s*Name=(\S+)\s*Type=(\d+)\s*Width=(\d+)\s*Height=(\d+)", text):
        pics[blk[1].lower()] = (int(blk[2]), int(blk[3]), int(blk[4]))
    return pics


def bid(raw, typ, w, h):
    """Level 0 without its border: float32 0..1. Type 1 ARGB1555 (5-5-5),
    type 2 RGB565, types 3 and 5 grey 8-bit (the mip chain follows level 0
    in the .bid; only level 0 is read)."""
    w2, h2 = w + 2, h + 2
    if typ == 1:
        px = np.frombuffer(raw[:w2 * h2 * 2], "<u2").reshape(h2, w2).astype(np.uint32)[1:-1, 1:-1]
        return np.dstack([((px >> 10) & 31) / 31.0, ((px >> 5) & 31) / 31.0, (px & 31) / 31.0]).astype(np.float32)
    if typ == 2:
        px = np.frombuffer(raw[:w2 * h2 * 2], "<u2").reshape(h2, w2)[1:-1, 1:-1]
        return np.dstack([((px >> 11) & 31) / 31.0, ((px >> 5) & 63) / 63.0, (px & 31) / 31.0]).astype(np.float32)
    return (np.frombuffer(raw[:w2 * h2], np.uint8).reshape(h2, w2)[1:-1, 1:-1] / 255.0).astype(np.float32)


def fgd(d):
    """(features {name: dict}, placed [(name, x, y, flag)], tiles): version
    6; the grid is 8x8..32x32 tiles, 256 units a tile (hdr[1] is 8). The
    feature block's size is 16.16 fixed-point tiles (0x8000 = 0.5 tile =
    128 units; the whole-map background is 0x200000 = 32 tiles)."""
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
        feats[name] = dict(size=struct.unpack_from("<2I", blk, 0),
                           colour=colour.lower(), mask=mask.lower(), kind=kind)
        # size in map units: 16.16 fixed-point tiles x 256 units
        feats[name]["units"] = (feats[name]["size"][0] / 256.0, feats[name]["size"][1] / 256.0)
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


def recipe(feats, placed, units):
    """[(kind, colour, mask or None, x0, y0, x1, y1)] in drawing order, the
    light last. Classes (eaton01 and ruin03, issue #81):
      lightmap      the feature named 'lightmap' (the kind-0 with the map's
                    light picture; craters are also kind 0)
      background    the no-mask feature the size of the map
      layer         a feature with a mask (eaton01's strata; map-wide with
                    flag 4, else a patch stretched over its size)
      patch         a no-mask feature smaller than the map: roads, medians,
                    concrete, craters - it overwrites its rectangle"""
    out, light, bg = [], None, None
    for name, x, y, flag in placed:
        f = feats[name]
        sx, sy = f["units"]
        # The light (every map names it differently: lightmap, light,
        # light map): its mask is its own picture (measured on eaton01 and
        # ruin03; a 'light' in the colour alone is not enough - eaton03 has
        # a grass feature so named).
        if f["mask"] and f["mask"] == f["colour"] and "light" in f["colour"]:
            light = ("light", f["colour"], None, 0, 0, units, units)
        elif not f["mask"]:
            if sx >= units and sy >= units:
                bg = ("bg", f["colour"], None, 0, 0, units, units)
            else:
                out.append(("patch", f["colour"], None, x, y, x + sx, y + sy))
        elif flag & 4:
            out.append(("layer", f["colour"], f["mask"], 0, 0, units, units))
        else:
            out.append(("layer", f["colour"], f["mask"], x, y, x + sx, y + sy))
    if bg:
        out.insert(0, bg)
    if light:
        out.append(light)
    return out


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


def compose(pics, steps, tx, ty, n, units, tint=(1, 1, 1)):
    """The game's blend of tile (tx, ty) at n x n (numpy; for the tint fit and checks)."""
    p = (np.arange(n) + 0.5) / n * TILE_UNITS
    wx, wy = np.meshgrid(tx * TILE_UNITS + p, ty * TILE_UNITS + p)
    c = np.zeros((n, n, 3), np.float32)
    for kind, colour, mask, x0, y0, x1, y1 in steps:
        if x1 <= tx * TILE_UNITS or x0 >= (tx + 1) * TILE_UNITS or y1 <= ty * TILE_UNITS or y0 >= (ty + 1) * TILE_UNITS:
            continue
        col = rgb(pics[colour])
        if kind == "light":
            s = col.shape[0]
            c = c * sample(col, wx / units * s + MASK_OFFSET, wy / units * s + MASK_OFFSET, False)
            continue
        cs = col.shape[0]
        layer = sample(col, wx / TILE_UNITS * cs, wy / TILE_UNITS * cs, True)
        if kind == "bg":
            c = layer
            continue
        if kind == "patch":
            # No mask: the rectangle overwrites (the hook clips the quad the
            # same way; roads, medians, concrete, craters).
            win = ((wx >= x0) & (wx < x1) & (wy >= y0) & (wy < y1))[..., None]
            c = np.where(win, layer, c)
            continue
        m = pics[mask]
        if m.ndim == 3:
            m = m[..., 0]  # a grey mask stored as three channels
        ms = m.shape[0]
        u, v = (wx - x0) / (x1 - x0), (wy - y0) / (y1 - y0)
        off = MASK_OFFSET if (x1 - x0) == units else 0.0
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


def detail_map(up8, sigma):
    """The layer's own fine light and dark (issue #69, terrain detail): the
    upscaled layer's luminance against its blur (radius sigma px, wrapping:
    the layer repeats), as a ratio, 0.5 + (lum / blur - 1), 8-bit grey. The
    hook repeats it several times a tile and multiplies the ground by
    1 + strength * 2 * (d - 0.5), so strength 1 is the layer's own contrast at
    the finer scale; no colour, and the mean over an original texel is about
    one (the stock picture when scaled back)."""
    import cv2
    lum = up8.astype(np.float32) @ np.float32([0.299, 0.587, 0.114]) / 255
    pad = int(sigma * 3) + 1
    blur = cv2.GaussianBlur(np.pad(lum, pad, mode="wrap"), (0, 0), sigma)[pad:-pad, pad:-pad]
    rel = lum / np.maximum(blur, 0.04) - 1
    rel -= rel.mean()
    return np.clip(0.5 + rel * 0.5 + 0.5 / 255, 0, 1)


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
    ap.add_argument("--detail-sigma", type=float, default=24.0,
                    help="terrain detail maps: blur radius in upscaled px of the layer's own fine contrast (0: none)")
    a = ap.parse_args()
    name = a.map.lower()
    index = archive_index(a.game)
    fgd_key = next((k for k in index if k.endswith("\\" + name + ".fgd")), None)
    if fgd_key is None:
        raise SystemExit(f"no .fgd for map {name}")
    tcf_key = "textures\\composttexture\\" + name + ".index.tcf"
    own = os.path.join(a.game, "RESOURCE", "MAPS", name + ".mw4")
    files = read_members(a.game, name, {fgd_key, tcf_key}, index)
    pics_meta = tcf(files[tcf_key].decode("latin1"))
    feats, placed, tiles = fgd(files[fgd_key])
    units = tiles * TILE_UNITS
    steps = recipe(feats, placed, units)
    used = sorted({s[1] for s in steps} | {s[2] for s in steps if s[2]})
    wanted = {"textures\\composttexture\\" + p + ".bid" for p in used}
    files.update(read_members(a.game, name, wanted, index))
    missing = [p for p in used if "textures\\composttexture\\" + p + ".bid" not in files]
    if missing:
        raise SystemExit("missing layers: " + ", ".join(sorted(set(missing))))
    pics = {}
    for p in used:
        typ, w, h = pics_meta[p]
        pics[p] = bid(files["textures\\composttexture\\" + p + ".bid"], typ, w, h)
    out = os.path.join(a.pack, "compost", name)
    os.makedirs(out, exist_ok=True)

    # The tint: the baked level-1 pages hold the same blend (64 px a tile).
    man = build._manifest(a.work)
    page = build.mosaic_src(a.work, man["mosaics"][name + "_L1"]).astype(np.float32) / 255
    bs = page.shape[0] // tiles
    rng = np.random.default_rng(69)
    sample_tiles = [tuple(t) for t in rng.integers(0, tiles, (24, 2))]
    num, den = np.zeros(3), np.zeros(3)
    for tx, ty in sample_tiles:
        c = compose(pics, steps, tx, ty, 256, units)
        c = np.asarray(Image.fromarray(np.clip(c * 255, 0, 255).astype(np.uint8)).resize((bs, bs), Image.BOX),
                       np.float32) / 255
        g = page[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs]
        num += (c * g).reshape(-1, 3).sum(0)
        den += (c * c).reshape(-1, 3).sum(0)
    tint = num / den
    err = []
    for tx, ty in sample_tiles[:6]:
        c = compose(pics, steps, tx, ty, 256, units, tint)
        c = np.asarray(Image.fromarray(np.clip(c * 255, 0, 255).astype(np.uint8)).resize((bs, bs), Image.BOX),
                       np.float32) / 255
        err.append(np.abs(c - page[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs]).mean() * 255)
    print(f"map {name}: grid {tiles}x{tiles} ({units} units), {len(used)} layers, {len(steps)} steps", flush=True)
    print(f"tint {tint.round(3)}, against the pages {np.mean(err):.2f} / 255")

    # Pictures: colour layers upscaled, masks and light as they are.
    import torch
    torch.backends.cudnn.enabled = False
    from spandrel import ModelLoader
    model = ModelLoader().load_from_file(a.model).model.cuda().eval().to(torch.bfloat16)
    index_by_pic, lines, todo_bc7, todo_bc4, details = {}, [], [], [], []
    for i, p in enumerate(used):
        typ = pics_meta[p][0]
        is_light = any(s[0] == "light" and s[1] == p for s in steps)
        is_colour = typ in (1, 2) and not is_light
        if is_colour:
            fn = f"c{i}.dds"
            png = os.path.join(out, f"c{i}.png")
            up = upscale_colour(model, pics[p], a.boost)
            Image.fromarray(up).save(png)
            todo_bc7.append(png)
            kind = "colour"
            if a.detail_sigma > 0:
                dpng = os.path.join(out, f"d{i}.png")
                Image.fromarray((detail_map(up, a.detail_sigma) * 255).astype(np.uint8)).save(dpng)
                todo_bc4.append(dpng)
                details.append(f"detail {i} d{i}.dds")
        else:
            fn = f"m{i}.dds"
            write_bgra(os.path.join(out, fn), pics[p])
            kind = "light" if is_light else "mask"
        index_by_pic[p] = i
        lines.append(f"pic {i} {fn} {kind}")
        print(f"  {fn} {p} ({kind})", flush=True)
    if todo_bc7:
        subprocess.run([a.texconv, "-nologo", "-y", "-f", "BC7_UNORM", "-m", "0", "-wrap", "-dx10", "-o", out]
                       + todo_bc7, check=True, stdout=subprocess.DEVNULL)
        for png in todo_bc7:
            os.remove(png)
    if todo_bc4:
        subprocess.run([a.texconv, "-nologo", "-y", "-f", "BC4_UNORM", "-m", "0", "-wrap", "-dx10", "-o", out]
                       + todo_bc4, check=True, stdout=subprocess.DEVNULL)
        for png in todo_bc4:
            os.remove(png)
    body = [f"map {name}", f"size {units} {tiles}", "tint %.4f %.4f %.4f" % tuple(tint)] + lines + details
    for kind, colour, mask, x0, y0, x1, y1 in steps:
        if kind == "bg":
            body.append(f"bg {index_by_pic[colour]}")
        elif kind == "light":
            body.append(f"light {index_by_pic[colour]} {MASK_OFFSET} {pics[colour].shape[0]}")
        elif kind == "patch":
            # mask -1: the rectangle overwrites (the hook binds its white
            # texture, mask 1.0)
            body.append(f"layer {index_by_pic[colour]} -1 {x0} {y0} {x1} {y1} 0.0 0")
        else:
            off = MASK_OFFSET if (x1 - x0) == units else 0.0
            body.append(f"layer {index_by_pic[colour]} {index_by_pic[mask]} {x0} {y0} {x1} {y1} {off} "
                        f"{pics[mask].shape[0]}")
    for ty in range(tiles):
        for tx in range(tiles):
            blk = page[ty * bs:(ty + 1) * bs, tx * bs:(tx + 1) * bs]
            s = np.asarray(Image.fromarray(np.clip(blk * 255 + 0.5, 0, 255).astype(np.uint8)).resize((SIG, SIG), Image.BOX))
            body.append(f"sig {tx} {ty} {s.tobytes().hex()}")
    with open(os.path.join(out, "compost.txt"), "w") as f:
        f.write("# MW4 terrain compositing (issue #69), tools/hdtextures/compost.py\n")
        f.write("\n".join(body) + "\n")
    print(f"{out}: {len(used)} pictures, {len(steps)} steps")


if __name__ == "__main__":
    main()
