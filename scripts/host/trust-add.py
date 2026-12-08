#!/usr/bin/env python3
"""SPDX-License-Identifier: BSD-2-Clause-Patent
trust-add.py IN.bundle OUT.bundle KNOWN CDHASH[:category] ...: adds hashes to the owner module of a trust bundle, sorted; the other modules stay byte for byte.
KNOWN is a CDHash that is already in the owner module (for example the first one of runtime-hashes.json)."""
import struct, sys
KNOWN = bytes.fromhex(sys.argv[3])
d = open(sys.argv[1], 'rb').read(); n = struct.unpack_from('<I', d)[0]
at = list(struct.unpack_from(f'<{n}I', d, 4)) + [len(d)]
mods = [d[at[i]:at[i + 1]] for i in range(n)]
own = [i for i, m in enumerate(mods) if any(m[24 + 24 * k:44 + 24 * k] == KNOWN for k in range(struct.unpack_from('<I', m, 20)[0]))]
assert len(own) == 1, own
m = mods[own[0]]; e = {m[o:o + 20]: m[o + 20:o + 24] for o in range(24, len(m), 24)}
print('modules', [struct.unpack_from('<I', x, 20)[0] for x in mods], 'owner module', own[0], 'ours now', {h.hex()[:8]: v.hex() for h, v in list(e.items())[:12]} if len(e) < 40 else len(e))
for a in sys.argv[4:]:
    h, _, c = a.partition(':'); h = bytes.fromhex(h); assert len(h) == 20
    e[h] = bytes([2, 0, int(c or 0), 0])
body = b''.join(h + e[h] for h in sorted(e))
mods[own[0]] = m[:20] + struct.pack('<I', len(e)) + body
cur, starts = 4 + 4 * n, []
pad = at[0] - cur; assert pad == 0, pad
for x in mods: assert len(x) % 4 == 0; starts.append(cur); cur += len(x)
open(sys.argv[2], 'wb').write(struct.pack(f'<{n + 1}I', n, *starts) + b''.join(mods))
print('wrote', sys.argv[2], cur, 'bytes')
