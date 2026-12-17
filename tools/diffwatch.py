#!/usr/bin/env python3
"""diffwatch.py BANK SECONDS: print any register in 0x000-0xffc of a bank that changes (read-only)."""
import mmap, struct, sys, time
bank, secs = int(sys.argv[1]), float(sys.argv[2])
f = open('/sys/bus/pci/devices/0000:02:00.0/resource0', 'rb')
m = mmap.mmap(f.fileno(), 0x100000, mmap.MAP_SHARED, mmap.PROT_READ)
offs = [o for o in range(0, 0x1000, 4) if o not in (0x40, 0x0a0, 0x0ac)]
base = bank * 0x2000
def snap():
    return {o: struct.unpack_from('<I', m, base + o)[0] for o in offs}
last, t0 = snap(), time.time()
print('start', flush=True)
while time.time() - t0 < secs:
    time.sleep(0.5)
    cur = snap()
    for o in offs:
        if cur[o] != last[o]:
            print(f'{time.time() - t0:6.1f}s {o:04x}: {last[o]:08x} -> {cur[o]:08x}', flush=True)
    last = cur
