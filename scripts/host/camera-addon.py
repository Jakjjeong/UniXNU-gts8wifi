#!/usr/bin/env python3
"""SPDX-License-Identifier: BSD-2-Clause-Patent
camera-addon.py SENSORMODULE.bin IN_ADDON OUT_ADDON: decode the Hi-1337 register tables from your own tablet's camera module file and add
them to a runtime addon (NGPUADD2) as gts8-firmware/camera/hi1337.regs, which the kernel's camera (package/Gts8TouchProbe.cpp) reads.

SENSORMODULE.bin is /vendor/lib64/camera/com.samsung.sensormodule.0_hynix_hi1337.bin from the tablet's own vendor partition (in TWRP:
mount -o ro /dev/block/mapper/vendor /mnt/vro, then adb pull). It is Samsung's file: keep it and the addon on your machine, never publish
them. The file is a Qualcomm "Chromatix" parameter file (Parameter Parser V3.4.0): a symbol table of {0xffffffff, offset, size, id,
name[40]} records and a data area; a register setting is the word run {id, address, count, id + 1, address type, data type, operation,
flag, id + 2}, and its value is the data of symbol id + 2 (identical values share one entry). Sections packed: 1 init, 10-13 the four
modes (4128x3096, 4128x2320, 2000x1500, 1000x748), 20 stream on, 21 stream off."""
import struct, sys, zlib

def decode(path):
    d = open(path, 'rb').read()
    if not d.startswith(b'QTI Chromatix Header'):
        raise SystemExit('not a Chromatix parameter file')
    w = struct.unpack_from('<16I', d, 0xa0)
    symtab, data0 = w[3], w[6]
    syms = {}
    pos = d.find(b'\xff\xff\xff\xff', symtab - 8)
    while d[pos:pos + 4] == b'\xff\xff\xff\xff':
        off, size, ident = struct.unpack_from('<III', d, pos + 4)
        syms[ident] = (off, size)
        pos += 56
    def value(ident):
        off, size = syms[ident]
        return list(struct.unpack_from('<%dI' % (size // 4), d, data0 + off))
    entries = []
    for al in range(4):
        n = (len(d) - al) // 4
        W = struct.unpack_from('<%dI' % n, d, al)
        for k in range(n - 9):
            if (W[k + 3] == W[k] + 1 and W[k + 8] == W[k] + 2 and W[k + 1] < 0x10000 and 1 <= W[k + 2] < 5000
                    and W[k] in syms and W[k + 8] in syms and W[k + 4] in (1, 2) and W[k + 5] in (1, 2, 4)):
                try:
                    entries.append((al + 4 * k, W[k + 1], W[k + 5], value(W[k + 8])))
                except struct.error:
                    pass
    entries.sort()
    groups = []
    for e in entries:
        if groups and e[0] - groups[-1][-1][0] <= 40:
            groups[-1].append(e)
        else:
            groups.append([e])
    return groups

def find(groups, test, what):
    hits = [g for g in groups if test(g)]
    if not hits:
        raise SystemExit('could not find the ' + what)
    return hits

def main():
    groups = decode(sys.argv[1])
    regs = lambda g: {e[1]: e[3][0] for e in g}
    init = find(groups, lambda g: len(g) > 1000 and g[0][1] == 0x0790, 'init table')[0]
    modes = find(groups, lambda g: 80 <= len(g) <= 100 and 0x0b12 in regs(g), 'mode tables')
    size = lambda g: (regs(g)[0x0b12], regs(g)[0x0b14])
    want = [(4128, 3096), (4128, 2320), (2000, 1500), (1000, 748)]
    bysize = {size(g): g for g in modes}
    missing = [s for s in want if s not in bysize]
    if missing:
        raise SystemExit(f'mode tables missing: {missing}; found {sorted(bysize)}')
    stream = find(groups, lambda g: g[0][1] == 0x0b00 and len(g) <= 4, 'stream on/off settings')[0]
    def sec(sid, group):
        body = b''.join(struct.pack('<HBBI', e[1], e[2], 0, v) for e in group for v in e[3])
        return struct.pack('<II', sid, len(body) // 8) + body
    secs = [sec(1, init)] + [sec(10 + i, bysize[s]) for i, s in enumerate(want)] + [sec(20, [stream[0]]), sec(21, [stream[1]])]
    blob = b'H1337RG1' + struct.pack('<I', len(secs)) + b''.join(secs)
    a = bytearray(open(sys.argv[2], 'rb').read())
    if a[:8] != b'NGPUADD2':
        raise SystemExit('not an addon')
    count = struct.unpack_from('<I', a, 8)[0]
    path = b'gts8-firmware/camera/hi1337.regs\0'
    packed = zlib.compress(blob, 0)   # stored blocks: the kernel copies them out without an inflater
    pad = lambda b: b + bytes(-len(b) % 8)
    a += struct.pack('<IIQQ', len(path), 0o644, len(blob), len(packed)) + pad(path) + pad(packed)
    struct.pack_into('<I', a, 8, count + 1)
    struct.pack_into('<Q', a, 16, len(a))
    open(sys.argv[3], 'wb').write(a)
    print(f'init {len(init)} registers, modes {[f"{w}x{h}" for w, h in want]}, {len(blob)} bytes -> {sys.argv[3]}')

if __name__ == '__main__':
    main()
