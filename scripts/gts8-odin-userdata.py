#!/usr/bin/env python3
"""mk_odin_userdata.py RAW OUT.tar: RAW -> Android sparse image (4 KiB blocks, zero runs as DONT_CARE)
-> LZ4 frame, stored in OUT.tar as userdata.img.lz4 (Odin AP slot)."""
import os, struct, sys, tarfile
import lz4.frame

BLK = 4096
raw, out_tar = sys.argv[1], sys.argv[2]
size = os.path.getsize(raw)
assert size % BLK == 0, 'image must be a multiple of 4 KiB'
total = size // BLK
ZERO = bytes(BLK)

# pass 1: chunk list (runs of nonzero blocks / zero blocks)
chunks = []  # (kind, start_block, count)
with open(raw, 'rb') as f:
    idx = 0
    cur = None
    while True:
        buf = f.read(BLK * 4096)
        if not buf:
            break
        for i in range(0, len(buf), BLK):
            kind = 'z' if buf[i:i + BLK] == ZERO else 'r'
            if cur and cur[0] == kind:
                cur[2] += 1
            else:
                if cur:
                    chunks.append(tuple(cur))
                cur = [kind, idx, 1]
            idx += 1
    if cur:
        chunks.append(tuple(cur))
print(f'{total} blocks, {len(chunks)} chunks, raw blocks {sum(c[2] for c in chunks if c[0]=="r")}', flush=True)

lz4_path = out_tar + '.userdata.img.lz4'
sparse_size = 28 + 12 * len(chunks) + sum(c[2] * BLK for c in chunks if c[0] == 'r')
# The frame options of Samsung's own *.img.lz4 (FLG 0x6c, BD 0x60): independent 1 MiB blocks, content size and
# content checksum. Odin rejects other frames as "LZ4 is invalid".
with open(raw, 'rb') as f, lz4.frame.open(lz4_path, 'wb', block_size=lz4.frame.BLOCKSIZE_MAX1MB, block_linked=False,
                                          content_checksum=True, source_size=sparse_size) as z:
    z.write(struct.pack('<IHHHHIIII', 0xED26FF3A, 1, 0, 28, 12, BLK, total, len(chunks), 0))
    for kind, start, count in chunks:
        if kind == 'z':
            z.write(struct.pack('<HHII', 0xCAC3, 0, count, 12))
        else:
            z.write(struct.pack('<HHII', 0xCAC1, 0, count, 12 + count * BLK))
            f.seek(start * BLK)
            left = count * BLK
            while left:
                b = f.read(min(left, 64 << 20))
                z.write(b)
                left -= len(b)
csize = os.path.getsize(lz4_path)
print(f'lz4 {csize} bytes', flush=True)
assert csize < 8 * 1024**3 - 1, 'lz4 member over the ustar 8 GiB limit'
with tarfile.open(out_tar, 'w', format=tarfile.USTAR_FORMAT) as t:
    t.add(lz4_path, arcname='userdata.img.lz4')
os.unlink(lz4_path)
print('ok', out_tar, os.path.getsize(out_tar))
