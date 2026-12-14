"""Contact sheet and statistics of the runtime's PNG screenshots (8-bit RGB/RGBA, filter 0..4).
Usage: shots_sheet.py <out.png> <columns> <thumb width> <png...>"""
import struct
import sys
import zlib

import numpy as np


def read(p):
    b = open(p, 'rb').read()
    at, idat = 8, b''
    while at < len(b):
        n, t = struct.unpack('>I4s', b[at:at + 8])
        d = b[at + 8:at + 8 + n]
        if t == b'IHDR':
            w, h, _, ct = struct.unpack('>IIBB', d[:10])
        elif t == b'IDAT':
            idat += d
        at += 12 + n
    ch = {2: 3, 6: 4, 0: 1}[ct]
    raw = np.frombuffer(zlib.decompress(idat), np.uint8).reshape(h, 1 + w * ch)
    f, px = raw[:, 0], raw[:, 1:].reshape(h, w, ch).astype(np.int32)
    out = np.zeros_like(px)
    for y in range(h):
        up = out[y - 1] if y else np.zeros_like(px[0])
        if f[y] == 0:
            out[y] = px[y]
        elif f[y] == 1:
            out[y] = np.cumsum(px[y], 0) & 255
        elif f[y] == 2:
            out[y] = (px[y] + up) & 255
        else:
            raise SystemExit(f'{p}: filter {f[y]}')
    return out[:, :, :3].astype(np.uint8)


def write(p, a):
    h, w, _ = a.shape
    raw = np.concatenate([np.zeros((h, 1), np.uint8), a.reshape(h, w * 3)], 1).tobytes()
    ck = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    open(p, 'wb').write(b'\x89PNG\r\n\x1a\n' + ck(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                        ck(b'IDAT', zlib.compress(raw, 6)) + ck(b'IEND', b''))


def main():
    out, cols, tw = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    th = []
    for p in sys.argv[4:]:
        a = read(p)
        print(p, a.shape[1], a.shape[0], 'mean', a.mean((0, 1)).round(1), 'std', round(float(a.std()), 2))
        k = max(1, a.shape[1] // tw)
        hh, ww = a.shape[0] // k * k, a.shape[1] // k * k
        th.append(a[:hh, :ww].reshape(hh // k, k, ww // k, k, 3).mean((1, 3)).astype(np.uint8))
    H, W = th[0].shape[:2]
    rows = (len(th) + cols - 1) // cols
    sheet = np.full((rows * (H + 4), cols * (W + 4), 3), 255, np.uint8)
    for i, t in enumerate(th):
        y, x = i // cols * (H + 4), i % cols * (W + 4)
        t = t[:H, :W]
        sheet[y:y + t.shape[0], x:x + t.shape[1]] = t
    write(out, sheet)


if __name__ == '__main__':
    main()
