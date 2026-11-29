"""Gameopen.mp4 with the news-broadcast segment (static + ComStar news, frames
433-713, 1-based) taken from the original, Lanczos-enlarged, instead of the AI.
gameopen_splice.py <hd.mp4> <orig.mpg> <orig frames dir> <out.mp4>"""
import os, subprocess, sys
from PIL import Image
hd, orig, frames, out = sys.argv[1:5]
W, H = 2880, 2160
FIRST, LAST = 433, 713
size = W * H * 3
dec = subprocess.Popen(['ffmpeg', '-v', 'error', '-i', hd, '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                       stdout=subprocess.PIPE)
enc = subprocess.Popen(['ffmpeg', '-v', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-s', f'{W}x{H}',
                        '-r', '30000/1001', '-i', '-', '-i', orig, '-map', '0:v', '-map', '1:a',
                        '-c:a', 'aac', '-b:a', '192k', '-c:v', 'libx264', '-preset', 'slow', '-crf', '14',
                        '-pix_fmt', 'yuv420p', '-level', '5.1', '-movflags', '+faststart', out],
                       stdin=subprocess.PIPE)
n = 0
while True:
    buf = dec.stdout.read(size)
    if len(buf) < size:
        break
    n += 1
    if FIRST <= n <= LAST:
        buf = Image.open(os.path.join(frames, f'{n:05d}.png')).convert('RGB').resize((W, H), Image.LANCZOS).tobytes()
    enc.stdin.write(buf)
enc.stdin.close(); enc.wait(); dec.wait()
print(f'{n} frames, {LAST - FIRST + 1} from the original')
