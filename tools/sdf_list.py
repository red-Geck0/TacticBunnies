"""Snowdrop's .sdftoc name tree: list and unpack files of the player's own RomFS (developer tool; writes to build/).
Usage: sdf_list.py <romfs.bin> <romfs-index.bin> list [text]          names, chunks
       sdf_list.py <romfs.bin> <romfs-index.bin> get <name> <out dir>"""
import struct
import sys
from pathlib import Path

import zstandard

TOC = 'moria/sdf/nx/data/sdf.sdftoc'


class Sdf:
    def __init__(self, romfs, index):
        d = Path(index).read_bytes()
        _, n, so = struct.unpack_from('<8sQQ', d, 0)
        self.at = {}
        for i in range(n):
            off, size, no, nl = struct.unpack_from('<QQII', d, 24 + 24 * i)
            self.at[d[so + no:so + no + nl - 1].decode()] = off, size
        self.f = open(romfs, 'rb')
        self.slices = {int(k[-12:-8]): v for k, v in self.at.items() if k.endswith('.sdfdata')}
        self.toc = t = self.read(*self.at[TOC])
        ver, full, packed = struct.unpack_from('<III', t, 4)
        assert t[:4] == b'WEST' and ver == 0x16
        start = len(t) - 0x30 - packed
        self.tree = zstandard.ZstdDecompressor().decompress(t[start:start + packed], max_output_size=full)
        self.files = {}
        self.walk()

    def read(self, off, n):
        self.f.seek(off)
        return self.f.read(n)

    def walk(self):
        t, todo = self.tree, [(0, '')]
        while todo:
            p, name = todo.pop()
            while True:
                c = t[p]
                p += 1
                if 1 <= c <= 0x1f:
                    name += t[p:p + c].decode('latin1')
                    p += c
                elif 0x41 <= c <= 0x5a:
                    ident, kind = struct.unpack_from('<IB', t, p)
                    p += 5
                    k = kind & 3
                    head = int.from_bytes(t[p:p + k], 'little') if k else None
                    p += k
                    chunks = []
                    for _ in range(c - 0x41):
                        b = t[p]
                        p += 1
                        ns, no, z = (b & 3) + 1, b >> 2 & 7, b >> 5 & 1
                        full = int.from_bytes(t[p:p + ns], 'little')
                        p += ns
                        size = full
                        if z:
                            size = int.from_bytes(t[p:p + ns], 'little')
                            p += ns
                        off = int.from_bytes(t[p:p + no], 'little')
                        p += no
                        pack = struct.unpack_from('<H', t, p)[0]
                        p += 2
                        pages = [size]
                        if z and full > 0x10000:
                            n = (full + 0xffff) >> 16
                            pages = list(struct.unpack_from(f'<{n}H', t, p))
                            p += 2 * n
                        chunks.append((pack, off, full, size, z, pages))
                    self.files[name] = head, chunks
                    break
                else:
                    todo.append((struct.unpack_from('<I', t, p)[0], name))
                    p += 4

    def data(self, name):
        out = []
        for pack, off, full, size, z, pages in self.files[name][1]:
            d = self.read(self.slices[pack][0] + off, size)
            if z:
                o, at = b'', 0
                for n in pages:
                    want = min(0x10000, full - len(o))
                    raw = d[at:at + (n or 0x10000)]
                    at += n or 0x10000
                    o += raw if len(raw) == want else zstandard.ZstdDecompressor().decompress(raw, max_output_size=want)
                d = o
            out.append(d)
        return out


if __name__ == '__main__':
    s = Sdf(sys.argv[1], sys.argv[2])
    if sys.argv[3] == 'list':
        for k in sorted(s.files):
            if len(sys.argv) < 5 or sys.argv[4] in k:
                h, c = s.files[k]
                print(k, h, [(a, hex(b), f, z) for a, b, f, _, z, _ in c])
    else:
        out = Path(sys.argv[5])
        out.mkdir(parents=True, exist_ok=True)
        for i, d in enumerate(s.data(sys.argv[4])):
            (out / f'{Path(sys.argv[4]).name}.{i}').write_bytes(d)
