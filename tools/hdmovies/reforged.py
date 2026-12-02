"""Upscaled movies for Reforged (MW4Engine, issue #64).

MW4Engine plays the game's movies with its own MPEG-1 player and the sound
from the movie file, so the H.264 copies in hd-movies (video only, played by
our ddraw proxy in Classic) cannot be used there. This makes, for every
MPEG movie of the game that has an upscaled copy, an MPEG-1 program stream
at the upscaled size with the original's sound copied as it is, under the
original's file name. The hook (reforged.cpp) opens them from
mw4patch-hd\\reforged\\ in place of Content\\Movies\\<name>.

    reforged.py <game>\\Content\\Movies <repo>\\hd-movies <repo>\\hd-movies-reforged [--q N]

The AVI clips (packs, flags: raw and MS Video 1) are left out: MW4Engine
plays AVI only in those codecs, and upscaled copies in them are very large.
Frame counts are checked against the original.
"""
import argparse
import json
import os
import subprocess
import sys


def probe(path, *args):
    out = subprocess.run(['ffprobe', '-v', 'error', *args, '-of', 'json', path],
                         check=True, capture_output=True, text=True).stdout
    return json.loads(out)


def frames(path):
    info = probe(path, '-count_frames', '-select_streams', 'v:0', '-show_entries', 'stream=nb_read_frames')
    return int(info['streams'][0]['nb_read_frames'])


def video_codec(path):
    s = probe(path, '-select_streams', 'v:0', '-show_entries', 'stream=codec_name')['streams']
    return s[0]['codec_name'] if s else ''


def has_audio(path):
    return bool(probe(path, '-select_streams', 'a', '-show_entries', 'stream=index')['streams'])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('movies')
    ap.add_argument('hd')
    ap.add_argument('out')
    # q5 at 1920x1440: SSIM 0.987 against the H.264 copies (Davion, 10 s),
    # a third smaller than q3 (0.991).
    ap.add_argument('--q', type=int, default=5, help='mpeg1video quantiser (lower = better, larger)')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    total = 0
    failed = False
    for name in sorted(os.listdir(a.movies)):
        stem, ext = os.path.splitext(name)
        if ext.lower() not in ('.mpg', '.mpeg'):
            print(f'skip {name} (not MPEG)')
            continue
        hd = os.path.join(a.hd, stem + '.mp4')
        if not os.path.exists(hd):
            print(f'skip {name} (no upscaled copy)')
            continue
        src = os.path.join(a.movies, name)
        dst = os.path.join(a.out, name)
        if video_codec(src) != 'mpeg1video':
            print(f'skip {name} ({video_codec(src)} inside, not MPEG-1)')
            continue
        # -v fatal: the program-stream muxer warns about frames larger than its
        # default buffer; pl_mpeg reads the packets in order and does not care.
        cmd = ['ffmpeg', '-v', 'fatal', '-y', '-i', hd, '-i', src, '-map', '0:v']
        if has_audio(src):
            cmd += ['-map', '1:a', '-c:a', 'copy']
        cmd += ['-c:v', 'mpeg1video', '-q:v', str(a.q), '-bf', '2', '-f', 'mpeg', dst]
        subprocess.run(cmd, check=True)
        want, got = frames(src), frames(dst)
        size = os.path.getsize(dst)
        total += size
        status = 'ok' if want == got else f'FRAME COUNT {got} != {want}'
        failed = failed or want != got
        print(f'{name}: {size / 1048576:.1f} MB, {got} frames, {status}')
    print(f'total {total / 1048576:.1f} MB')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
