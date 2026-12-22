"""File list for the release's texture bundles (issue #69, 2026-12-11).

Writes the list `mw4patch.exe bundle` packs into the
MW4Mercs-ModernizationPatch-Textures-<version>-<k>of<n>.mw4tex files:

    F<TAB><source file><TAB><path in the game folder>
    C<TAB><path in the game folder><TAB><path of an identical file listed before>

Only what the hook reads goes in: index.txt, camo.txt, sigs.txt, the .dds
files they name, each compost\\<map>\\ folder's compost.txt and the pictures
it names, and the .dds normal maps. Leftovers of earlier builds (files no
list names, the normal maps' _lit.png previews) stay out. A file whose
content was listed already becomes a copy entry (stored once).

    python -I tools/hdtextures/bundle_list.py --pack hd-textures-doneg01c \
        --normals hd-normals --out artifacts/textures/bundle-list.txt
"""
import argparse
import hashlib
import os
import sys

TEX_DIR = 'mw4patch-hd-textures'
NORMAL_DIR = 'mw4patch-hd-normals'


def lines(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith('#'):
                yield line.split()


def pack_files(pack):
    """(source, relative path) of every pack file the hook reads."""
    names = set()
    for p in lines(os.path.join(pack, 'index.txt')):
        if len(p) > 1:
            names.add(p[1])
    for p in lines(os.path.join(pack, 'camo.txt')):
        if p[0] in ('base', 'camo') and len(p) > 3:
            names.add(p[3])
    for p in lines(os.path.join(pack, 'sigs.txt')):
        names.add(p[0])
    out = [(os.path.join(pack, n), n) for n in ('index.txt', 'camo.txt', 'sigs.txt')]
    icons = os.path.join(pack, 'menu-icons.bin')
    if os.path.isfile(icons):
        out.append((icons, 'menu-icons.bin'))
    missing = []
    for n in sorted(names):
        src = os.path.join(pack, n)
        if os.path.isfile(src):
            out.append((src, n))
        else:
            missing.append(n)
    compost = os.path.join(pack, 'compost')
    for m in sorted(os.listdir(compost)) if os.path.isdir(compost) else []:
        recipe = os.path.join(compost, m, 'compost.txt')
        if not os.path.isfile(recipe):
            continue
        out.append((recipe, f'compost/{m}/compost.txt'))
        pics = set()
        for p in lines(recipe):
            if p[0] == 'pic' and len(p) > 2:
                pics.add(p[2])
        for n in sorted(pics):
            src = os.path.join(compost, m, n)
            if os.path.isfile(src):
                out.append((src, f'compost/{m}/{n}'))
            else:
                missing.append(f'compost/{m}/{n}')
    return out, missing


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--pack', required=True)
    ap.add_argument('--normals', required=True)
    ap.add_argument('--out', required=True)
    a = ap.parse_args()

    files, missing = pack_files(a.pack)
    if missing:
        print(f'error: {len(missing)} file(s) named by the pack are missing, e.g. {missing[:5]}')
        return 1
    entries = [(src, f'{TEX_DIR}/{rel}') for src, rel in files]
    entries += [(os.path.join(a.normals, n), f'{NORMAL_DIR}/{n}')
                for n in sorted(os.listdir(a.normals)) if n.lower().endswith('.dds')]

    seen = {}
    out = []
    copies = 0
    total = 0
    stored = 0
    for src, dest in entries:
        with open(src, 'rb') as f:
            data = f.read()
        total += len(data)
        h = hashlib.sha256(data).digest()
        if h in seen:
            out.append(f'C\t{dest}\t{seen[h]}')
            copies += 1
        else:
            seen[h] = dest
            out.append(f'F\t{os.path.abspath(src)}\t{dest}')
            stored += len(data)
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    with open(a.out, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(out) + '\n')
    print(f'{len(out)} files ({total / 1e9:.2f} GB), {copies} identical copies; '
          f'{stored / 1e9:.2f} GB to compress -> {a.out}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
