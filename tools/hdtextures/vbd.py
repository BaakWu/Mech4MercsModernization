"""Read the game's #VBD archives (RESOURCE\\*.mw4).

Layout (Mech4MercDecomp include/mw4/vbd.h): a 20-byte prologue
(`#VBD`, version 4, capacity, data base offset, key, key), then the
archive's own entry and one entry per member:

    u64 filetime, u32 size, u32 stored_size, u32 data_off, u16 index,
    u8 name_len, name

The prologue's u16 at offset 16 is the entry count (it equals the key field
in every shipped archive). Member bytes are at base + data_off; when
stored_size < size they are LZW-compressed (GIF-style, 9-12 bit codes,
LSB first, 256 = clear, 257 = end; MW4Mercs.exe 0x006FC220).
"""

import struct


class Member:
    __slots__ = ("name", "size", "stored", "offset")

    def __init__(self, name, size, stored, offset):
        self.name = name
        self.size = size
        self.stored = stored
        self.offset = offset


def members(path):
    with open(path, "rb") as f:
        head = f.read(20)
        if head[:4] != b"#VBD":
            raise ValueError(f"{path}: not a #VBD archive")
        base = struct.unpack_from("<I", head, 12)[0]
        count = struct.unpack_from("<H", head, 16)[0]
        f.seek(0)
        data = f.read(base)
    out = []
    p = 20
    for _ in range(count):
        size, stored, off = struct.unpack_from("<III", data, p + 8)
        n = data[p + 22]
        name = data[p + 23:p + 23 + n].decode("latin-1")
        p += 23 + n
        out.append(Member(name, size, stored, base + off))
    return out


def lzw_decode(src, size):
    """GIF-style LZW as MW4Mercs.exe 0x006FC220 decodes it."""
    out = bytearray()
    nbits_total = len(src) * 8
    padded = bytes(src) + b"\0\0\0\0"
    bitpos = 0
    width = 9
    mask = 0x1FF
    limit = 0x200
    nxt = 0x102
    prev = -1
    from_bytes = int.from_bytes

    def read():
        nonlocal bitpos
        if bitpos + width > nbits_total:
            return 0x101
        i = bitpos >> 3
        v = (from_bytes(padded[i:i + 4], "little") >> (bitpos & 7)) & mask
        bitpos += width
        return v

    # Cache decoded strings per code for speed.
    cache = [bytes((i,)) for i in range(256)] + [b""] * (4096 + 64 - 256)
    while len(out) < size:
        code = read()
        if code == 0x101:
            break
        if code == 0x100:
            width, mask, limit, nxt = 9, 0x1FF, 0x200, 0x102
            code = read()
            if code in (0x100, 0x101):
                break
            out += cache[code]
            prev = code
            continue
        if code < nxt:
            s = cache[code]
            entry = cache[prev] + s[:1]
        else:
            p = cache[prev]
            entry = p + p[:1]
            s = entry
        if nxt < len(cache):
            cache[nxt] = entry
        nxt += 1
        out += s
        prev = code
        if nxt >= limit and width < 12:
            width += 1
            mask = (mask << 1) | 1
            limit <<= 1
    return bytes(out[:size])


def read_member(path, m, f=None):
    own = f is None
    if own:
        f = open(path, "rb")
    try:
        f.seek(m.offset)
        raw = f.read(m.stored)
    finally:
        if own:
            f.close()
    if m.stored == m.size:
        return raw
    return lzw_decode(raw, m.size)
