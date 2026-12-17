#!/usr/bin/env python3
"""wavstat.py FILE: per-channel min/max/rms of a PCM wav."""
import math, struct, sys, wave
w = wave.open(sys.argv[1])
ch, width, n = w.getnchannels(), w.getsampwidth(), w.getnframes()
d = w.readframes(n)
fmt = {2: 'h', 4: 'i'}[width]
s = struct.unpack('<%d%s' % (n * ch, fmt), d)
print(sys.argv[1], 'frames', n, 'channels', ch, 'width', width)
for c in range(ch):
    v = s[c::ch]
    rms = math.sqrt(sum(x * x for x in v) / len(v))
    print(' ch%d min %d max %d rms %.0f' % (c, min(v), max(v), rms))
