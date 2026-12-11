"""Freeze the approved textures (owner, 2026-12-09).

    freeze.py <game dir> <work dir> <approved pack> <map> [<map> ...]

The owner approved Tharkad Overlord (thark01), Eaton (eaton01) and Halloran V
- Offshore (carps01) in play: those textures "are considered good and
shouldn't be touched anymore; if we find other maps that share them we
should only update the new textures". Writes <work>\\frozen.json:

- maps: the approved terrain maps (their compost builds are frozen);
- missions: the missions that play on them (tools/hdtextures/mission_maps.py);
- textures: every texture id of the approved pack that comes from the
  shared archives (RESOURCE\\*.mw4 outside MAPS and MISSIONS, loose
  Content\\Textures: vehicles, buildings, 'Mechs, effects, seen on every
  map) or from an approved map's or mission's archive.

build.py finish skips frozen textures, merge.py refuses to replace them,
compost.py refuses to rebuild a frozen map and takes the layers it shares
with one from that map's build.
"""
import datetime
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mission_maps  # noqa: E402,F401  (documents where the missions come from)


def missions_of(game, pack, maps):
    import subprocess
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "hd-textures-work",
                       "mission-maps.json")
    if not os.path.exists(out):
        subprocess.run([sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                          "mission_maps.py"), game, pack, "--json", out],
                       check=True)
    rows = json.load(open(out))["maps"]
    return sorted(m for r in rows if r["map"] in maps for m in r["missions"])


def main():
    if len(sys.argv) < 5:
        sys.exit(__doc__)
    game, work, pack = sys.argv[1:4]
    maps = sorted(m.lower() for m in sys.argv[4:])
    missions = missions_of(game, pack, set(maps))
    man = json.load(open(os.path.join(work, "manifest.json")))
    in_pack = {f[:-4] for f in os.listdir(pack) if f.lower().endswith(".dds")}
    approved_archives = {("maps", m) for m in maps} | {("missions", m) for m in missions}
    frozen = []
    for pid, e in man["items"].items():
        if pid not in in_pack:
            continue
        for a in e["archives"]:
            parts = a.replace("/", "\\").lower().split("\\")
            folder, name = parts[-2], parts[-1].rsplit(".", 1)[0]
            shared = folder not in ("maps", "missions")
            if shared or (folder, name) in approved_archives:
                frozen.append(pid)
                break
    # Terrain pages of the approved maps (mosaic cells) are textures too.
    for mk, mo in man["mosaics"].items():
        if mk.rsplit("_", 1)[0].lower() in maps:
            frozen.extend(pid for pid in mo["cells"].values() if pid in in_pack)
    frozen = sorted(set(frozen))
    out = {
        "approved": datetime.date.today().isoformat(),
        "pack": os.path.abspath(pack),
        "maps": maps,
        "missions": missions,
        "textures": frozen,
    }
    with open(os.path.join(work, "frozen.json"), "w") as f:
        json.dump(out, f, indent=1)
    print(f"frozen: {len(maps)} maps ({', '.join(maps)}), {len(missions)} missions, {len(frozen)} of the "
          f"pack's {len(in_pack)} textures")


if __name__ == "__main__":
    main()
