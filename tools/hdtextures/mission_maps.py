"""Which terrain map each mission plays on (issue #81: maps one at a time).

    mission_maps.py <game dir> <pack dir> [--json OUT]

Reads every mission archive (RESOURCE\\MISSIONS\\*.mw4; MekTek-protected
members are skipped) for references to the map archives' names
(RESOURCE\\MAPS\\*.mw4) and groups the missions by map. For each map: whether
the game composites its near ground at run time (it has a .fgd recipe, so
it needs a compost build of its own) and whether the pack already has that
build (<pack>\\compost\\<map>). Maps without a recipe draw their near ground
from the baked pages, which the pack upscales already.
"""
import argparse
import collections
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import compost  # noqa: E402
import vbd  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("game")
    ap.add_argument("pack")
    ap.add_argument("--json", default=None)
    a = ap.parse_args()
    maps_dir = os.path.join(a.game, "RESOURCE", "MAPS")
    miss_dir = os.path.join(a.game, "RESOURCE", "MISSIONS")
    maps = sorted({f[:-4].lower() for f in os.listdir(maps_dir) if f.lower().endswith(".mw4")}, key=len,
                  reverse=True)
    rx = re.compile(rb"(?<![a-z0-9_])(" + b"|".join(re.escape(m.encode()) for m in maps) + rb")(?![a-z0-9_])", re.I)
    index = compost.archive_index(a.game)
    fgd = {k.split("\\")[-1][:-4] for k in index if k.endswith(".fgd")}
    done = set(os.listdir(os.path.join(a.pack, "compost"))) if os.path.isdir(os.path.join(a.pack, "compost")) else set()
    by_map = collections.defaultdict(list)
    unknown = []
    for f in sorted(os.listdir(miss_dir)):
        if not f.lower().endswith(".mw4"):
            continue
        arc = os.path.join(miss_dir, f)
        hits = collections.Counter()
        try:
            ms = vbd.members(arc)
        except Exception as e:  # noqa: BLE001
            print(f"  {f}: {e}", file=sys.stderr)
            continue
        with open(arc, "rb") as fh:
            for m in ms:
                fh.seek(m.offset)
                if fh.read(6) == b"secure":
                    continue
                try:
                    d = vbd.read_member(arc, m, fh)
                except Exception:  # noqa: BLE001
                    continue
                for x in rx.findall(d):
                    hits[x.decode().lower()] += 1
        if hits:
            # The map the mission names most (its terrain, its .fgd, pages).
            by_map[hits.most_common(1)[0][0]].append(f[:-4])
        else:
            unknown.append(f[:-4])
    rows = []
    for m in sorted(by_map):
        rows.append({"map": m, "missions": by_map[m], "composited": m in fgd, "done": m in done})
    if a.json:
        with open(a.json, "w") as fo:
            json.dump({"maps": rows, "unknown": unknown}, fo, indent=1)
    todo = [r for r in rows if r["composited"] and not r["done"]]
    print(f"{len(rows)} maps used by missions; {sum(r['composited'] for r in rows)} composite their near ground; "
          f"{sum(r['done'] for r in rows)} done; {len(todo)} to do")
    for r in rows:
        state = "done" if r["done"] else ("TO DO" if r["composited"] else "pages only (covered by the pack)")
        print(f"  {r['map']:22s} {state:34s} {', '.join(r['missions'])}")
    if unknown:
        print("missions without a map reference found:", ", ".join(unknown))


if __name__ == "__main__":
    main()
