#!/usr/bin/env python3
"""Add the Adreno 730 firmware (and, with --bt, the Bluetooth firmware) to a GPU addon (NGPUADD2) as gts8-firmware/<name>, on the
build host only.

usage: addon-add-firmware.py IN.bin OUT.bin [FIRMWARE_DIR] [--bt[=BT_DIR]]
  FIRMWARE_DIR  the GPU images (default ~/tabs8-fw/gpu): gmu_gen70000.bin, a730_sqe.fw, a730_zap.elf
  --bt          also the QCA6490 files of BT_DIR (default ~/tabs8-fw/bt: hpbtfw<rom>.tlv, hpnv<rom>[g].bin and board variants
                hpnv<rom>[g].b<id>, from the tablet's /vendor/firmware) as gts8-firmware/bt/<name>

The kernel built with GTS8_GPU_FIRMWARE_EXTERNAL=1 carries no firmware; its GPU probe (package/Gts8GpuProbe.cpp) and its Bluetooth
probe (package/Gts8BluetoothProbe.cpp, bluetooth=1) read these files from the boot payload's addon. The bodies are zlib streams of
stored blocks (level 0), which the probes copy out without an inflater. The vendor images stay on this machine: never commit them or
an addon that holds them.
"""
import re
import struct
import sys
import zlib
from pathlib import Path

NAMES = ('gmu_gen70000.bin', 'a730_sqe.fw', 'a730_zap.elf')
# The names btqca.c asks for on the WCN6855 family (QCA6490): rampatch hpbtfw<rom>.tlv, NVM hpnv<rom>[g].bin or .b<board id>.
BT_NAME = re.compile(r'^(wcn)?hp(btfw[0-9a-f]{2}\.tlv|nv[0-9a-f]{2}g?\.(bin|b[0-9a-f]{2,4}))$')


def pad(b):
    return b + bytes(-len(b) % 8)


def entry(name, body):
    path = ('gts8-firmware/' + name).encode() + b'\0'
    packed = zlib.compress(body, 0)
    return struct.pack('<IIQQ', len(path), 0o644, len(body), len(packed)) + pad(path) + pad(packed)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--bt')]
    bt = [a for a in sys.argv[1:] if a.startswith('--bt')]
    if len(args) not in (2, 3) or len(bt) > 1 or (bt and bt[0] != '--bt' and not bt[0].startswith('--bt=')):
        sys.exit(__doc__)
    data = Path(args[0]).read_bytes()
    assert data[:8] == b'NGPUADD2', 'not an addon'
    count = struct.unpack_from('<I', data, 8)[0]
    firmware = Path(args[2]) if len(args) == 3 else Path.home() / 'tabs8-fw/gpu'
    at, entries = 24, []
    for _ in range(count):
        plen, mode, size, packed = struct.unpack_from('<IIQQ', data, at)
        end = at + 24 + ((plen + 7) & ~7) + ((packed + 7) & ~7)
        name = data[at + 24:at + 24 + plen - 1].decode()
        if not name.startswith('gts8-firmware/'):
            entries.append(data[at:end])
        at = end
    for name in NAMES:
        entries.append(entry(name, (firmware / name).read_bytes()))
    added = []
    if bt:
        bt_dir = Path(bt[0][5:]).expanduser() if bt[0].startswith('--bt=') else Path.home() / 'tabs8-fw/bt'
        for path in sorted(bt_dir.iterdir()):
            if path.is_file() and BT_NAME.match(path.name):
                body = path.read_bytes()
                assert 0 < len(body) <= 1 << 22, f'{path}: size {len(body)}'
                entries.append(entry('bt/' + path.name, body))
                added.append(f'{path.name} ({len(body)} bytes)')
        if not any(n.startswith('hpbtfw') for n in added) or not any(n.startswith('hpnv') for n in added):
            sys.exit(f'{bt_dir}: no hpbtfw<rom>.tlv and hpnv<rom>.bin (pull them from the tablet\'s /vendor/firmware)')
        # Gts8BluetoothProbe.cpp keeps at most 12 files with names under 40 bytes.
        assert len(added) <= 12, f'{bt_dir}: {len(added)} Bluetooth files, the probe keeps 12'
    body = b''.join(entries)
    Path(args[1]).write_bytes(b'NGPUADD2' + struct.pack('<IIQ', len(entries), 0, 24 + len(body)) + body)
    print(f'{args[1]}: {len(entries)} files, GPU firmware from {firmware}' + (f'; Bluetooth: {", ".join(added)}' if bt else ''))


main()
