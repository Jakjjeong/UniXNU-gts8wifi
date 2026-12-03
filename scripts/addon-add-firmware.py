#!/usr/bin/env python3
"""Add the Adreno 730 firmware to a GPU addon (NGPUADD2) as gts8-firmware/<name>, on the build host only.

usage: addon-add-firmware.py IN.bin OUT.bin [FIRMWARE_DIR]   (default ~/tabs8-fw/gpu)

The kernel built with GTS8_GPU_FIRMWARE_EXTERNAL=1 carries no firmware; its GPU probe (package/Gts8GpuProbe.cpp) reads these
files from the boot payload's addon. The bodies are zlib streams of stored blocks (level 0), which the probe copies out without
an inflater. The vendor images stay on this machine: never commit them or an addon that holds them.
"""
import struct
import sys
import zlib
from pathlib import Path

NAMES = ('gmu_gen70000.bin', 'a730_sqe.fw', 'a730_zap.elf')


def pad(b):
    return b + bytes(-len(b) % 8)


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit(__doc__)
    data = Path(sys.argv[1]).read_bytes()
    assert data[:8] == b'NGPUADD2', 'not an addon'
    count = struct.unpack_from('<I', data, 8)[0]
    firmware = Path(sys.argv[3]) if len(sys.argv) == 4 else Path.home() / 'tabs8-fw/gpu'
    at, entries = 24, []
    for _ in range(count):
        plen, mode, size, packed = struct.unpack_from('<IIQQ', data, at)
        end = at + 24 + ((plen + 7) & ~7) + ((packed + 7) & ~7)
        name = data[at + 24:at + 24 + plen - 1].decode()
        if not name.startswith('gts8-firmware/'):
            entries.append(data[at:end])
        at = end
    for name in NAMES:
        body = (firmware / name).read_bytes()
        path = ('gts8-firmware/' + name).encode() + b'\0'
        packed = zlib.compress(body, 0)
        entries.append(struct.pack('<IIQQ', len(path), 0o644, len(body), len(packed)) + pad(path) + pad(packed))
    body = b''.join(entries)
    Path(sys.argv[2]).write_bytes(b'NGPUADD2' + struct.pack('<IIQ', len(entries), 0, 24 + len(body)) + body)
    print(f'{sys.argv[2]}: {len(entries)} files, firmware from {firmware}')


main()
