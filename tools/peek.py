#!/usr/bin/env python3
"""Read-only peek at BAR0 registers via sysfs. Never touches read-to-clear registers (+0x40)."""
import mmap, struct, sys
BANK = 0x2000
f = open('/sys/bus/pci/devices/0000:02:00.0/resource0', 'rb')
m = mmap.mmap(f.fileno(), 0x100000, mmap.MAP_SHARED, mmap.PROT_READ)
def rd(off):
    assert off % BANK != 0x40
    return struct.unpack_from('<I', m, off)[0]
regs = [int(a, 16) for a in sys.argv[1:]]
for b in range(4):
    print(f'bank{b} ' + ' '.join(f'{r:03x}={rd(b * BANK + r):08x}' for r in regs))
