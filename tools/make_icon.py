"""Draws runtime/tacticbunnies.ico, the icon of the launcher and the game: the letters TB, drawn
here: the launcher's title font belongs to the game and never enters the repository.

    toolchain/python/python.exe tools/make_icon.py [preview.png]
"""
import struct
import sys
import zlib
from pathlib import Path

import numpy as np

N = 1024    # drawn at this size without anti-aliasing, then averaged down
Y, X = np.mgrid[0:N, 0:N] / N * 256   # the drawing's own units: 256 x 256
BLUE, STRIPE, NAVY = (0, 81, 181), (10, 95, 204), (11, 31, 92)
YELLOW, AMBER, WHITE = (255, 210, 0), (240, 150, 0), (255, 255, 255)


def limb(r, *p):
    """A band r wide on both sides of the line through the points p."""
    near = np.full((N, N), np.inf)
    for (x0, y0), (x1, y1) in zip(p, p[1:]):
        dx, dy = x1 - x0, y1 - y0
        t = np.clip(((X - x0) * dx + (Y - y0) * dy) / (dx * dx + dy * dy), 0, 1)
        near = np.minimum(near, np.hypot(X - x0 - t * dx, Y - y0 - t * dy))
    return near <= r


def polygon(*p):
    inside = np.zeros((N, N), bool)
    for (x0, y0), (x1, y1) in zip(p, p[1:] + p[:1]):
        if y0 != y1:
            inside ^= ((y0 > Y) != (y1 > Y)) & (X < (x1 - x0) * (Y - y0) / (y1 - y0) + x0)
    return inside


def rounded(x, y, w, h, r):
    dx, dy = np.maximum(np.abs(X - x - w / 2) - w / 2 + r, 0), np.maximum(np.abs(Y - y - h / 2) - h / 2 + r, 0)
    return dx * dx + dy * dy <= r * r


T = ((36, 66), (118, 66), (118, 100), (94, 100), (94, 186), (60, 186), (60, 100), (36, 100))
B = ((142, 78), (196, 78), (216, 96), (216, 118), (206, 131), (220, 146), (220, 178), (200, 198), (142, 198))
GAP = ((94, 100), (142, 100), (142, 186), (94, 186))   # between the two: the outline closes it
HOLES = (((174, 104), (187, 104), (187, 120), (174, 120)), ((174, 146), (190, 146), (190, 171), (174, 171)))


def turned(p, down=0, deg=-7):
    """The points turned round the middle of the icon, then moved down."""
    c, s = np.cos(np.radians(deg)), np.sin(np.radians(deg))
    return [(128 + (x - 128) * c - (y - 128) * s, 128 + (x - 128) * s + (y - 128) * c + down) for x, y in p]


def letter(p, g, down=0):
    """A letter, g units larger all round and so with round corners."""
    p = turned(p, down)
    return polygon(*p) | limb(g, *p, p[0])


def draw():
    rgb, alpha = np.zeros((N, N, 3)), rounded(4, 4, 248, 248, 54)

    def fill(mask, colour):
        rgb[mask & alpha] = colour

    fill(alpha, BLUE)
    fill((Y + X * 0.36 > 92) & (Y + X * 0.36 < 158), STRIPE)
    for g, colour in ((23, WHITE), (17, NAVY)):               # the thick outline, with a white edge
        fill(np.logical_or.reduce([letter(p, g, down) for p in (T, B, GAP) for down in (0, 9)]), colour)
    holes = np.logical_or.reduce([polygon(*turned(h)) for h in HOLES])
    for p in (T, B):
        for down in range(9, 0, -1):                          # the letters' thickness
            fill(letter(p, 4, down), AMBER)
        fill(letter(p, 4), YELLOW)
    fill(holes, NAVY)
    return rgb, alpha


def png(rgb, alpha, size):
    """The drawing at size x size; the average keeps the edges' colour out of the transparent corners."""
    step = np.arange(size + 1) * N // size
    def shrink(a):
        s = np.add.reduceat(np.add.reduceat(a, step[:-1], 0), step[:-1], 1)
        return s
    a = shrink(alpha.astype(float))
    c = shrink(rgb * alpha[..., None]) / np.maximum(a, 1)[..., None]
    full = np.outer(np.diff(step), np.diff(step))
    px = np.dstack([c, 255 * a / full]).round().astype(np.uint8)
    rows = b''.join(b'\0' + r.tobytes() for r in px)
    def chunk(t, b):
        return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 6, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(rows, 9)) + chunk(b'IEND', b''))


def main():
    art = draw()
    sizes = (256, 128, 64, 48, 32, 24, 20, 16)
    images = [png(*art, s) for s in sizes]
    head, at = struct.pack('<HHH', 0, 1, len(sizes)), 6 + 16 * len(sizes)
    for s, b in zip(sizes, images):
        head += struct.pack('<BBBBHHII', s % 256, s % 256, 0, 0, 1, 32, len(b), at)
        at += len(b)
    (Path(__file__).resolve().parent.parent / 'runtime/tacticbunnies.ico').write_bytes(head + b''.join(images))
    if len(sys.argv) > 1:
        Path(sys.argv[1]).write_bytes(png(*art, 512))


if __name__ == '__main__':
    main()
