#!/usr/bin/env python3
"""framediff.py FILE WIDTH HEIGHT BYTES_PER_PIXEL: compare each raw frame of a
static picture with the last one; print how many rows differ slightly (dither)
and which row ranges differ grossly (damage)."""
import sys
path, w, h, bpp = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
line, size = w * bpp, w * h * bpp
d = open(path, 'rb').read()
n = len(d) // size
ref = d[(n - 1) * size:n * size]
for f in range(n - 1):
    fr = d[f * size:(f + 1) * size]
    slight, gross = 0, []
    for r in range(h):
        a, b = fr[r * line:(r + 1) * line], ref[r * line:(r + 1) * line]
        if a == b:
            continue
        if sum(abs(x - y) > 24 for x, y in zip(a[::8], b[::8])) > line // 8 // 50:
            gross.append(r)
        else:
            slight += 1
    msg = 'frame %2d: identical %4d slight %4d gross %4d' % (f, h - slight - len(gross), slight, len(gross))
    if gross:
        msg += ' (rows %d..%d)' % (gross[0], gross[-1])
    print(msg)
