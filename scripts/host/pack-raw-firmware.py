#!/usr/bin/env python3
"""Pack firmware files into the raw table Gts8WifiFile.c reads from userdata's end reserve (512 MiB before the end).
Usage: pack-raw-firmware.py OUT.bin FILE...   then from TWRP:
  dd if=OUT.bin of=/dev/block/by-name/userdata bs=4096 seek=<N>, N = userdata bytes / 4096 - 131072 COMPUTED ON THE HOST
  (TWRP's shell arithmetic is 32-bit: it wrapped and wrote into the OS image once)
The files are the tablet's own vendor firmware: never commit them or the packed table."""
import os, struct, sys
out, files = sys.argv[1], sys.argv[2:]
entries, blobs, offset = [], [], 4096
for f in files:
    data = open(f, 'rb').read()
    name = os.path.basename(f).encode()
    assert len(name) < 32 and len(data) <= 16 << 20
    entries.append(struct.pack('<32sQQ', name, offset, len(data)))
    pad = (-len(data)) % 4096
    blobs.append(data + b'\0' * pad)
    offset += len(data) + pad
head = b'GTS8FW01' + struct.pack('<I', len(entries)) + b'\0' * 4 + b''.join(entries)
assert len(head) <= 4096
open(out, 'wb').write(head.ljust(4096, b'\0') + b''.join(blobs))
print(f'{out}: {len(entries)} files, {offset} bytes')
