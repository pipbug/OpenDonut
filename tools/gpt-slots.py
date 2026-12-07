#!/usr/bin/env python3
# Dump GPT entry attributes for donut A/B partitions from a raw eMMC image.
# Usage: python3 gpt-slots.py mmcblk0.img
import struct, sys, zlib

f = open(sys.argv[1], 'rb')
f.seek(512)
hdr = f.read(92)
assert hdr[:8] == b'EFI PART', 'no GPT header at LBA1'
ent_lba, n_ent, ent_sz, ent_crc = struct.unpack_from('<QIII', hdr, 72)
f.seek(ent_lba * 512)
raw = f.read(n_ent * ent_sz)
print(f'entries @LBA {ent_lba}, {n_ent} x {ent_sz}B, crc {"ok" if zlib.crc32(raw) & 0xffffffff == ent_crc else "BAD"}')

for i in range(n_ent):
    e = raw[i * ent_sz:(i + 1) * ent_sz]
    if e[:16] == b'\0' * 16:
        continue
    first, last, attr = struct.unpack_from('<QQQ', e, 32)
    name = e[56:128].decode('utf-16-le').rstrip('\0')
    mark = '  <-- A/B' if name.endswith(('_a', '_b')) else ''
    print(f'p{i+1:<3}{name:<12} attr=0x{attr:016x} bits63..48={attr >> 48:016b}{mark}')
