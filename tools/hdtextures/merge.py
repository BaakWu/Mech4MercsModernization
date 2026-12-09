"""merge.py <base pack> <override pack> <out pack>: a playable pack.

Every file of the base pack (hard links), the override's files on top,
index.txt / camo.txt merged (the override's entries win; the camo points
must be the same), and both packs' compost\\ maps (the override's build
of a map wins). sigs.txt is not merged: run `build.py sigs <work> <out
pack>` afterwards to rebuild it from the merged index.txt. The owner's
approved textures and maps (frozen.json, freeze.py) are never replaced:
the merge stops if the override has any.

Used to merge a scoped pack (one category at the approved level, e.g. the
'Mechs of issue #84) over the full pack built by the x4plus run (#80):
the override's .dds files replace the base's for the same texture ids,
its index lines carry the cut-out flags, and its camo.txt entries add
the levels the base's does not have.
"""
import json
import os
import shutil
import sys


def check_frozen(over):
    """The owner's approved textures and maps (freeze.py, frozen.json in the
    work folder, 2026-12-09) are not replaced: stops when the override has
    any (MERGE_UNFREEZE=1 to allow it)."""
    work = os.environ.get('MW4_HD_WORK', os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..',
                                                       'hd-textures-work'))
    path = os.path.join(work, 'frozen.json')
    if not os.path.exists(path) or os.environ.get('MERGE_UNFREEZE') == '1':
        return
    with open(path) as f:
        d = json.load(f)
    ids, maps = set(d.get('textures', [])), set(d.get('maps', []))
    hit = sorted(f for f in os.listdir(over) if f.lower().endswith('.dds') and f[:-4] in ids)
    comp = os.path.join(over, 'compost')
    hit_maps = sorted(m for m in os.listdir(comp) if m in maps) if os.path.isdir(comp) else []
    if hit or hit_maps:
        sys.exit(f'{over} would replace {len(hit)} approved texture(s) {hit[:5]} and approved map(s) {hit_maps} '
                 f'(frozen.json); leave them out, or MERGE_UNFREEZE=1')


def main(base, over, out):
    check_frozen(over)
    if os.path.exists(out):
        shutil.rmtree(out)
    os.makedirs(out)
    n_link = n_copy = 0
    over_files = {f for f in os.listdir(over) if f.lower().endswith('.dds')}
    for f in os.listdir(base):
        if f.lower().endswith('.dds') and f not in over_files:
            os.link(os.path.join(base, f), os.path.join(out, f))
            n_link += 1
    for f in over_files:
        shutil.copy2(os.path.join(over, f), os.path.join(out, f))
        n_copy += 1

    # index: one line per key; the override's line for a key wins.
    lines = {}
    header = None
    for p in (base, over):
        for line in open(os.path.join(p, 'index.txt')):
            if line.startswith('#'):
                header = header or line
                continue
            f = line.split()
            if f:
                lines[(f[0], f[3] if len(f) > 3 else '')] = line
    with open(os.path.join(out, 'index.txt'), 'w') as fo:
        fo.write(header or '# merged\n')
        fo.writelines(sorted(lines.values()))

    # camo: the same points (seed 69); base / camo lines keyed by kind,
    # level, name, size.
    points = None
    camo = {}
    for p in (base, over):
        for line in open(os.path.join(p, 'camo.txt')):
            f = line.split()
            if not f or f[0].startswith('#'):
                continue
            if f[0] == 'points':
                if points and points != line:
                    sys.exit('camo points differ')
                points = line
            else:
                camo[(f[0], f[1], f[4], f[3])] = line
    with open(os.path.join(out, 'camo.txt'), 'w') as fo:
        fo.write("# MW4 painted 'Mech skins (issue #69), merged\n")
        fo.write(points)
        fo.writelines(camo[k] for k in sorted(camo))
    # compost: the base's maps, then the override's (a map in both: the
    # override's build).
    for p in (base, over):
        comp = os.path.join(p, 'compost')
        if not os.path.isdir(comp):
            continue
        for m in os.listdir(comp):
            dst = os.path.join(out, 'compost', m)
            if os.path.exists(dst):
                shutil.rmtree(dst)
            shutil.copytree(os.path.join(comp, m), dst)
    print(f'{out}: {n_link} linked, {n_copy} from the override, {len(lines)} keys, {len(camo)} camo pictures')


if __name__ == '__main__':
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(*sys.argv[1:4])
