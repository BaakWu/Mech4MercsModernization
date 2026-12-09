"""Normal maps for upscaled textures (issue #71 experiment, 2026-12-09).

    normals.py <pack> <out dir> <texture id> [...] [--model PATH]

Runs PBRify's 1x normal model (PBRify_Remix 1.7.2, Models/1x-PBRify_NormalV3,
CC0: tangent-space normals from a game texture's colour) on each texture's
upscaled level 0 from the pack, writes <id>_normal.png and a preview sheet
<id>_lit.png: the colour as it is, the normal map, and the colour lit from
the upper left and from the right through the normals (normalised so a flat
surface keeps its colour). Needs texconv (TEXCONV) and the PyTorch setup of
`build.py upscale --detail`.
"""
import argparse
import os
import subprocess
import sys

import numpy as np
from PIL import Image

DEFAULT_MODEL = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "hd-textures-work",
                             "models", "1x-PBRify_NormalV3.pth")


def load_model(path):
    import torch
    from spandrel import ModelLoader
    d = ModelLoader().load_from_file(path)
    return d.model.cuda().eval().to(torch.bfloat16)


def run_model(model, rgb, tile=512, pad=32):
    """The model over an RGB uint8 picture in tiles (wrapped context)."""
    import torch
    h, w = rgb.shape[:2]
    src = np.pad(rgb, ((pad, pad), (pad, pad), (0, 0)), mode="wrap")
    out = np.zeros((h, w, 3), np.float32)
    with torch.no_grad():
        for y in range(0, h, tile):
            for x in range(0, w, tile):
                th, tw = min(tile, h - y), min(tile, w - x)
                blk = src[y:y + th + 2 * pad, x:x + tw + 2 * pad]
                t = torch.from_numpy(np.ascontiguousarray(blk)).permute(2, 0, 1)[None].cuda().to(torch.bfloat16) / 255
                r = model(t)[0].float().clamp(0, 1).permute(1, 2, 0).cpu().numpy()
                out[y:y + th, x:x + tw] = r[pad:pad + th, pad:pad + tw]
    return out


def lit(colour, normal, light, ambient=0.35):
    n = normal * 2 - 1
    n /= np.maximum(np.linalg.norm(n, axis=2, keepdims=True), 1e-6)
    lvec = np.float32(light) / np.linalg.norm(light)
    d = np.clip((n * lvec).sum(2), 0, 1)
    flat = ambient + (1 - ambient) * lvec[2]
    return np.clip(colour * ((ambient + (1 - ambient) * d) / flat)[..., None], 0, 1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pack")
    ap.add_argument("out")
    ap.add_argument("ids", nargs="+")
    ap.add_argument("--model", default=DEFAULT_MODEL)
    a = ap.parse_args()
    texconv = os.environ.get("TEXCONV", "texconv.exe")
    os.makedirs(a.out, exist_ok=True)
    tmp = os.path.join(a.out, "png")
    os.makedirs(tmp, exist_ok=True)
    model = load_model(a.model)
    for pid in a.ids:
        png = os.path.join(tmp, pid + ".png")
        if not os.path.exists(png):
            subprocess.run([texconv, "-ft", "png", "-y", "-o", tmp, os.path.join(a.pack, pid + ".dds")],
                           check=True, capture_output=True)
        rgba = np.asarray(Image.open(png).convert("RGBA"))
        rgb = rgba[..., :3]
        normal = run_model(model, rgb)
        Image.fromarray((normal * 255 + 0.5).astype(np.uint8)).save(os.path.join(a.out, pid + "_normal.png"))
        c = rgb.astype(np.float32) / 255
        tiles = [c, normal, lit(c, normal, (-0.6, -0.6, 0.55)), lit(c, normal, (0.8, 0.1, 0.45))]
        sheet = np.concatenate([np.asarray(Image.fromarray((t * 255 + 0.5).astype(np.uint8)).resize((512, 512), Image.LANCZOS))
                                for t in tiles], 1)
        Image.fromarray(sheet).save(os.path.join(a.out, pid + "_lit.png"))
        n = normal * 2 - 1
        print(f"{pid}: mean normal {n.reshape(-1, 3).mean(0).round(3)}, "
              f"bump strength (mean |xy|) {np.abs(n[..., :2]).mean():.3f}", flush=True)


if __name__ == "__main__":
    sys.exit(main())
