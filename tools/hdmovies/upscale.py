"""Upscale one MW4 movie with Real-ESRGAN (issue #52).

upscale.py <movie> <out.mp4> <workdir> [--gpu N] [--nearest] [--key] [--descan] [--resume]
(REALESRGAN_DIR names the realesrgan-ncnn-vulkan folder.)

1. frames out of the MPEG-1 file (every coded frame);
2. broadcast scanlines (a 2-dark/2-bright row pattern) removed where present;
3. Real-ESRGAN x4plus (1920x1440 for 480x360);
4. Lanczos to 2880x2160; fine scanlines re-added where they were removed,
   at the strength measured in that frame;
5. H.264 (CRF 16) + the original audio as AAC.
"""
import json
import os
import shutil
import subprocess
import sys
import time

import numpy as np
from PIL import Image

# Folder of realesrgan-ncnn-vulkan.exe and its models\ (Real-ESRGAN releases).
REALESRGAN = os.environ.get('REALESRGAN_DIR', '')
OUT_W, OUT_H = 2880, 2160
PERIOD = 4
MIN_AMP = 0.03


def probe(path):
    out = subprocess.run(['ffprobe', '-v', 'error', '-show_streams', '-show_format', '-of', 'json', path],
                         capture_output=True, text=True, check=True).stdout
    return json.loads(out)


def scan_pattern(a):
    """Row-phase gain pattern of the 2-dark/2-bright scanlines and its amplitude."""
    lum = a[..., :3].mean(-1) + 1.0
    k = 9
    pad = np.pad(lum, ((k // 2, k // 2), (0, 0)), mode='edge')
    c = np.vstack([np.zeros((1, lum.shape[1])), np.cumsum(pad, axis=0)])
    ratio = lum / ((c[k:] - c[:-k]) / k)
    g = np.median(ratio[:, 8:-8], axis=1) - 1.0
    y = np.arange(len(g))
    sel = slice(8, len(g) - 8)
    phase = np.array([g[sel][(y[sel] % PERIOD) == p].mean() for p in range(PERIOD)])
    phase -= phase.mean()
    return phase, float(phase.max() - phase.min())


def main():
    src, out_mp4, work = sys.argv[1], sys.argv[2], sys.argv[3]
    if not REALESRGAN and '--nearest' not in sys.argv:
        sys.exit('set REALESRGAN_DIR to the realesrgan-ncnn-vulkan folder')
    gpu = sys.argv[sys.argv.index('--gpu') + 1] if '--gpu' in sys.argv else '1'
    info = probe(src)
    v = next(s for s in info['streams'] if s['codec_type'] == 'video')
    has_audio = any(s['codec_type'] == 'audio' for s in info['streams'])
    duration = float(info['format']['duration'])
    sw, sh = int(v['width']), int(v['height'])
    # 4:3 full-screen movies go to 2880x2160; other sizes (menu loops, flags)
    # keep their shape at 4x.
    out_w, out_h = (OUT_W, OUT_H) if sw * 3 == sh * 4 and sw >= 480 else (sw * 4, sh * 4)
    # --nearest: plain 4x pixel copies instead of the AI (TV static, blank clips).
    nearest = '--nearest' in sys.argv
    # --key: pure black (a possible colour key) stays exactly pure black.
    key = '--key' in sys.argv
    # --resume keeps the extracted frames and the frames already upscaled
    # (the newest upscaled frame may be cut short, so it is redone).
    resume = '--resume' in sys.argv and os.path.isdir(os.path.join(work, 'src'))
    dirs = ('pre', 'todo') if resume else ('src', 'pre', 'ai', 'todo')
    for d in dirs:
        shutil.rmtree(os.path.join(work, d), ignore_errors=True)
    for d in ('src', 'pre', 'ai', 'todo'):
        os.makedirs(os.path.join(work, d), exist_ok=True)
    t0 = time.time()
    if not resume:
        subprocess.run(['ffmpeg', '-v', 'error', '-i', src, '-fps_mode', 'passthrough',
                        os.path.join(work, 'src', '%05d.png')], check=True)
    else:
        done = sorted(os.listdir(os.path.join(work, 'ai')), key=lambda f: os.path.getmtime(os.path.join(work, 'ai', f)))
        if done:
            os.remove(os.path.join(work, 'ai', done[-1]))
    frames = sorted(os.listdir(os.path.join(work, 'src')))
    fps = len(frames) / duration
    header = v.get('r_frame_rate', '0/1')
    if header in ('60/1', '60000/1001'):  # MPEG-1 headers that overstate the rate
        rate = '30000/1001' if abs(fps - 29.97) < 1.0 else ('60000/1001' if abs(fps - 59.94) < 0.3 else f'{fps:.6f}')
    else:
        rate = header
    print(f'{os.path.basename(src)}: {sw}x{sh} -> {out_w}x{out_h}, {len(frames)} frames, {fps:.3f} fps, rate {rate}'
          f'{", nearest" if nearest else ""}{", key" if key else ""}', flush=True)

    amps = {}
    for f in frames:
        a = np.asarray(Image.open(os.path.join(work, 'src', f)).convert('RGB')).astype(np.float32)
        # --descan: only Gameopen has the broadcast scanlines; elsewhere the
        # detector can fire on single frames and make them flicker.
        phase, amp = scan_pattern(a) if '--descan' in sys.argv else (None, 0.0)
        if amp >= MIN_AMP:
            gain = 1.0 + phase[np.arange(a.shape[0]) % PERIOD]
            a = np.clip(a / gain[:, None, None], 0, 255)
            amps[f] = amp
        Image.fromarray(a.astype(np.uint8)).save(os.path.join(work, 'pre', f))
    print(f'scanlines removed in {len(amps)} of {len(frames)} frames', flush=True)

    done = set(os.listdir(os.path.join(work, 'ai')))
    todo = [f for f in frames if f not in done]
    for f in todo:
        shutil.copy(os.path.join(work, 'pre', f), os.path.join(work, 'todo', f))
    print(f'{len(frames) - len(todo)} frames already upscaled, {len(todo)} to go', flush=True)
    t1 = time.time()
    if nearest:
        for f in todo:
            im = Image.open(os.path.join(work, 'pre', f)).convert('RGB')
            im.resize((sw * 4, sh * 4), Image.NEAREST).save(os.path.join(work, 'ai', f))
    elif todo:
      subprocess.run([os.path.join(REALESRGAN, 'realesrgan-ncnn-vulkan.exe'), '-i', os.path.join(work, 'todo'),
                    '-o', os.path.join(work, 'ai'), '-n', 'realesrgan-x4plus', '-s', '4', '-g', gpu,
                    '-m', os.path.join(REALESRGAN, 'models'), '-f', 'png'],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    t2 = time.time()
    print(f'AI: {t2 - t1:.0f} s ({(t2 - t1) / max(1, len(todo)):.2f} s/frame)', flush=True)

    cmd = ['ffmpeg', '-v', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-s', f'{out_w}x{out_h}',
           '-r', rate, '-i', '-']
    if has_audio:
        cmd += ['-i', src, '-map', '0:v', '-map', '1:a', '-c:a', 'aac', '-b:a', '192k']
    cmd += ['-c:v', 'libx264', '-preset', 'slow', '-crf', '16', '-pix_fmt', 'yuv420p', '-level', '5.1',
            '-movflags', '+faststart', out_mp4]
    enc = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    yy = np.arange(out_h)
    for f in frames:
        im = Image.open(os.path.join(work, 'ai', f)).convert('RGB')
        if im.size != (out_w, out_h):
            im = im.resize((out_w, out_h), Image.NEAREST if nearest else Image.LANCZOS)
        if key:
            black = (np.asarray(Image.open(os.path.join(work, 'src', f)).convert('RGB')).max(-1) == 0)
            mask = np.asarray(Image.fromarray(black.astype(np.uint8) * 255).resize((out_w, out_h), Image.NEAREST)) > 0
            arr = np.asarray(im).copy()
            arr[mask] = 0
            im = Image.fromarray(arr)
        if f in amps:
            amp = amps[f] * 0.8
            g = np.where((yy % PERIOD) < 2, 1 - amp / 2, 1 + amp / 2).astype(np.float32)
            im = Image.fromarray(np.clip(np.asarray(im).astype(np.float32) * g[:, None, None], 0, 255).astype(np.uint8))
        enc.stdin.write(im.tobytes())
    enc.stdin.close()
    enc.wait()
    print(f'done {out_mp4} in {time.time() - t0:.0f} s', flush=True)


if __name__ == '__main__':
    main()
