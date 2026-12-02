# Upscaled movies (issue #52)

How the movies in the installer's **Upscaled movies** component are made.
The result goes in `hd-movies\` at the repository root (gitignored, never
committed); `tools\New-Mw4Release.ps1` embeds it. The hook side is described
in `docs/HOOK.md`, "Upscaled movies".

Needs Python 3 with `numpy` and `Pillow`, `ffmpeg`/`ffprobe` on the PATH, and
[Real-ESRGAN ncnn-vulkan](https://github.com/xinntao/Real-ESRGAN/releases)
(set `REALESRGAN_DIR` to its folder). A GPU takes about 2 s per 480x360 frame,
so the whole set is several hours.

## 1. Upscale (`upscale.py`)

```text
upscale.py <Content\Movies\name> <out\name.mp4> <work dir> [--gpu N] [flags]
```

Real-ESRGAN x4plus; 4:3 movies at least 480 wide are Lanczos-scaled to
2880x2160, others keep 4x their size. Flags used for the shipped set:

| Movies | Flags | Why |
|---|---|---|
| `Gameopen` | `--descan` | the news broadcast has scanlines; removed before the AI, put back after |
| `IS_pack`, `clan_pack`, `no_reinforcements`, `CEmpty` | `--nearest` | TV static and blank clips: the AI smears static, so plain 4x pixel copies |
| `gflag`, `kflag`, `nflag`, `wflag` | `--key` | pure black in the source stays pure black (the flags' colour key) |
| all others | none | |

`--resume` keeps the frames already done after an interruption.

## 2. Gameopen broadcast (`gameopen_splice.py`)

The static and ComStar news segment (frames 433-713, 1-based) looks better
from the original, so it is replaced by the original frames, Lanczos-enlarged:

```text
gameopen_splice.py <Gameopen.mp4 from step 1> <Content\Movies\Gameopen.mpg> <work dir>\src <out.mp4>
```

## 3. Pack for shipping (`pack.py`)

```text
pack.py <folder from steps 1-2> <repo>\hd-movies
```

2880x2160 movies go to 1920x1440, everything is H.264 CRF 22 (`slow`) without
audio (the game plays its own sound). Frame count and rate are checked against
the input. 1.3 GB becomes about 270 MB with no visible difference (SSIM 0.988
against the CRF 16 masters).

## 4. Reforged copies (`reforged.py`, issue #64)

MW4Engine (Reforged) plays the movies with its own MPEG-1 player and takes the
sound from the movie file, so it cannot use the H.264 copies above. For every
MPEG-1 movie of the game with an upscaled copy this makes an MPEG-1 program
stream at the upscaled size with the original's sound copied unchanged, under
the original's file name:

```text
reforged.py <game>\Content\Movies <repo>\hd-movies <repo>\hd-movies-reforged [--q 5]
```

The hook opens them from `mw4patch-reforged\movies\` in place of
`Content\Movies\<name>` (docs/HOOK.md, "Classic / Reforged"). q5 at 1920x1440
measured SSIM 0.987 against the H.264 copies (Davion, 10 s; q3 0.991 at 1.5x
the size). The set is 14 movies, 417 MB, frame counts equal to the originals.
The AVI clips (packs, flags) and `no_reinforcements.mpg` (raw video inside)
are not MPEG-1 and keep their originals under Reforged.
