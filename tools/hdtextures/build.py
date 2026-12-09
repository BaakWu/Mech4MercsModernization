"""Upscaled textures (issue #69): extract, upscale and pack the game's textures.

    build.py extract  <game dir> <work dir>
    build.py prepare  <work dir>
    build.py upscale  <work dir> [--gpu N]
    build.py finish   <work dir> <pack dir> [--ai 0.65] [--texconv PATH] [--jobs N]

extract  reads every .tga member of RESOURCE\\*.mw4 and the MAPS, MISSIONS
         and UserMissions archives (vbd.py), drops duplicates and writes
         work\\src\\<id>.png plus work\\manifest.json. Terrain tiles
         (textures\\maps\\<map>\\<cell>\\<map>_<cell>_<level>_<xx><yy>.tga) are
         stitched per map and level into one picture (cell letters: row,
         column; xx, yy: column, row inside the cell), so they are upscaled
         without seams and cut apart again.
prepare  writes the Real-ESRGAN inputs (work\\in): RGB with the colour under
         transparent texels filled from their neighbours (no halo of the
         key colour), padded (wrap for textures, which may tile; mirror for
         terrain mosaics).
upscale  runs realesrgan-ncnn-vulkan (realesrgan-x4plus, as the movies) on
         work\\in into work\\out. REALESRGAN_DIR names its folder.
finish   crops the padding, mixes the AI result with a Lanczos upscale
         (--ai: the AI share; 0.65 keeps the original grain), puts the alpha
         back (Lanczos; hard edges re-thresholded so alpha-tested cut-outs
         stay hard), builds the mip chain (alpha re-thresholded per level),
         compresses (texconv: BC7, BC3 with alpha) and writes pack\\<id>.dds,
         pack\\index.txt: one line per lookup key, "<key hex> <id>.dds o" or
         "<key hex> <id>.dds a <alpha key hex>", and pack\\camo.txt for the
         skins the game paints at run time (write_camo).

The keys are what the Direct3D 11 backend computes from the pixels the game
uploads (src/hook/hdtex_pack.cpp, HdKey): a polynomial hash of the top four
bits of each colour channel, which survive the game's 16-bit texture formats.
Several variants per texture cover the conversions the game might apply.
Textures with alpha also carry the same hash of the alpha (AlphaKey): masks
and shadows are black with their picture in the alpha only.
Never committed: the work folder and the pack are gitignored.
"""

import argparse
import hashlib
import io
import json
import os
import re
import struct
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vbd  # noqa: E402

SCALE = 4
PAD = 16
MIN_SIZE = 16

# Not upscaled: the frontend (#76/#77 decide that), the HUD (the hook's own
# [hud] sharp), fonts.
SKIP_RE = re.compile(r"(^|\\)(mercsshellscripts|shell|hud|fonts?)\\", re.I)
TERRAIN_RE = re.compile(r"textures\\maps\\(\w+)\\([a-z])([a-z])\\\1_\2\3_(\d)_(\d\d)(\d\d)\.tga$", re.I)
SKY_RE = re.compile(r"(^|\\)sky[^\\]*\.tga$", re.I)
# 'Mech skins painted at run time (MechLab camouflage): the game mixes the
# 'Mech's base texture (textures\@a<mech><level>.tga, alpha = how much of the
# base shows) with a camouflage (textures\skin<code><level>.tga):
#     skin = camo * (1 - alpha) + base * alpha
# (measured 2026-12-04 on the Elemental, Gold and None: within the 16-bit
# rounding; issue #84, on dumped 128/64/32/16 px skins: the game paints every
# level from that level's files, so camo.txt carries every level 0..5, not
# only 0 and 1). camo.txt lets the hook recognise such a skin and mix it
# again from the upscaled base and camouflage.
CAMO_BASE_RE = re.compile(r"^textures\\@a[^\\]*([0-5])\.tga$", re.I)
CAMO_SKIN_RE = re.compile(r"^textures\\skin.([0-5])\.tga$", re.I)
CAMO_POINTS = 1024


# ---------------------------------------------------------------------------
# extract
# ---------------------------------------------------------------------------

def archives(game):
    res = os.path.join(game, "RESOURCE")
    out = [os.path.join(res, f) for f in sorted(os.listdir(res)) if f.lower().endswith(".mw4")]
    for sub in ("MAPS", "MISSIONS", "UserMissions"):
        d = os.path.join(res, sub)
        if os.path.isdir(d):
            out += [os.path.join(d, f) for f in sorted(os.listdir(d)) if f.lower().endswith(".mw4")]
    return out


def loose_textures(game):
    """Loose .tga files under Content\\Textures (MekPak's skies and maps)."""
    root = os.path.join(game, "Content", "Textures")
    out = []
    for d, _, files in os.walk(root):
        out += [os.path.join(d, f) for f in files if f.lower().endswith(".tga")]
    return sorted(out)


def _decoded(name, data, rows):
    try:
        im = Image.open(io.BytesIO(data))
        im.load()
    except Exception as e:  # noqa: BLE001
        rows.append((name, None, 0, 0, "", f"decode: {e}"))
        return None
    return im


def _extract_loose(paths_and_game):
    paths, game = paths_and_game
    rows = []
    for p in paths:
        name = os.path.relpath(p, os.path.join(game, "Content")).lower()
        with open(p, "rb") as f:
            im = _decoded(name, f.read(), rows)
        if im is not None:
            _add_row(rows, name, im)
    return rows


def _add_row(rows, name, im):
    mode = "RGBA" if (im.mode in ("RGBA", "LA") or "transparency" in im.info) else "RGB"
    im = im.convert(mode)
    buf = io.BytesIO()
    im.save(buf, "PNG", compress_level=1)
    rows.append((name, buf.getvalue(), im.width, im.height, mode, ""))


def _extract_archive(path):
    """Returns [(name, png bytes or None, w, h, mode, reason)] for one archive."""
    rows = []
    try:
        ms = [m for m in vbd.members(path) if m.name.lower().endswith(".tga")]
    except Exception as e:  # noqa: BLE001
        return [("?", None, 0, 0, "", f"archive: {e}")]
    with open(path, "rb") as f:
        for m in ms:
            f.seek(m.offset)
            if f.read(6) == b"secure":
                # MekTek-protected member: left alone (stays original).
                rows.append((m.name, None, 0, 0, "", "secure: protected member"))
                continue
            try:
                data = vbd.read_member(path, m, f)
            except Exception as e:  # noqa: BLE001
                rows.append((m.name, None, 0, 0, "", f"decode: {e}"))
                continue
            im = _decoded(m.name, data, rows)
            if im is not None:
                _add_row(rows, m.name, im)
    return rows


def alpha_kind(a):
    if a.min() == 255:
        return "none"
    vals = np.unique(a)
    if len(vals) <= 2 or np.count_nonzero((a > 16) & (a < 240)) < a.size * 0.002:
        return "binary"
    return "smooth"


def cmd_extract(game, work, jobs):
    src = os.path.join(work, "src")
    os.makedirs(src, exist_ok=True)
    arcs = archives(game)
    loose = loose_textures(game)
    print(f"{len(arcs)} archives, {len(loose)} loose textures")
    items = {}      # id -> entry
    terrain = {}    # (map, level) -> {(col, row): id}
    skipped = {}
    with ProcessPoolExecutor(jobs) as pool:
        results = list(zip(arcs, pool.map(_extract_archive, arcs)))
        results.append(("Content\\Textures", _extract_loose((loose, game))))
        for path, rows in results:
            arc = os.path.relpath(path, game) if os.path.isabs(path) else path
            for name, png, w, h, mode, reason in rows:
                if png is None:
                    skipped[f"{arc}:{name}"] = reason
                    continue
                if SKIP_RE.search(name):
                    skipped[name] = "frontend/hud"
                    continue
                if min(w, h) < MIN_SIZE:
                    skipped[name] = "small"
                    continue
                pid = hashlib.sha1(png).hexdigest()[:16]
                e = items.get(pid)
                if e is None:
                    im = Image.open(io.BytesIO(png))
                    kind = alpha_kind(np.asarray(im)[..., 3]) if mode == "RGBA" else "none"
                    e = items[pid] = {"w": w, "h": h, "alpha": kind, "names": [], "archives": []}
                    with open(os.path.join(src, pid + ".png"), "wb") as f:
                        f.write(png)
                if name not in e["names"]:
                    e["names"].append(name)
                if arc not in e["archives"]:
                    e["archives"].append(arc)
                t = TERRAIN_RE.search(name)
                if t and w == h:
                    mp, lvl = t[1].lower(), int(t[4])
                    raw = (ord(t[2].lower()) - 97, ord(t[3].lower()) - 97, int(t[5]), int(t[6]))
                    terrain.setdefault(f"{mp}_L{lvl}", {})[raw] = pid
    # Mosaics: only complete rectangles of equally sized tiles. The cell
    # letters count from the far corner: column = last - second letter,
    # row = last - first letter (fitted by edge continuity on trop01 and
    # eaton02); the subtile digits are column, row inside the cell.
    mosaics = {}
    for key, raw_cells in terrain.items():
        per = 2 ** int(key.rsplit("_L", 1)[1])
        last_r = max(k[0] for k in raw_cells)
        last_c = max(k[1] for k in raw_cells)
        cells = {}
        for (ri, ci, xx, yy), pid in raw_cells.items():
            cells[f"{(last_c - ci) * per + xx},{(last_r - ri) * per + yy}"] = pid
        cols = max(int(k.split(",")[0]) for k in cells) + 1
        rows = max(int(k.split(",")[1]) for k in cells) + 1
        sizes = {items[p]["w"] for p in cells.values()}
        if len(cells) == cols * rows and len(sizes) == 1 and cols * rows > 1:
            mosaics[key] = {"cols": cols, "rows": rows, "tile": sizes.pop(), "cells": cells}
            for p in cells.values():
                items[p]["mosaic"] = key
    manifest = {"scale": SCALE, "items": items, "mosaics": mosaics, "skipped": skipped}
    with open(os.path.join(work, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=0)
    alone = sum(1 for e in items.values() if "mosaic" not in e)
    print(f"{len(items)} unique textures ({alone} single, {len(items) - alone} in {len(mosaics)} terrain mosaics), "
          f"{len(skipped)} skipped")


# ---------------------------------------------------------------------------
# prepare
# ---------------------------------------------------------------------------

HIDDEN_DETAIL = 2.0  # mean RGB step between neighbours under alpha 0; key colours measure 0-2


def hidden_detail(rgb, a):
    """Mean summed RGB difference between horizontal neighbours that both
    have alpha 0 (0 for a flat key colour). Of the 1876 textures with alpha
    0 texels, 818 measure below 2 and the rest spread from 2 to over 40."""
    z = a == 0
    zz = z[:, 1:] & z[:, :-1]
    if not zz.any():
        return 0.0
    c = rgb.astype(np.int32)
    return float(np.abs(c[:, 1:] - c[:, :-1]).sum(2)[zz].mean())


def bleed(rgb, a):
    """Fills the colour of fully transparent texels from opaque neighbours
    (push-pull), so the upscaler sees no key colour around cut-outs. Only
    where that colour is a flat key colour: where it holds painted detail
    the alpha is not (only) transparency and the game draws those texels
    (2026-12-09: the civilian car textures\\_1acbr1.tga, alpha 0 on its
    hood, front and back, was drawn near black; the cockpit dash
    textures\\cdash1.tga took a green wash). Kept as they are then."""
    rgb = rgb.astype(np.float32)
    w = (a > 0).astype(np.float32)
    if w.min() > 0:
        return rgb
    if hidden_detail(rgb, a) >= HIDDEN_DETAIL:
        return rgb
    levels = [(rgb * w[..., None], w)]
    while min(levels[-1][1].shape) > 1:
        c, ww = levels[-1]
        h2, w2 = (c.shape[0] + 1) // 2, (c.shape[1] + 1) // 2
        cp = np.zeros((h2 * 2, w2 * 2, 3), np.float32)
        wp = np.zeros((h2 * 2, w2 * 2), np.float32)
        cp[:c.shape[0], :c.shape[1]] = c
        wp[:ww.shape[0], :ww.shape[1]] = ww
        cs = cp.reshape(h2, 2, w2, 2, 3).sum((1, 3))
        ws = wp.reshape(h2, 2, w2, 2).sum((1, 3))
        levels.append((cs, ws))
    fill = levels[-1][0] / np.maximum(levels[-1][1], 1e-6)[..., None]
    for c, ww in reversed(levels[:-1]):
        up = np.repeat(np.repeat(fill, 2, 0), 2, 1)[:c.shape[0], :c.shape[1]]
        mine = c / np.maximum(ww, 1e-6)[..., None]
        fill = np.where((ww > 0)[..., None], mine, up)
    out = np.where((a > 0)[..., None], rgb, fill)
    return out


def load_src(work, pid):
    im = Image.open(os.path.join(work, "src", pid + ".png"))
    arr = np.asarray(im)
    if arr.shape[2] == 4:
        return arr[..., :3], arr[..., 3]
    return arr, None


def mosaic_src(work, m):
    t = m["tile"]
    rgb = np.zeros((m["rows"] * t, m["cols"] * t, 3), np.uint8)
    for k, pid in m["cells"].items():
        c, r = (int(v) for v in k.split(","))
        rgb[r * t:(r + 1) * t, c * t:(c + 1) * t] = load_src(work, pid)[0]
    return rgb


def _prepare_one(args):
    work, uid, kind = args
    out = os.path.join(work, "in", uid + ".png")
    if os.path.exists(out):
        return
    man = _manifest(work)
    if kind == "mosaic":
        rgb = mosaic_src(work, man["mosaics"][uid[2:]]).astype(np.float32)
        mode = "reflect"
    else:
        rgb, a = load_src(work, uid)
        rgb = bleed(rgb, a) if a is not None else rgb.astype(np.float32)
        # Sky panels meet other panels at their edges, not themselves: a
        # wrapped border drew a seam line where two panels meet.
        sky = any(SKY_RE.search(n) for n in man["items"][uid]["names"])
        mode = "edge" if sky else "wrap"
    padded = np.pad(rgb, ((PAD, PAD), (PAD, PAD), (0, 0)), mode=mode)
    Image.fromarray(np.clip(padded + 0.5, 0, 255).astype(np.uint8)).save(out, compress_level=1)


_MAN = {}


def _manifest(work):
    if work not in _MAN:
        with open(os.path.join(work, "manifest.json")) as f:
            _MAN[work] = json.load(f)
    return _MAN[work]


def units(man):
    """Upscale units: 'm_<mosaic>' for terrain mosaics, '<id>' otherwise."""
    out = [("m_" + k, "mosaic") for k in man["mosaics"]]
    out += [(pid, "single") for pid, e in man["items"].items() if "mosaic" not in e]
    return out


def cmd_prepare(work, jobs):
    os.makedirs(os.path.join(work, "in"), exist_ok=True)
    us = units(_manifest(work))
    with ProcessPoolExecutor(jobs) as pool:
        list(pool.map(_prepare_one, [(work, u, k) for u, k in us], chunksize=16))
    print(f"{len(us)} inputs in {os.path.join(work, 'in')}")


# ---------------------------------------------------------------------------
# upscale
# ---------------------------------------------------------------------------

def cmd_upscale(work, gpu):
    exe_dir = os.environ.get("REALESRGAN_DIR", r"C:\tools\realesrgan-ncnn-vulkan")
    exe = os.path.join(exe_dir, "realesrgan-ncnn-vulkan.exe")
    work = os.path.abspath(work)  # realesrgan runs in its own folder (models\)
    src, dst = os.path.join(work, "in"), os.path.join(work, "out")
    os.makedirs(dst, exist_ok=True)
    # Only what is not done yet (resumable): realesrgan takes a folder, so the
    # remaining inputs go through a folder of hard links.
    todo_dir = os.path.join(work, "todo")
    os.makedirs(todo_dir, exist_ok=True)
    for f in os.listdir(todo_dir):
        os.remove(os.path.join(todo_dir, f))
    done = set(os.listdir(dst))
    todo = [f for f in sorted(os.listdir(src)) if f not in done]
    for f in todo:
        os.link(os.path.join(src, f), os.path.join(todo_dir, f))
    print(f"{len(todo)} to upscale ({len(done)} done)", flush=True)
    if not todo:
        return
    cmd = [exe, "-i", todo_dir, "-o", dst, "-n", "realesrgan-x4plus", "-s", "4", "-f", "png", "-j", "2:4:2"]
    if gpu is not None:
        cmd += ["-g", str(gpu)]
    subprocess.run(cmd, check=True, cwd=exe_dir)
    for f in os.listdir(todo_dir):
        os.remove(os.path.join(todo_dir, f))


# The detail model (2026-12-04, owner: x4plus was "too conservative", the
# pack looked like the original): 4x-PBRify-UpscalerV4 (Kim2091, CC0, a
# DAT2 model made for 2000s game textures; PBRify_Remix release v1.7.2,
# Models\4x-PBRify-UpscalerV4.safetensors). It draws grass, grit and edges
# where x4plus smoothed them away. Sky panels stay on x4plus: on soft cloud
# gradients PBRify draws a cloth-like cross-hatch. Runs through PyTorch
# (spandrel loads the model) on the GPU in bfloat16 (float16 overflows).
DETAIL_MODEL = os.environ.get("HDTEX_DETAIL_MODEL",
                              r"C:\tools\upscale-models\pbrify\4x-PBRify-UpscalerV4.safetensors")
DETAIL_OUT = "out-detail"
TILE = 384      # model input tile (core), with TILE_PAD context on each side
TILE_PAD = 32


def is_sprite_unit(man, uid):
    """A single texture with alpha other than a 'Mech skin base (its alpha is
    the camouflage mask) and the 'Mech shadow mask: trees, bushes, cut-outs,
    effects. Their colour comes from --sprite-dir (owner, 2026-12-04: the
    boosted detail model made foliage glitter)."""
    if uid.startswith("m_"):
        return False
    e = man["items"][uid]
    if e["alpha"] == "none":
        return False
    return not any(CAMO_BASE_RE.match(n.lower()) or n.lower().endswith("shadowmask.tga") for n in e["names"])


# Vegetation sprites: cut-outs whatever their alpha (the game alpha-tests them
# "not 0" without blending, so a soft alpha drew as texel blocks).
VEG_RE = re.compile(r"(tree|bush|shrub|plant|fern|grass|cactus|palm|flower|weed|reed|foliage|leaf|leaves)", re.I)
MIP_RE = re.compile(r"^(.*)_mip(\d)\.tga$", re.I)
_MIP_INDEX = {}


def mip_top(work, man, uid, folder):
    """For a sprite shipped as one file per level (tree_desert_palm01_mip1 ..
    _mip5: the game switches files with distance), the sharpest level of the
    same sprite that has a picture in folder (the one upscaled), else None.
    Smaller levels are made from it (owner, 2026-12-04: the far files still
    showed the original's pixel steps)."""
    key = (work, folder)
    if key not in _MIP_INDEX:
        idx = {}
        for pid, e in man["items"].items():
            for n in e["names"]:
                m = MIP_RE.match(n.lower())
                if m:
                    idx.setdefault(m[1], []).append((int(m[2]), pid))
        _MIP_INDEX[key] = idx
    for n in man["items"][uid]["names"]:
        m = MIP_RE.match(n.lower())
        if not m:
            continue
        for level, pid in sorted(_MIP_INDEX[key].get(m[1], [])):
            if level >= int(m[2]):
                break
            if os.path.exists(os.path.join(work, folder, pid + ".png")) and \
                    os.path.exists(os.path.join(work, ALPHA_OUT, pid + ".png")):
                return pid
    return None


def is_sky_unit(man, uid):
    return not uid.startswith("m_") and any(SKY_RE.search(n) for n in man["items"][uid]["names"])


def frozen(work):
    """(texture ids, map names) the owner approved (freeze.py, frozen.json in
    the work folder; 2026-12-09: "considered good and shouldn't be touched
    anymore"). Empty when there is no such file."""
    path = os.path.join(work, "frozen.json")
    if not os.path.exists(path):
        return set(), set()
    with open(path) as f:
        d = json.load(f)
    return set(d.get("textures", [])), set(d.get("maps", []))


def is_frozen(unit, ids, maps):
    if unit.startswith("m_"):
        return unit[2:].rsplit("_", 1)[0].lower() in maps
    return unit in ids


def read_only(path):
    """A scope file: one upscale unit per line ('m_<mosaic>' or a texture id)."""
    if not path:
        return None
    with open(path) as f:
        return {line.strip() for line in f if line.strip() and not line.startswith("#")}


ALPHA_IN = "in-alpha"
ALPHA_OUT = "out-alpha"


def cmd_prepare_alpha(work, only=None):
    """The alpha of textures with alpha as a grey picture (work\\in-alpha),
    padded as the colour: upscaled by a model, the outline of a cut-out or of
    the 'Mech shadow mask comes out as clean edges where Lanczos kept the
    original's pixel staircase (2026-12-04: the stepped 'Mech shadow)."""
    man = _manifest(work)
    os.makedirs(os.path.join(work, ALPHA_IN), exist_ok=True)
    n = 0
    for pid, e in man["items"].items():
        if e["alpha"] == "none" or "mosaic" in e or (only is not None and pid not in only):
            continue
        out = os.path.join(work, ALPHA_IN, pid + ".png")
        if os.path.exists(out):
            continue
        _, a = load_src(work, pid)
        padded = np.pad(a, PAD, mode="wrap")
        Image.fromarray(padded).convert("RGB").save(out, compress_level=1)
        n += 1
    print(f"{n} alpha inputs in {os.path.join(work, ALPHA_IN)}")


def cmd_upscale_detail(work, model_path, out_name=DETAIL_OUT, only=None, sky=False, alpha=False):
    import torch
    torch.backends.cudnn.enabled = False  # MIOpen batch norm fails on ROCm (gfx1201)
    from spandrel import ModelLoader
    man = _manifest(work)
    src, dst = os.path.join(work, ALPHA_IN if alpha else "in"), os.path.join(work, out_name)
    os.makedirs(dst, exist_ok=True)
    done = set(os.listdir(dst))
    if alpha:
        todo = [f for f in sorted(os.listdir(src)) if f not in done and (only is None or f[:-4] in only)]
    else:
        # Sky panels only with sky=True (models that leave soft gradients alone).
        todo = [u + ".png" for u, _ in units(man) if is_sky_unit(man, u) == sky and u + ".png" not in done
                and (only is None or u in only)]
    print(f"{len(todo)} to upscale with {os.path.basename(model_path)} ({len(done)} done)", flush=True)
    if not todo:
        return
    d = ModelLoader().load_from_file(model_path)
    s = d.scale
    model = d.model.cuda().eval().to(torch.bfloat16)

    def run(x):
        t = torch.from_numpy(x).permute(2, 0, 1)[None].cuda().to(torch.bfloat16) / 255
        with torch.no_grad():
            o = model(t)
        return o[0].float().clamp(0, 1).permute(1, 2, 0).cpu().numpy() * 255

    import time
    t0 = time.time()
    for i, f in enumerate(todo):
        rgb = np.asarray(Image.open(os.path.join(src, f)).convert("RGB"))
        h, w = rgb.shape[:2]
        if max(h, w) <= TILE + 2 * TILE_PAD:
            out = run(rgb)
        else:
            # Tiles with context (the input already carries the texture's
            # own padding, so edge tiles take their context from it too).
            ext = np.pad(rgb, ((TILE_PAD, TILE_PAD), (TILE_PAD, TILE_PAD), (0, 0)), mode="edge")
            out = np.zeros((h * s, w * s, 3), np.float32)
            for y in range(0, h, TILE):
                for x in range(0, w, TILE):
                    th, tw = min(TILE, h - y), min(TILE, w - x)
                    o = run(ext[y:y + th + 2 * TILE_PAD, x:x + tw + 2 * TILE_PAD])
                    out[y * s:(y + th) * s, x * s:(x + tw) * s] = \
                        o[TILE_PAD * s:(TILE_PAD + th) * s, TILE_PAD * s:(TILE_PAD + tw) * s]
        tmp = os.path.join(dst, f + ".tmp")
        Image.fromarray(np.clip(out + 0.5, 0, 255).astype(np.uint8)).save(tmp, "PNG", compress_level=1)
        os.replace(tmp, os.path.join(dst, f))
        if i % 100 == 0:
            el = time.time() - t0
            print(f"  {i + 1}/{len(todo)}, {el / 60:.1f} min, about {el / (i + 1) * (len(todo) - i - 1) / 60:.0f} min left",
                  flush=True)


# ---------------------------------------------------------------------------
# finish
# ---------------------------------------------------------------------------

K = np.uint64(0x9E3779B97F4A7C15)
_POW = {}


def _powers(n):
    if n not in _POW:
        p = np.full(n, K, np.uint64)
        p[0] = 1
        with np.errstate(over="ignore"):
            _POW[n] = np.cumprod(p, dtype=np.uint64)
    return _POW[n]


def _mix(z):
    z = int(z) & 0xFFFFFFFFFFFFFFFF
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & 0xFFFFFFFFFFFFFFFF
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & 0xFFFFFFFFFFFFFFFF
    return z ^ (z >> 31)


def hd_key(rgb8):
    """Must match HdKey in src/hook/hdtex_pack.cpp: top 4 bits of R, G, B
    per texel (row-major, top row first) as (r<<8)|(g<<4)|b, summed with
    powers of K (mod 2^64), then the size folded in and mixed."""
    h, w = rgb8.shape[:2]
    v = ((rgb8[..., 0].astype(np.uint64) >> 4) << 8) | ((rgb8[..., 1].astype(np.uint64) >> 4) << 4) | \
        (rgb8[..., 2].astype(np.uint64) >> 4)
    with np.errstate(over="ignore"):
        s = np.sum(v.reshape(-1) * _powers(w * h), dtype=np.uint64)
    return _mix(int(s) ^ ((w << 32) | h))


def alpha_key(a8):
    """Must match AlphaKey in src/hook/hdtex_pack.cpp: the top four bits of
    the alpha per texel, hashed as hd_key. The game uploads alpha as it is
    in the file (measured with [debug] tex_dump), so textures with the same
    colours and a different alpha (masks, shadows) get different keys."""
    h, w = a8.shape[:2]
    v = a8.astype(np.uint64) >> 4
    with np.errstate(over="ignore"):
        s = np.sum(v.reshape(-1) * _powers(w * h), dtype=np.uint64)
    return _mix(int(s) ^ ((w << 32) | h) ^ 0xA1FA)


def _quant(x, bits, rounding):
    x = x.astype(np.int32)
    m = (1 << bits) - 1
    q = (x * m + 127) // 255 if rounding == "mul" else np.minimum((x + (1 << (7 - bits))) >> (8 - bits), m)
    return np.round(q * 255.0 / m).astype(np.uint8)  # widened as the backend widens


def key_variants(rgb, a):
    """Keys for the conversions the game may apply before the upload. GameOS
    scales colours by 255/256 (x * 255 >> 8: every channel one lower,
    measured on eaton01's terrain) before it converts a texture."""
    bases = [rgb, ((rgb.astype(np.uint16) * 255) >> 8).astype(np.uint8)]
    if a is not None:
        for b in list(bases):
            z = b.copy()
            z[a == 0] = 0
            bases.append(z)
    # GameOS truncates to its 16-bit formats, which keeps the top four bits
    # the key uses, and uploads top row first: one key per base. (Measured
    # with [debug] tex_dump on a menu, MechLab and mission run, 2026-12-04:
    # every match was one of these; rounded and flipped variants never were.)
    return {hd_key(b) for b in bases}


def dds_header_bgra(w, h, levels):
    hdr = bytearray(128 + 20)
    hdr[0:4] = b"DDS "
    struct.pack_into("<IIIIIII", hdr, 4, 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000, h, w, w * 4, 0, levels)
    struct.pack_into("<II4s", hdr, 76, 32, 0x4, b"DX10")  # pixel format: FourCC DX10
    struct.pack_into("<I", hdr, 108, 0x1000 | 0x400000 | 0x8)  # caps: texture, mipmap, complex
    struct.pack_into("<IIIII", hdr, 128, 87, 3, 0, 1, 0)  # B8G8R8A8_UNORM, 2D, array 1
    return bytes(hdr)


def mip_chain(rgb, a, alpha_kind_):
    """Level 0 RGBA uint8 and its mips; hard alpha stays hard on every level."""
    levels = []
    img = Image.fromarray(np.dstack([rgb, a if a is not None else np.full(rgb.shape[:2], 255, np.uint8)]))
    w, h = img.size
    cur = img
    while True:
        arr = np.asarray(cur).copy()
        if alpha_kind_ == "binary":
            arr[..., 3] = np.where(arr[..., 3] >= 128, 255, 0)
        elif alpha_kind_ == "cutout":
            pass  # smooth on every level; the hook cuts at one half (sharp curves at any distance)
        elif alpha_kind_ == "smooth":
            # The game alpha-tests "not 0": the faint ringing Lanczos leaves
            # around edges would draw as specks.
            arr[..., 3][arr[..., 3] < 8] = 0
        levels.append(arr)
        if w == 1 and h == 1:
            break
        w, h = max(1, w // 2), max(1, h // 2)
        # Colour and alpha apart: Pillow scales RGBA premultiplied, which
        # left every alpha-0 texel black on the smaller levels (2026-12-09:
        # the civilian cars, whose alpha is a mask the game draws through,
        # turned black a few metres away; level 0 was right).
        f = Image.BOX if alpha_kind_ == "none" else Image.LANCZOS
        rgb_s = img.convert("RGB").resize((w, h), f)
        a_s = img.getchannel("A").resize((w, h), f)
        cur = Image.merge("RGBA", (*rgb_s.split(), a_s))
    return levels


def write_dds_bgra(path, levels):
    h, w = levels[0].shape[:2]
    with open(path, "wb") as f:
        f.write(dds_header_bgra(w, h, len(levels)))
        for lv in levels:
            f.write(lv[..., [2, 1, 0, 3]].tobytes())


def _finish_one(args):
    work, pack, uid, kind, ai, texconv, opts = args
    man = _manifest(work)
    out_png = os.path.join(work, "out", uid + ".png")
    if not os.path.exists(out_png):
        return uid, None, "not upscaled"
    # The detail model's picture when there is one (sky: never), used as it
    # is (no Lanczos share: that share is what kept the pack looking like
    # the original); the x4plus mix otherwise and as the shrink-back
    # fallback.
    sprite = is_sprite_unit(man, uid) and opts.get("sprite_dir")
    detail_dir = (opts["sky_dir"] if is_sky_unit(man, uid) else
                  opts["sprite_dir"] if sprite else opts["detail_dir"])
    top = mip_top(work, man, uid, opts["sprite_dir"]) if sprite else None
    detail_png = os.path.join(work, detail_dir or "-", (top or uid) + ".png")
    detail = os.path.exists(detail_png)
    newest = max(os.path.getmtime(out_png), os.path.getmtime(detail_png) if detail else 0)
    # Already built (a rerun after an interruption): only the keys.
    pids = list(man["mosaics"][uid[2:]]["cells"].values()) if kind == "mosaic" else [uid]
    raws = [os.path.join(work, opts["raw_dir"], p + ".dds") for p in pids]
    if all(os.path.exists(r) and os.path.getmtime(r) >= newest for r in raws):
        return uid, [(p, r) + _keys(work, p) for p, r in zip(pids, raws)], ""
    up = np.asarray(Image.open(out_png).convert("RGB"), np.float32)
    up = up[PAD * SCALE:-PAD * SCALE, PAD * SCALE:-PAD * SCALE]
    det = None
    if detail:
        det = np.asarray(Image.open(detail_png).convert("RGB"), np.float32)
        det = det[PAD * SCALE:-PAD * SCALE, PAD * SCALE:-PAD * SCALE]
        if top and det.shape != up.shape:
            det = np.asarray(Image.fromarray(np.clip(det + 0.5, 0, 255).astype(np.uint8))
                             .resize((up.shape[1], up.shape[0]), Image.LANCZOS), np.float32)
        if det.shape != up.shape:
            det = None
    if kind == "mosaic":
        m = man["mosaics"][uid[2:]]
        src = mosaic_src(work, m)
        pieces = []
        t = m["tile"] * SCALE
        for k, pid in m["cells"].items():
            c, r = (int(v) for v in k.split(","))
            cut = (slice(r * t, (r + 1) * t), slice(c * t, (c + 1) * t))
            pieces.append((pid, up[cut], None if det is None else det[cut]))
    else:
        pieces = [(uid, up, det)]
    results = []
    for pid, ai_rgb, det_rgb in pieces:
        e = man["items"][pid]
        rgb8, a = load_src(work, pid)
        size = (e["w"] * SCALE, e["h"] * SCALE)
        lz = np.asarray(Image.fromarray(rgb8).resize(size, Image.LANCZOS), np.float32)
        if ai_rgb.shape[:2] != lz.shape[:2]:
            return uid, None, f"size {ai_rgb.shape} vs {lz.shape}"
        rgb = np.clip(ai_rgb * ai + lz * (1 - ai) + 0.5, 0, 255).astype(np.uint8)
        if det_rgb is not None:
            # Candidates, first that passes: the model's picture with its
            # detail strengthened (owner, 2026-12-04: "a little more
            # aggressive on the detail", then "push it further"), each
            # --boost in turn, then as it is. A boost is fine/sigma (fine
            # detail: + fine * (detail - blur(sigma))) and optionally
            # clarity/sigma (the same at a larger radius: panels, grime,
            # relief); both average out when scaled back.
            cands = [(boost_detail(det_rgb, b), "boost " + "/".join(f"{v:g}" for v in b))
                     for b in ([] if sprite else opts.get("boosts", []))]
            cands.append((det_rgb, "model"))
            # Shrink-back check (owner condition, AGENTS.md #69): scaled
            # back to the original size the picture must match the original.
            for c, what in cands:
                cand = np.clip(c + 0.5, 0, 255).astype(np.uint8)
                err = shrink_error(cand, rgb8, a)
                if err <= SHRINK_LIMIT:
                    rgb = cand
                    break
                _note_fallback(work, pid, err, what)
        a_up = None
        if a is not None:
            a_up = np.asarray(Image.fromarray(a).resize(size, Image.LANCZOS))
            alpha_png = os.path.join(work, ALPHA_OUT, (top or pid) + ".png")
            if opts.get("model_alpha") and os.path.exists(alpha_png):
                m = np.asarray(Image.open(alpha_png).convert("L"))[PAD * SCALE:-PAD * SCALE, PAD * SCALE:-PAD * SCALE]
                if top and m.shape != a_up.shape:
                    m = np.asarray(Image.fromarray(m).resize((a_up.shape[1], a_up.shape[0]), Image.BOX))
                if m.shape == a_up.shape:
                    a_up = m
            if sprite and opts.get("alpha_blur"):
                # Cut-out sprites (owner, 2026-12-04: Merc Alley's trees and
                # bushes): the model keeps the original's 1-bit pixel staircase;
                # softened a little before the cut, the outline comes out as
                # curves (radius 2 of the 4x picture: thin fronds survive, 4
                # rounded them off).
                from PIL import ImageFilter
                a_up = np.asarray(Image.fromarray(a_up).filter(ImageFilter.GaussianBlur(opts["alpha_blur"])))
            if sprite and opts.get("alpha_source") and (e["alpha"] == "binary" or
                                                        (top and man["items"][top]["alpha"] == "binary") or
                                                        VEG_RE.search(e["names"][0])):
                # The outline rebuilt from the original alpha instead (owner,
                # 2026-12-04: close trees still showed steps): softened by
                # alpha_source original texels, upscaled with a cubic and cut at
                # one half by the hook, it is a smooth curve through the
                # original's outline (the model copied each 1-texel step of a
                # spiky edge as a 4-texel block).
                import cv2
                _, a_src = load_src(work, top or pid)
                if a_src is not None:
                    hs, ws = a_src.shape
                    soft = cv2.GaussianBlur(a_src.astype(np.float32), (0, 0), opts["alpha_source"])
                    big = cv2.resize(soft, (ws * SCALE, hs * SCALE), interpolation=cv2.INTER_CUBIC)
                    if big.shape != a_up.shape:
                        big = cv2.resize(big, (a_up.shape[1], a_up.shape[0]), interpolation=cv2.INTER_AREA)
                    a_up = np.clip(big + 0.5, 0, 255).astype(np.uint8)
            cutout = bool(sprite and opts.get("alpha_blur") and
                          (e["alpha"] == "binary" or (top and man["items"][top]["alpha"] == "binary") or
                           VEG_RE.search(e["names"][0])))
            if e["alpha"] == "binary" and not cutout and opts.get("binary_edge"):
                # A 1-bit mask the game alpha-tests that is not a sprite
                # (crane and oil rig lattices, railings; owner 2026-12-09:
                # "stands could be anti aliased or higher resolution"): the
                # outline from the original alpha, cubic 4x, blurred by
                # binary_edge 4x pixels and cut at one half, so a painted
                # staircase becomes a straight edge (3: straight braces,
                # corners slightly rounded; UltraSharp drew lumpy edges).
                from PIL import ImageFilter
                _, a_src = load_src(work, pid)
                if a_src is not None:
                    big = Image.fromarray(a_src).resize((a_up.shape[1], a_up.shape[0]), Image.BICUBIC)
                    a_up = np.asarray(big.filter(ImageFilter.GaussianBlur(opts["binary_edge"])))
            if e["alpha"] == "binary" and not cutout:
                a_up = np.where(a_up >= 128, 255, 0).astype(np.uint8)
        else:
            cutout = False
        raw = os.path.join(work, opts["raw_dir"], pid + ".dds")
        write_dds_bgra(raw, mip_chain(rgb, a_up, "cutout" if cutout else e["alpha"]))
        results.append((pid, raw) + _keys(work, pid))
    return uid, results, ""


def boost_detail(det, b):
    """det + fine * (det - blur(sigma)) [+ clarity * (det - blur(sigma2))];
    b = (fine, sigma[, clarity, sigma2]), in output (4x) pixels."""
    from PIL import ImageFilter

    def blur(sigma):
        im = Image.fromarray(np.clip(det + 0.5, 0, 255).astype(np.uint8))
        return np.asarray(im.filter(ImageFilter.GaussianBlur(sigma)), np.float32)

    out = det + b[0] * (det - blur(b[1]))
    if len(b) >= 4 and b[2]:
        out = out + b[2] * (det - blur(b[3]))
    return out


SHRINK_LIMIT = 6.0  # mean absolute difference per channel, 0..255


def shrink_error(up8, rgb8, a):
    """The upscaled picture scaled back (box) against the original, over
    the texels that are drawn (alpha > 0)."""
    h, w = rgb8.shape[:2]
    back = np.asarray(Image.fromarray(up8).resize((w, h), Image.BOX), np.float32)
    d = np.abs(back - rgb8.astype(np.float32)).mean(2)
    if a is not None and (a > 0).any():
        d = d[a > 0]
    return float(d.mean())


def _note_fallback(work, pid, err, what="model"):
    with open(os.path.join(work, "shrink-fallback.log"), "a") as f:
        f.write(f"{pid} {what} {err:.2f}\n")


def _keys(work, pid):
    """(colour keys, alpha key or None for an opaque texture)."""
    rgb8, a = load_src(work, pid)
    opaque = a is None or _manifest(work)["items"][pid]["alpha"] == "none"
    return key_variants(rgb8, a), (None if opaque else alpha_key(a))


def _same_picture(work, pids):
    """True when the textures are the same picture for the eye (copies with
    a few changed texels): any of them may stand for the others."""
    first = None
    for p in pids:
        rgb, a = load_src(work, p)
        arr = np.dstack([rgb, a if a is not None else np.full(rgb.shape[:2], 255, np.uint8)]).astype(np.float32)
        if first is None:
            first = arr
        elif arr.shape != first.shape or np.abs(arr - first).mean() > 2.0:
            return False
    return True


def write_index(work, pack, entries, cutouts=frozenset()):
    """entries: [(pid, colour keys, alpha key or None)]. A key (with its
    alpha key) that two different pictures share is left out: the hook could
    not tell them apart and the game keeps its own texture there."""
    groups = {}
    for pid, keys, akey in entries:
        for k in keys:
            groups.setdefault((k, akey), set()).add(pid)
    lines, dropped = [], 0
    for (k, akey), pids in groups.items():
        pids = sorted(pids)
        if len(pids) > 1 and not _same_picture(work, pids):
            dropped += 1
            continue
        flag = "c" if pids[0] in cutouts else "a"
        lines.append(f"{k:016x} {pids[0]}.dds " + ("o" if akey is None else f"{flag} {akey:016x}"))
    with open(os.path.join(pack, "index.txt"), "w") as f:
        f.write("# MW4 upscaled textures (issue #69): <key> <file> o (opaque)"
                " | <key> <file> a <alpha key>\n")
        f.writelines(line + "\n" for line in sorted(lines))
    print(f"index: {len(lines)} keys, {dropped} ambiguous keys left out", flush=True)


SIG_N = 8  # signature: SIG_N x SIG_N cells


def signature(rgb8, a):
    """8 x 8 average colours over the drawn texels (alpha > 0; all for an
    opaque texture) and a mask of the cells that have any."""
    h, w = rgb8.shape[:2]
    ys = (np.arange(h) * SIG_N) // h
    xs = (np.arange(w) * SIG_N) // w
    cell = ys[:, None] * SIG_N + xs[None, :]
    wgt = (a > 0).astype(np.float64) if a is not None else np.ones((h, w))
    sums = np.zeros((SIG_N * SIG_N, 3))
    cnt = np.bincount(cell.ravel(), weights=wgt.ravel(), minlength=SIG_N * SIG_N)
    for ch in range(3):
        sums[:, ch] = np.bincount(cell.ravel(), weights=(rgb8[..., ch] * wgt).ravel(), minlength=SIG_N * SIG_N)
    mask = 0
    out = np.zeros((SIG_N * SIG_N, 3), np.uint8)
    for i in range(SIG_N * SIG_N):
        if cnt[i] > 0:
            mask |= 1 << i
            out[i] = np.clip(sums[i] / cnt[i] + 0.5, 0, 255).astype(np.uint8)
    return mask, out


def _write_sig_file(work, pack, items):
    """pack\\sigs.txt from (pid, kind, alpha key or None) items. Pictures of
    the same size, kind and alpha key whose signatures are within 1 level of
    one already written are the same picture (duplicates across archives)
    and are left out, so they do not tie in the hook's lookup."""
    man = _manifest(work)
    groups = {}
    lines = []
    for pid, kind, akey in sorted(items):
        if pid not in man["items"]:
            continue
        rgb8, a = load_src(work, pid)
        e = man["items"][pid]
        mask, sig = signature(rgb8, a if e["alpha"] != "none" else None)
        g = groups.setdefault((e["w"], e["h"], kind, akey), [])
        v = sig.astype(np.float32).ravel()
        if any(m == mask and np.abs(o - v).mean() < 1.0 for m, o in g):
            continue
        g.append((mask, v))
        lines.append(f"{pid}.dds {e['w']} {e['h']} {kind} {'-' if akey is None else f'{akey:016x}'} "
                     f"{mask:016x} {sig.tobytes().hex()}")
    with open(os.path.join(pack, "sigs.txt"), "w") as f:
        f.write("# MW4 upscaled textures (issue #69): colour signatures, see tools/hdtextures/build.py write_sigs\n")
        f.writelines(line + "\n" for line in lines)
    print(f"sigs: {len(lines)} pictures in {pack}", flush=True)


def write_sigs(work, pack, entries, cutouts=frozenset()):
    """pack\\sigs.txt, for the hook's second lookup. For some pilots the game
    uploads every texture with its tone changed (2026-12-04: about gamma 1.1
    darker; alpha unchanged), so no exact key matches. One line per picture:
        <file> <w> <h> <o|a|c> <alpha key hex or -> <mask hex> <hex 8x8 RGB>
    8 x 8 average colours over the drawn texels, and the cells that have any.
    The hook fits a gain and gamma per candidate of the same size and alpha
    key and takes a clear best fit (hdtex_pack.cpp FindBySignature)."""
    _write_sig_file(work, pack, [(pid, "o" if akey is None else ("c" if pid in cutouts else "a"), akey)
                                 for pid, _, akey in entries])


def cmd_sigs(work, pack):
    """sigs.txt for an existing pack (also a merged one), from its index.txt."""
    items = set()
    for line in open(os.path.join(pack, "index.txt")):
        f = line.split()
        if len(f) < 3 or line.startswith("#"):
            continue
        items.add((f[1][:-4], f[2], int(f[3], 16) if len(f) > 3 else None))
    _write_sig_file(work, pack, items)


def write_camo(work, pack, done):
    """pack\\camo.txt: what the hook needs to recognise a skin the game
    painted (CAMO_BASE_RE / CAMO_SKIN_RE) and paint it again from the
    upscaled files. One 'points' line (CAMO_POINTS texel positions on a
    512 grid, x,y), then per base and camouflage picture of every level
    (0 = 512 .. 5 = 16; the points divided by the level's size) its texels
    at those points:
        base <level> <size> <dds> <name> <hex r g b a per point>
        camo <level> <size> <dds> <name> <hex r g b per point>
    The dds is the upscaled level-0 picture of the same 'Mech or
    camouflage (best detail for every level)."""
    man = _manifest(work)
    rng = np.random.default_rng(69)
    pts = rng.integers(0, 512, (CAMO_POINTS, 2))
    by_name = {}
    for pid, e in man["items"].items():
        for n in e["names"]:
            by_name.setdefault(n.lower(), []).append(pid)

    def level0_dds(name, level):
        # Same picture at level 0 (512): <stem>0.tga; several copies (user
        # missions bring their own): the one from the same archive set.
        stem = name[:-5] + "0.tga"
        cands = [p for p in by_name.get(stem, []) if p in done]
        return cands[0] if cands else None

    out = ["points " + " ".join(f"{x},{y}" for x, y in pts)]
    counts = {"base": 0, "camo": 0}
    for pid, e in sorted(man["items"].items()):
        for n in e["names"]:
            n = n.lower()
            mb, ms = CAMO_BASE_RE.match(n), CAMO_SKIN_RE.match(n)
            if not (mb or ms):
                continue
            level = int((mb or ms)[1])
            size = 512 >> level
            if e["w"] != size or e["h"] != size:
                continue
            hd = pid if level == 0 else level0_dds(n, level)
            if hd is None or hd not in done:
                continue
            rgb, a = load_src(work, pid)
            p = pts >> level
            if mb:
                if a is None:
                    continue
                v = np.dstack([rgb, a])[p[:, 1], p[:, 0]]
            else:
                v = rgb[p[:, 1], p[:, 0]]
            kind = "base" if mb else "camo"
            counts[kind] += 1
            out.append(f"{kind} {level} {size} {hd}.dds {n} {v.astype(np.uint8).tobytes().hex()}")
            break
    with open(os.path.join(pack, "camo.txt"), "w") as f:
        f.write("# MW4 painted 'Mech skins (issue #69), see tools/hdtextures/build.py write_camo\n")
        f.writelines(line + "\n" for line in out)
    print(f"camo: {counts['base']} base and {counts['camo']} camouflage pictures", flush=True)


def cmd_finish(work, pack, ai, texconv, jobs, tc_jobs, opts=None, only=None):
    opts = opts or {"detail_dir": DETAIL_OUT, "sky_dir": None, "raw_dir": "dds-raw"}
    man = _manifest(work)
    os.makedirs(pack, exist_ok=True)
    os.makedirs(os.path.join(work, opts["raw_dir"]), exist_ok=True)
    us = [(u, k) for u, k in units(man) if only is None or u in only]
    if not opts.get("unfreeze"):
        ids, maps = frozen(work)
        kept = [(u, k) for u, k in us if not is_frozen(u, ids, maps)]
        if len(kept) != len(us):
            print(f"{len(us) - len(kept)} approved (frozen) units left as they are (frozen.json; --unfreeze "
                  f"to override)", flush=True)
        us = kept
    entries = []
    failed = []
    raws = []
    with ProcessPoolExecutor(jobs) as pool:
        for uid, results, err in pool.map(_finish_one, [(work, pack, u, k, ai, texconv, opts) for u, k in us],
                                          chunksize=4):
            if err:
                failed.append((uid, err))
                continue
            for pid, raw, keys, akey in results:
                raws.append(raw)
                entries.append((pid, keys, akey))
    print(f"{len(raws)} textures, {len(failed)} failed", flush=True)
    for uid, err in failed[:20]:
        print("  failed:", uid, err)
    # Cut-out sprites (smooth alpha on every level, cut at one half by the
    # hook; owner 2026-12-04: far trees still showed the original's steps).
    cutouts = set()
    if opts.get("sprite_dir") and opts.get("alpha_blur"):
        for u, k in us:
            if k == "single" and is_sprite_unit(man, u):
                top = mip_top(work, man, u, opts["sprite_dir"])
                if man["items"][u]["alpha"] == "binary" or (top and man["items"][top]["alpha"] == "binary") or                         VEG_RE.search(man["items"][u]["names"][0]):
                    cutouts.add(u)
    write_index(work, pack, entries, cutouts)
    write_camo(work, pack, {pid for pid, _, _ in entries})
    write_sigs(work, pack, entries, cutouts)
    # BC7 with the mips kept (texconv uses the input's mip chain). Several
    # texconv processes at once: one process compresses its files one by
    # one and leaves most of the GPU idle. Resumable: done files are skipped.
    def done(raw):
        out = os.path.join(pack, os.path.basename(raw))
        return os.path.exists(out) and os.path.getmtime(out) >= os.path.getmtime(raw)
    todo = [r for r in raws if not done(r)]
    # Opaque: BC7. With alpha: BC3, whose alpha keeps exact 0 and 255. BC7
    # turned 0 into 1..15 on cut-out edges, and the game's alpha test
    # ("not 0") drew those texels as dark specks (2026-12-04, desert trees).
    has_alpha = {os.path.basename(r)[:-4] for r in todo
                 if man["items"][os.path.basename(r)[:-4]]["alpha"] != "none"}
    batches = []
    for fmt, files in (("BC7_UNORM", [r for r in todo if os.path.basename(r)[:-4] not in has_alpha]),
                       ("BC3_UNORM", [r for r in todo if os.path.basename(r)[:-4] in has_alpha])):
        batches += [(fmt, files[i:i + 32]) for i in range(0, len(files), 32)]
    print(f"compressing {len(todo)} ({len(raws) - len(todo)} done, {len(has_alpha)} with alpha) "
          f"with {tc_jobs} texconv processes", flush=True)

    def run(job):
        fmt, part = job
        subprocess.run([texconv, "-nologo", "-y", "-f", fmt, "-dx10", "-o", pack] + part,
                       check=True, stdout=subprocess.DEVNULL)
        return len(part)

    from concurrent.futures import ThreadPoolExecutor
    n = 0
    with ThreadPoolExecutor(tc_jobs) as tp:
        for k in tp.map(run, batches):
            n += k
            if n % 640 < 32:
                print(f"  compressed {n}/{len(todo)}", flush=True)
    print(f"pack: {pack}")


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("extract"); p.add_argument("game"); p.add_argument("work")
    p.add_argument("--jobs", type=int, default=os.cpu_count())
    p = sub.add_parser("prepare"); p.add_argument("work"); p.add_argument("--jobs", type=int, default=os.cpu_count())
    p = sub.add_parser("upscale"); p.add_argument("work"); p.add_argument("--gpu", type=int)
    p.add_argument("--detail", action="store_true", help="the detail model (PyTorch), into out-detail in the work folder")
    p.add_argument("--model", default=DETAIL_MODEL)
    p.add_argument("--out", default=DETAIL_OUT, help="output folder name in the work folder")
    p.add_argument("--only", help="scope file: upscale units, one per line")
    p.add_argument("--sky", action="store_true", help="the sky panels (only)")
    p.add_argument("--alpha", action="store_true", help="the alpha pictures (prepare-alpha) into out-alpha")
    p = sub.add_parser("finish"); p.add_argument("work"); p.add_argument("pack")
    p.add_argument("--ai", type=float, default=0.65)
    p.add_argument("--texconv", default=os.environ.get("TEXCONV", "texconv.exe"))
    p.add_argument("--jobs", type=int, default=os.cpu_count())
    p.add_argument("--tc-jobs", type=int, default=6)
    p.add_argument("--detail-dir", default=DETAIL_OUT, help="detail model output folder (work folder)")
    p.add_argument("--sky-dir", default=None, help="sky panels from this model output folder")
    p.add_argument("--raw-dir", default="dds-raw", help="uncompressed dds folder (work folder)")
    p.add_argument("--only", help="scope file: upscale units, one per line")
    p.add_argument("--model-alpha", action="store_true", help="alpha from out-alpha where there is one")
    p.add_argument("--sprite-dir", default=None, help="colour of cut-out sprites from this model output folder")
    p.add_argument("--alpha-blur", type=float, default=0.0, help="soften sprite alpha before the cut (4x px)")
    p.add_argument("--alpha-source", type=float, default=0.0,
                   help="cut-out outline from the original alpha softened by this many texels (0: the model's)")
    p.add_argument("--unfreeze", action="store_true",
                   help="also rebuild the textures the owner approved (frozen.json); normally left as they are")
    p.add_argument("--binary-edge", type=float, default=0.0,
                   help="1-bit masks that are not sprites: outline from the original alpha, blurred this much (4x px) and cut")
    p.add_argument("--boost", action="append", default=[],
                   help="fine/sigma[/clarity/sigma]: strengthen the detail model's detail; repeated: tried in turn")
    p = sub.add_parser("prepare-alpha"); p.add_argument("work"); p.add_argument("--only")
    p = sub.add_parser("sigs"); p.add_argument("work"); p.add_argument("pack")
    a = ap.parse_args()
    if a.cmd == "sigs":
        cmd_sigs(a.work, a.pack)
    elif a.cmd == "prepare-alpha":
        cmd_prepare_alpha(a.work, read_only(a.only))
    elif a.cmd == "extract":
        cmd_extract(a.game, a.work, a.jobs)
    elif a.cmd == "prepare":
        cmd_prepare(a.work, a.jobs)
    elif a.cmd == "upscale" and a.detail:
        cmd_upscale_detail(a.work, a.model, ALPHA_OUT if a.alpha else a.out, read_only(a.only), a.sky, a.alpha)
    elif a.cmd == "upscale":
        cmd_upscale(a.work, a.gpu)
    else:
        cmd_finish(a.work, a.pack, a.ai, a.texconv, a.jobs, a.tc_jobs,
                   {"detail_dir": a.detail_dir, "sky_dir": a.sky_dir, "raw_dir": a.raw_dir,
                    "model_alpha": a.model_alpha, "boosts": [tuple(float(v) for v in b.split("/")) for b in a.boost],
                    "sprite_dir": a.sprite_dir, "alpha_blur": a.alpha_blur,
                    "alpha_source": a.alpha_source, "binary_edge": a.binary_edge,
                    "unfreeze": a.unfreeze}, read_only(a.only))


if __name__ == "__main__":
    main()
