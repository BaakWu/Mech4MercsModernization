"""merge.py <base pack> <override pack> <out pack>: a playable pack.

Every file of the base pack (hard links), the override's files on top,
index.txt / camo.txt merged (the override's entries win; the camo points
must be the same), and the override's compost\\ folder. sigs.txt is not
merged: run `build.py sigs <work> <out pack>` afterwards to rebuild it
from the merged index.txt.

Used to merge a scoped pack (one category at the approved level, e.g. the
'Mechs of issue #84) over the full pack built by the x4plus run (#80):
the override's .dds files replace the base's for the same texture ids,
its index lines carry the cut-out flags, and its camo.txt entries add
the levels the base's does not have.
"""
import os
import shutil
import sys


def main(base, over, out):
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
    if os.path.isdir(os.path.join(over, 'compost')):
        shutil.copytree(os.path.join(over, 'compost'), os.path.join(out, 'compost'))
    print(f'{out}: {n_link} linked, {n_copy} from the override, {len(lines)} keys, {len(camo)} camo pictures')


if __name__ == '__main__':
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(*sys.argv[1:4])
