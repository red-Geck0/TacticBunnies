"""Draws runtime/tacticbunnies.ico, the icon of the launcher and the game: a bunny on a tile of a tactics board.

    toolchain/python/python.exe tools/make_icon.py [preview.png]
"""
import struct
import sys
import zlib
from pathlib import Path

import numpy as np

N = 1024    # drawn at this size without anti-aliasing, then averaged down
Y, X = np.mgrid[0:N, 0:N] / N * 256   # the drawing's own units: 256 x 256
BLUE, STRIPE, DEEP = (0, 81, 181), (10, 95, 204), (6, 34, 100)
NAVY, WHITE, SHADE = (11, 31, 92), (255, 255, 255), (201, 214, 245)
YELLOW, AMBER, CYAN = (255, 210, 0), (240, 150, 0), (0, 182, 255)


def ellipse(cx, cy, rx, ry, deg=0):
    a = np.radians(deg)
    u, v = (X - cx) * np.cos(a) + (Y - cy) * np.sin(a), (Y - cy) * np.cos(a) - (X - cx) * np.sin(a)
    return (u / rx) ** 2 + (v / ry) ** 2 <= 1


def polygon(*p):
    inside = np.zeros((N, N), bool)
    for (x0, y0), (x1, y1) in zip(p, p[1:] + p[:1]):
        if y0 != y1:
            inside ^= ((y0 > Y) != (y1 > Y)) & (X < (x1 - x0) * (Y - y0) / (y1 - y0) + x0)
    return inside


def rounded(x, y, w, h, r):
    dx, dy = np.maximum(np.abs(X - x - w / 2) - w / 2 + r, 0), np.maximum(np.abs(Y - y - h / 2) - h / 2 + r, 0)
    return dx * dx + dy * dy <= r * r


def bunny(g):
    """The silhouette, g units larger all round: a head and two ears, the right one leaning."""
    return (ellipse(128, 142, 58 + g, 50 + g) | ellipse(102, 66, 19 + g, 50 + g, -8)
            | ellipse(160, 70, 19 + g, 48 + g, 22))


def draw():
    rgb, alpha = np.zeros((N, N, 3)), rounded(4, 4, 248, 248, 54)

    def fill(mask, colour):
        rgb[mask & alpha] = colour

    fill(alpha, BLUE)
    fill((Y + X * 0.36 > 92) & (Y + X * 0.36 < 158), STRIPE)
    top, left, right, low = (128, 128), (22, 178), (234, 178), (128, 228)
    fill(polygon(left, low, right, (234, 196), (128, 246), (22, 196)), AMBER)   # the tile: its side, then its top
    fill(polygon(top, right, low, left), YELLOW)
    fill(bunny(9), NAVY)
    fill(bunny(0), WHITE)
    fill(bunny(0) & ~ellipse(120, 132, 62, 54) & (Y > 120), SHADE)
    fill(ellipse(102, 70, 8, 34, -8) | ellipse(160, 74, 8, 32, 22), CYAN)
    for x in (106, 150):
        fill(ellipse(x, 138, 9, 13), NAVY)
        fill(ellipse(x + 3, 133, 3, 4), WHITE)
    fill(polygon((119, 156), (137, 156), (128, 166)), NAVY)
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
