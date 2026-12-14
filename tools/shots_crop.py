"""One region of several screenshots side by side, enlarged without smoothing.
Usage: shots_crop.py <out.png> <x> <y> <w> <h> <zoom> <columns> <png...>  (x, y, w, h in pixels of a 1920x1080 picture)"""
import sys

import numpy as np

from shots_sheet import read, write

out, (x, y, w, h, z, cols) = sys.argv[1], map(int, sys.argv[2:8])
t = []
for p in sys.argv[8:]:
    a = read(p)
    k = a.shape[1] / 1920
    c = a[round(y * k):round((y + h) * k), round(x * k):round((x + w) * k)]
    ih, iw = (np.arange(h * z) * c.shape[0] // (h * z)), (np.arange(w * z) * c.shape[1] // (w * z))
    t.append(np.pad(c[ih][:, iw], ((0, 4), (0, 4), (0, 0)), constant_values=255))
while len(t) % cols:
    t.append(np.zeros_like(t[0]))
write(out, np.concatenate([np.concatenate(t[i:i + cols], 1) for i in range(0, len(t), cols)], 0))
