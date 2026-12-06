#!/bin/bash
# Pull the macOS kernel message buffer that LegacyDisplayProbe27.cpp (log=1) writes to the last 32 MiB of userdata, from TWRP.
# GTS8LOG2 (default): an append-only stream of the message-buffer text (block 0 header, blocks 1.. the stream, wrapping after
# 32 MiB). GTS8LOG1 (logring=1): the last 1 MiB ring.
# Usage: read-mac-log.sh OUT.txt   (adb in PATH or ADB=..., the tablet in TWRP)
set -euo pipefail
ADB=${ADB:-adb}; OUT=${1:-mac-log.txt}
SIZE=$($ADB shell 'blockdev --getsize64 /dev/block/by-name/userdata' | tr -d '\r')
SKIP=$(( SIZE / 4096 - 8192 ))
$ADB exec-out "dd if=/dev/block/by-name/userdata bs=4096 skip=$SKIP count=8192 2>/dev/null" > "$OUT.raw"
python3 - "$OUT.raw" "$OUT" <<'PY'
import struct, sys
d = open(sys.argv[1], 'rb').read()
if d[:8] == b'GTS8LOG2':
    seq, total, cap, now, lost = struct.unpack_from('<QQQQQ', d, 8)
    stream = d[4096:4096 + cap]
    if total <= cap:
        text = stream[:total]
    else:
        start = total % cap
        text = stream[start:] + stream[:start]
    text = text.replace(b'\0', b'')
    open(sys.argv[2], 'wb').write(text)
    wrapped = f', wrapped: oldest {total - cap} bytes gone' if total > cap else ''
    print(f'sequence {seq} (about {seq * 2} s), {total} bytes appended{wrapped}, {lost} failed writes, {len(text)} bytes of text -> {sys.argv[2]}')
    sys.exit(0)
if d[:8] != b'GTS8LOG1':
    sys.exit('no GTS8LOG1/GTS8LOG2 header (log not written yet?)')
seq, size, index, now = struct.unpack_from('<QIiQ', d, 8)
ring = d[4096:4096 + size]
text = ring[index:] + ring[:index]
text = text.replace(b'\0', b'')
open(sys.argv[2], 'wb').write(text)
print(f'sequence {seq} (about {seq * 2} s), {size} byte ring, {len(text)} bytes of text -> {sys.argv[2]}')
PY
