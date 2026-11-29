"""Re-encode the HD movies for shipping: 4:3 sources taller than 1440 go to
1920x1440, everything else keeps its size; H.264 CRF 22 slow, yuv420p, no
audio (the game plays its own). Frame count and rate are checked."""
import json, subprocess, sys, pathlib

src, dst = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
dst.mkdir(parents=True, exist_ok=True)

def probe(p):
    out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-count_frames",
                          "-show_entries", "stream=width,height,r_frame_rate,nb_read_frames",
                          "-of", "json", str(p)], capture_output=True, text=True, check=True).stdout
    return json.loads(out)["streams"][0]

total_in = total_out = 0
for f in sorted(src.glob("*.mp4")):
    o = dst / f.name
    a = probe(f)
    w, h = a["width"], a["height"]
    vf = []
    if h > 1440 and w * 3 == h * 4:
        vf = ["-vf", "scale=1920:1440:flags=lanczos"]
    if not o.exists():
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", str(f), *vf, "-an", "-c:v", "libx264",
                        "-preset", "slow", "-crf", "22", "-pix_fmt", "yuv420p", "-level", "5.1",
                        "-movflags", "+faststart", str(o)], check=True)
    b = probe(o)
    ok = a["nb_read_frames"] == b["nb_read_frames"] and a["r_frame_rate"] == b["r_frame_rate"]
    total_in += f.stat().st_size
    total_out += o.stat().st_size
    print(f"{f.name}: {w}x{h} -> {b['width']}x{b['height']}  frames {a['nb_read_frames']}/{b['nb_read_frames']}"
          f"  {f.stat().st_size >> 20} -> {o.stat().st_size >> 20} MB  {'ok' if ok else 'MISMATCH'}", flush=True)
    if not ok:
        sys.exit(1)
print(f"total {total_in >> 20} MB -> {total_out >> 20} MB")
