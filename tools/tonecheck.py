#!/usr/bin/env python3
"""tonecheck.py FILE.wav: per-channel level, frequency and dropped-sample count of a recorded sine."""
import math, struct, sys, wave
w = wave.open(sys.argv[1])
ch, width, n = w.getnchannels(), w.getsampwidth(), w.getnframes()
rate = w.getframerate()
fs = float(1 << (8 * width - 1))
s = struct.unpack('<%d%s' % (n * ch, {2: 'h', 4: 'i'}[width]), w.readframes(n))
print(sys.argv[1], 'frames', n, 'channels', ch, 'width', width)
for c in range(ch):
    v = [x / fs for x in s[c::ch]]
    peak = max(abs(x) for x in v)
    if peak == 0:
        print(' ch%d silent' % c)
        continue
    freq = sum(1 for a, b in zip(v, v[1:]) if a < 0 <= b) * rate / n
    # A sine obeys x[i] = k x[i-1] - x[i-2]; a dropped or repeated sample breaks it.
    k = 2 * math.cos(2 * math.pi * round(freq / 100) * 100 / rate)
    bad = [i for i in range(2, n) if abs(v[i] - k * v[i - 1] + v[i - 2]) > peak * 0.02]
    print(' ch%d peak %.1f dBFS freq %.1f Hz breaks %d %s' %
          (c, 20 * math.log10(peak), freq, len(bad), bad[:6]))
