"""How bright an HDR10 present shot is (AC_PRESENT_SHOT with AC_HDR=1: sRGB bytes, 255 = AC_HDR_UI_NITS), and where it
passes the game's white: a grey picture with those pixels red (203..400 nits) and white (above).
    python tools/shot_nits.py <ui nits> <in.png> <out.png>"""
import sys

import numpy as np

from shots_sheet import read, write

a = read(sys.argv[2])[..., :3] / 255.0
n = np.where(a <= .04045, a / 12.92, ((a + .055) / 1.055) ** 2.4).max(-1) * float(sys.argv[1])
print(' '.join(f'p{q:g} {np.percentile(n, q):.0f}' for q in (50, 80, 90, 95, 99, 99.9, 100)), 'nits')
o = np.repeat((n / 203 * 120).clip(0, 120)[..., None], 3, -1)
o[n > 210] = (255, 0, 0)
o[n > 400] = 255
write(sys.argv[3], o.astype(np.uint8))
