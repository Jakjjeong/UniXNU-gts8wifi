#!/usr/bin/env python3
"""SPDX-License-Identifier: BSD-2-Clause-Patent
addon-merge.py IN.bin OUT.bin PREFIX DIR ...: adds files to an addon (NGPUADD2); the entries already there stay byte for byte (the firmware entries are stored, not deflated, and the kernel reads them so)."""
import os, struct, sys, zlib
from pathlib import Path
pad = lambda b: b + bytes(-len(b) % 8)
def entries(d):
    assert d[:8] == b'NGPUADD2'; at = 24; out = []
    for _ in range(struct.unpack_from('<I', d, 8)[0]):
        pl, mode, size, packed = struct.unpack_from('<IIQQ', d, at); s = at; at += 24
        name = d[at:at + pl - 1].decode(); at += (pl + 7) & ~7; first = d[at + 2] if packed > 2 else 0; at += (packed + 7) & ~7
        out.append((name, mode, size, packed, d[s:at].ljust(at - s, b'\0')))
    return out, d
d = Path(sys.argv[1]).read_bytes(); old, _ = entries(d); new = []
for prefix, directory in zip(sys.argv[3::2], sys.argv[4::2]):
    for p in sorted(Path(directory).rglob('*')):
        if p.is_file():
            body = p.read_bytes(); z = zlib.compress(body, 9); n = f'{prefix}/{p.relative_to(directory)}'; raw = n.encode() + b'\0'; mode = 0o755 if os.access(p, os.X_OK) else 0o644
            assert len(raw) <= 160 and zlib.decompress(z) == body
            new.append((n, mode, len(body), len(z), struct.pack('<IIQQ', len(raw), mode, len(body), len(z)) + pad(raw) + pad(z)))
names = {n[0] for n in new}; keep = [e for e in old if e[0] not in names]
blob = b''.join(e[4] for e in keep + new)
Path(sys.argv[2]).write_bytes(b'NGPUADD2' + struct.pack('<IIQ', len(keep) + len(new), struct.unpack_from('<I', d, 12)[0], 24 + len(blob)) + blob)
check, _ = entries(Path(sys.argv[2]).read_bytes()); assert [c[4] for c in check[:len(keep)]] == [e[4] for e in keep]
print(len(keep), 'entries unchanged,', [(n[0], oct(n[1]), n[2]) for n in new])
