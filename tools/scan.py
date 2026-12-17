#!/usr/bin/env python3
"""scan.py START END: read-only dump of a register range in every bank, skipping IRQ status."""
import mmap, struct, sys
BANK = 0x2000
start, end = int(sys.argv[1], 16), int(sys.argv[2], 16)
f = open('/sys/bus/pci/devices/0000:02:00.0/resource0', 'rb')
m = mmap.mmap(f.fileno(), 0x100000, mmap.MAP_SHARED, mmap.PROT_READ)
for off in range(start, end, 4):
    if off == 0x40:
        continue
    v = [struct.unpack_from('<I', m, b * BANK + off)[0] for b in range(4)]
    if any(v):
        print(f'{off:04x} ' + ' '.join(f'{x:08x}' for x in v))
