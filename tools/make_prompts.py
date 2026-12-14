"""Button prompts (prompts = xbox, playstation): the game's button icons drawn again, in their own style, for another
gamepad.

    python tools/make_prompts.py <romfs.bin> <romfs-index.bin> <out dir>

Writes <out dir>/romfs-patches-xbox and romfs-patches-playstation, the overlay folders runtime/romfs.c loads: each holds
a copy of the archives the icons are in (sdf-A-0208.sdfdata, sdf-B-1072.sdfdata, from the player's own game) with the
icons replaced, and a manifest.tsv. The art is drawn here. Each icon is a 128x128 ASTC 4x4 texture with 6 mips in one zstd frame; the new
frame is padded to the old one's size, so the archive's table of contents stays as it is.

Each set goes with the gamepad layout it forces (runtime/input_map.c): A is the bottom button; on a PlayStation pad X is
the top one and Y the left one, on an Xbox pad the buttons of those names."""
import hashlib
import struct
import sys
from pathlib import Path

import numpy as np
import zstandard

from sdf_list import Sdf

DIR = 'moria/baked/art/ui/button/ui-button_'
N, S = 128, 4   # icon size, samples per pixel and axis
Y, X = (np.mgrid[0:N * S, 0:N * S] + 0.5) / S

# ---- shapes: boolean masks on the sample grid, coordinates in icon pixels
def circle(x, y, r): return (X - x) ** 2 + (Y - y) ** 2 < r * r
def box(x0, y0, x1, y1): return (X >= x0) & (X < x1) & (Y >= y0) & (Y < y1)


def line(x0, y0, x1, y1, w, round_=False):
    dx, dy = x1 - x0, y1 - y0
    n = (dx * dx + dy * dy) ** 0.5
    t, d = ((X - x0) * dx + (Y - y0) * dy) / n, np.abs((X - x0) * dy - (Y - y0) * dx) / n
    m = (t >= 0) & (t <= n) & (d < w / 2)
    return m | circle(x0, y0, w / 2) | circle(x1, y1, w / 2) if round_ else m


def poly(*p):
    m = np.ones_like(X, bool)
    for (x0, y0), (x1, y1) in zip(p, p[1:] + p[:1]):   # convex, clockwise on screen
        m &= (x1 - x0) * (Y - y0) - (y1 - y0) * (X - x0) >= 0
    return m


def panel(x0, y0, x1, y1, r):   # a shoulder button: round corners r = (top left, top right)
    m = box(x0, y0, x1, y1)
    m &= ~(box(x0, y0, x0 + r[0], y0 + r[0]) & ~circle(x0 + r[0], y0 + r[0], r[0]))
    return m & ~(box(x1 - r[1], y0, x1, y0 + r[1]) & ~circle(x1 - r[1], y0 + r[1], r[1]))


def glyph(c, x, y, h):   # a bold letter or digit, top left at x, y; returns its mask and width
    w = h * 0.25
    if c == 'L': return box(x, y, x + w, y + h) | box(x, y + h - w * .9, x + h * .56, y + h), h * .56
    if c == 'T': return box(x, y, x + h * .66, y + w * .9) | box(x + h * .33 - w / 2, y, x + h * .33 + w / 2, y + h), h * .66
    if c == '1': return box(x + h * .18, y, x + h * .18 + w, y + h) | poly((x, y + w * .9), (x + h * .2, y), (x + h * .3, y), (x + h * .3, y + w * .9)), h * .43
    if c in 'RB':
        r = h * .29 if c == 'R' else h * .265
        def bowl(cy, r): return (circle(x + h * .3, cy, r) & ~circle(x + h * .3, cy, r - w * .8) & (X > x + h * .3)) | \
            (box(x, cy - r, x + h * .3, cy + r) & ~box(x, cy - r + w * .8, x + h * .3, cy + r - w * .8))
        m = box(x, y, x + w, y + h) | bowl(y + r, r)
        if c == 'R': return m | (line(x + h * .24, y + h * .5, x + h * .6, y + h * 1.06, w) & (Y < y + h) & (Y > y + h * .5)), h * .68
        return m | bowl(y + h - h * .29, h * .29), h * .6
    if c == '2':
        r = h * .29
        cx, cy = x + r, y + r
        m = circle(cx, cy, r) & ~circle(cx, cy, r - w * .85) & ((Y < cy) | ((X > cx) & (Y < cy + r * .75)))
        return m | (line(cx + r * .62, cy + r * .35, x + w * .1, y + h - w * .3, w * .9) & (Y > cy) & (Y < y + h)) | \
            box(x, y + h - w * .85, x + h * .6, y + h), h * .6
    raise ValueError(c)


def text(t, cx, cy, h):
    x, m, gap = 0, [], h * .09
    for c in t: m.append((c, x)); x += glyph(c, 0, 0, h)[1] + gap
    out = np.zeros_like(X, bool)
    for c, dx in m: out |= glyph(c, cx - (x - gap) / 2 + dx, cy - h / 2, h)[0]
    return out


# ---- icons: (outline, fill, symbol), drawn white, blue, white
def round_(sym): return circle(64, 64, 63), circle(64, 64, 58), sym
def shoulder(t, r): return panel(2, 14, 126, 120, r), panel(8, 20, 120, 114, tuple(max(0, k - 6) for k in r)), text(t, 64, 69, 62)


def trigger(t, left):
    r = (34, 14) if left else (14, 34)
    return panel(6, 2, 122, 124, r), panel(12, 8, 116, 118, tuple(k - 6 for k in r)), text(t, 64, 67, 62)


def dpad(way):
    def plus(o, i): return box(64 - i, 64 - o, 64 + i, 64 + o) | box(64 - o, 64 - i, 64 + o, 64 + i)
    d = {'left': poly((8, 64), (30, 52), (30, 76)), 'right': poly((120, 64), (98, 76), (98, 52)),
         'up': poly((64, 8), (76, 30), (52, 30)), 'down': poly((64, 120), (52, 98), (76, 98))}[way]
    return plus(63, 21), plus(57, 16), d


def lines(w, *ys):
    m = np.zeros_like(X, bool)
    for y in ys: m |= line(64 - w, y, 64 + w, y, 10, True)
    return m


def sets():
    cross = line(36, 36, 92, 92, 15) | line(92, 36, 36, 92, 15)
    ring = circle(64, 64, 39) & ~circle(64, 64, 25)
    def tri(k): return poly((64, 64 - 40 * k), (64 + 36 * k, 64 + 24 * k), (64 - 36 * k, 64 + 24 * k))
    square = box(32, 32, 96, 96) & ~box(45, 45, 83, 83)
    create = line(64, 30, 64, 50, 10, True) | line(38, 40, 50, 55, 10, True) | line(90, 40, 78, 55, 10, True) | \
        (panel(40, 68, 88, 96, (6, 6)))
    view = (box(32, 34, 78, 70) & ~box(41, 43, 69, 61)) & ~box(46, 50, 100, 98) | (box(50, 54, 96, 94) & ~box(59, 63, 87, 85))
    pads = {f'{k}button': dpad(k) for k in ('left', 'right', 'up', 'down')}
    menu = round_(lines(26, 44, 64, 84))
    ps = {'a': round_(cross), 'b': round_(ring), 'x': round_(tri(1.15) & ~tri(0.57)), 'y': round_(square),
          'l': shoulder('L1', (40, 10)), 'r': shoulder('R1', (10, 40)), 'zl': trigger('L2', 1), 'zr': trigger('R2', 0),
          'plusbutton': menu, 'minusbutton': round_(create)}
    xbox = {'l': shoulder('LB', (40, 10)), 'r': shoulder('RB', (10, 40)), 'zl': trigger('LT', 1), 'zr': trigger('RT', 0),
            'plusbutton': menu, 'minusbutton': round_(view)}
    return {'playstation': ps | pads, 'xbox': xbox | pads}


def draw(icon, disabled):   # premultiplied RGBA 0..255 on the sample grid
    out, fill, sym = icon
    light, body = ((208,) * 3, (144,) * 3) if disabled else ((255,) * 3, (0, 176, 255))
    c = np.zeros(X.shape + (4,), np.float32)
    c[..., :3] = light
    c[fill & ~sym, :3] = body
    c[..., 3] = 255 * out
    return c


# ---- ASTC 4x4: the block kinds flat art needs, with 8-bit endpoints but for the two-plane one
WEIGHTS = {4: [0, 21, 43, 64], 8: [0, 9, 18, 27, 37, 46, 55, 64], 16: [0, 4, 8, 12, 17, 21, 25, 29, 35, 39, 43, 47, 52, 56, 60, 64]}
MODE = {4: 0x42, 8: 0x53, 16: 0x242}


def trits(T):   # the five trits a T value holds (Khronos Data Format, ASTC, integer sequence encoding)
    b = [T >> i & 1 for i in range(8)]
    if T >> 2 & 7 == 7: C, t4, t3 = (T >> 5 & 7) << 2 | T & 3, 2, 2
    else:
        C = T & 31
        t4, t3 = (2, b[7]) if T >> 5 & 3 == 3 else (b[7], T >> 5 & 3)
    if C & 3 == 3: t2, t1, t0 = 2, C >> 4, (C >> 3 & 1) << 1 | (C >> 2 & 1 & ~(C >> 3))
    elif C >> 2 & 3 == 3: t2, t1, t0 = 2, 2, C & 3
    else: t2, t1, t0 = C >> 4, C >> 2 & 3, (C >> 1 & 1) << 1 | (C & 1 & ~(C >> 1))
    return t0, t1, t2, t3, t4


TRITS = {trits(T): T for T in reversed(range(256))}   # the smallest T of each


def colour48(v):   # an endpoint value of 48 levels: trit << 4 | bits dcba
    a, bcd = -(v & 1) & 0x1ff, v >> 1 & 7
    T = ((v >> 4) * 22 + (bcd << 6 | bcd)) ^ a
    return a & 0x80 | T >> 2


C48 = np.array([colour48(v) for v in range(48)])


def two_planes(t):   # colour along one line, alpha on its own: an icon's outline and its edge in one block
    c, al = t[:, :3], t[:, 3]
    d = c[:, None] - c[None]
    i, j = divmod(int((d * d).sum(-1).argmax()), 16)
    e = [np.abs(C48[:, None] - x).argmin(0) for x in (c[i], c[j])]
    if C48[e[0]].sum() > C48[e[1]].sum(): e.reverse()
    e0, e1 = C48[e[0]].astype(float), C48[e[1]].astype(float)
    lo, hi = int(np.abs(C48 - al.min()).argmin()), int(np.abs(C48 - al.max()).argmin())
    def weights(w): return np.abs(np.clip(w, 0, 1)[:, None] * 64 - np.array(WEIGHTS[4])).argmin(1)
    wc = weights((c - e0) @ (e1 - e0) / max((e1 - e0) @ (e1 - e0), 1e-6))
    wa = weights((al - C48[lo]) / max(float(C48[hi] - C48[lo]), 1e-6))
    vals = [int(x) for k in range(3) for x in (e[0][k], e[1][k])] + [lo, hi]
    v, at = MODE[4] | 1 << 10 | 12 << 13, 17
    for g in (vals[:5], vals[5:]):
        T = TRITS[tuple((x >> 4) for x in g) + (0,) * (5 - len(g))]
        for x, (sh, n) in zip(g, ((0, 2), (2, 2), (4, 1), (5, 2), (7, 1))):
            v |= ((x & 15) | (T >> sh & (1 << n) - 1) << 4) << at
            at += 4 + n
    v |= 3 << 62   # the second plane is alpha's
    for k in range(16):
        for n, x in ((2 * k, wc[k]), (2 * k + 1, wa[k])):
            v |= (int(x) & 1) << (127 - 2 * n) | (int(x) >> 1) << (126 - 2 * n)
    return v.to_bytes(16, 'little')


def block(t):   # t: 16 texels, RGBA
    q = np.rint(t).astype(int)
    if (q == q[0]).all(): return b'\xfc\xfd' + b'\xff' * 6 + struct.pack('<4H', *(int(v) * 257 for v in q[0]))
    if (q[:, 3] == q[0, 3]).all() and q[0, 3] == 255: cem, levels = 8, 8                 # RGB
    elif (q[:, :3] == q[0, 0]).all(): cem, levels = 4, 16                                # luminance and alpha
    else: return two_planes(t)
    d = t[:, None] - t[None]
    i, j = divmod(int((d * d).sum(-1).argmax()), 16)   # the two texels furthest apart
    if q[i, :3].sum() > q[j, :3].sum(): i, j = j, i    # the other order means blue contraction
    e0, e1 = q[i].astype(float), q[j].astype(float)
    w = np.clip((t - e0) @ (e1 - e0) / ((e1 - e0) @ (e1 - e0)), 0, 1) * 64
    wi = np.abs(w[:, None] - np.array(WEIGHTS[levels])).argmin(1)
    ch = (0, 3) if cem == 4 else range(3)
    v, at = MODE[levels] | cem << 13, 17
    for c in ch:
        for e in (q[i], q[j]):
            v |= int(e[c]) << at
            at += 8
    n = levels.bit_length() - 1
    for k, x in enumerate(wi):
        for b in range(n): v |= (int(x) >> b & 1) << (127 - k * n - b)
    return v.to_bytes(16, 'little')


def level(px):   # block-linear, as the game stores it
    h, w = px.shape[0] // 4, px.shape[1] // 4
    row, gobs = w * 16, 4
    while gobs > 1 and h <= 4 * gobs: gobs //= 2
    gw = (row + 63) // 64
    out = bytearray(gw * 512 * ((h + 8 * gobs - 1) // (8 * gobs)) * gobs)
    for y in range(h):
        for x in range(w):
            b = block(px[y * 4:y * 4 + 4, x * 4:x * 4 + 4].reshape(16, 4))
            xx = x * 16
            g = (y // (8 * gobs) * gw + xx // 64) * gobs * 512 + y % (8 * gobs) // 8 * 512
            xx, yy = xx % 64, y % 8
            o = g + ((xx & 32) << 3 | (yy & 6) << 5 | (xx & 16) << 1 | (yy & 1) << 4)
            out[o:o + 16] = b
    return bytes(out)


def texture(c):
    out = b''
    for m in range(6):
        k = S << m
        n = max(N * S // k, 1)
        a = c[..., 3:].reshape(n, k, n, k, 1).mean((1, 3))
        rgb = (c[..., :3] * c[..., 3:]).reshape(n, k, n, k, 3).mean((1, 3)) / np.maximum(a, 1e-6)
        rgb = np.where(a > 0, rgb, c[0, 0, :3])   # outside: the outline's colour, transparent
        out += level(np.concatenate([rgb, a], -1))
    return out


def frame(d, size):   # a zstd frame of exactly size bytes, the rest a skippable frame
    for lv in (22, 19, 15, 9, 5, 3):
        z = zstandard.ZstdCompressor(level=lv, write_content_size=True).compress(d)
        if len(z) == size: return z
        if len(z) <= size - 8: return z + struct.pack('<II', 0x184D2A50, size - len(z) - 8) + bytes(size - len(z) - 8)
    raise SystemExit(f'make_prompts: {len(z)} bytes do not fit into {size}')


def main():
    sdf, out = Sdf(sys.argv[1], sys.argv[2]), Path(sys.argv[3])
    for name, icons in sets().items():
        slices = {}
        for key, icon in icons.items():
            names = [(DIR + key + '.dds', 0), (DIR + key + '-disabled.dds', 1)]
            if key == 'a': names.append(('moria/baked/art/ui/end_stats/ui_common_abutton.dds', 0))   # a battle's results
            for file, disabled in names:
                (pack, off, full, size, z, _), = sdf.files[file][1]
                d = texture(draw(icon, disabled))
                assert z and len(d) == full == 23040
                if pack not in slices: slices[pack] = bytearray(sdf.read(*sdf.slices[pack]))
                slices[pack][off:off + size] = frame(d, size)
        folder = out / f'romfs-patches-{name}'
        rows = []
        for pack, data in slices.items():
            rel = next(k for k, v in sdf.at.items() if v == sdf.slices[pack])
            (folder / rel).parent.mkdir(parents=True, exist_ok=True)
            (folder / rel).write_bytes(data)
            orig = hashlib.sha256(sdf.read(*sdf.slices[pack])).hexdigest()
            rows.append(f'{rel}\t{len(data)}\t{hashlib.sha256(data).hexdigest()}\t{orig}\n')
        (folder / 'manifest.tsv').write_text(''.join(rows), newline='\n')
        print(f'{folder.name}: {len(icons) * 2} icons, {len(rows)} archives')


if __name__ == '__main__':
    main()
