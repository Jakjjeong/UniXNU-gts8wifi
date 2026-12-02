#!/bin/bash
# mk_hole_fat.sh PAYLOAD OUT: rebuild the UniXNU payload FAT (176 MiB, GTS8ESP) so that no file data sits where Samsung's
# ABL writes while the 176 MiB initrd lies at pa 0xACFFF000: it writes ~0xB0200000 and zeroes 0xB1E00000-0xB2200000.
# HOLE1/HOLE2 occupy those ranges (with margin); kernel.macho is written after them into the remaining free clusters,
# fragmented if needed (the FAT driver follows the cluster chain).
set -e
P=$1; O=$2; W=$(mktemp -d)
BASE=$((0xACFFF000))
Z1S=$((0xB0000000 - BASE)); Z1E=$((0xB0400000 - BASE))
Z2S=$((0xB1C00000 - BASE)); Z2E=$((0xB2400000 - BASE))
mcopy -s -i "$P" ::/* "$W"/
rm -f "$O"; truncate -s $((176<<20)) "$O"
mformat -i "$O" -T 360448 -h 64 -s 32 -c 4 -F -R 32 -v GTS8ESP -N 53484e47 ::
mmd -i "$O" ::/EFI ::/EFI/UniXNU ::/EFI/UniXNU/Payloads
mcopy -i "$O" "$W"/EFI/UniXNU/unixnu.toml ::/EFI/UniXNU/
for f in "$W"/EFI/UniXNU/Payloads/*; do [ "$(basename "$f")" = kernel.macho ] || mcopy -i "$O" "$f" ::/EFI/UniXNU/Payloads/; done
# data region start and the first free byte offset (the next cluster after what is allocated so far)
read DATA NEXT < <(python3 - "$O" <<'PY'
import struct,sys
d=open(sys.argv[1],'rb').read()
res,=struct.unpack_from('<H',d,14); nf=d[16]; fsz,=struct.unpack_from('<I',d,36)
data=(res+nf*fsz)*512; fat=res*512
n=2
while struct.unpack_from('<I',d,fat+n*4)[0]&0x0fffffff: n+=1
print(data, data+(n-2)*2048)
PY
)
fill() { head -c "$2" /dev/zero > "$W/$1"; mcopy -i "$O" "$W/$1" "::/$1"; }
fill FILL1.BIN $(( (Z1S - NEXT + 2047) / 2048 * 2048 ))
fill HOLE1.BIN $(( Z1E - Z1S ))
fill FILL2.BIN $(( Z2S - Z1E ))
fill HOLE2.BIN $(( Z2E - Z2S ))
mdel -i "$O" ::/FILL1.BIN ::/FILL2.BIN
mcopy -i "$O" "$W"/EFI/UniXNU/Payloads/kernel.macho ::/EFI/UniXNU/Payloads/
rm -f "$W"/back.macho; mcopy -i "$O" ::/EFI/UniXNU/Payloads/kernel.macho "$W"/back.macho
cmp "$W"/back.macho "$W"/EFI/UniXNU/Payloads/kernel.macho
python3 - "$O" "$BASE" <<'PY'
import struct,sys
d=open(sys.argv[1],'rb').read(); base=int(sys.argv[2])
res,=struct.unpack_from('<H',d,14); nf=d[16]; fsz,=struct.unpack_from('<I',d,36); data=(res+nf*fsz)*512; fat=res*512
def chain(c):
    out=[]
    while 2<=c<0x0ffffff8:
        out.append(c); c=struct.unpack_from('<I',d,fat+c*4)[0]&0x0fffffff
    return out
# find kernel.macho's first cluster through its 8.3 entry in the Payloads directory: scan all dir entries
import re
best=None
for off in range(data, len(d), 32):
    e=d[off:off+32]
    if e[0:8]==b'KERNEL~1' and e[8:11]==b'MAC':
        hi,=struct.unpack_from('<H',e,20); lo,=struct.unpack_from('<H',e,26); size,=struct.unpack_from('<I',e,28)
        best=((hi<<16)|lo,size); break
c0,size=best; cl=chain(c0)
runs=[]; s=cl[0]; p=cl[0]
for c in cl[1:]:
    if c!=p+1: runs.append((s,p)); s=c
    p=c
runs.append((s,p))
bad=False
for a,b in runs:
    pa0=base+data+(a-2)*2048; pa1=base+data+(b-1)*2048
    hit = (pa0<0xB0400000 and pa1>0xB0000000) or (pa0<0xB2400000 and pa1>0xB1C00000)
    bad|=hit
    print('kernel run pa %#x-%#x %s'%(pa0,pa1,'IN DANGER ZONE' if hit else ''))
assert not bad and len(cl)*2048>=size
PY
rm -rf "$W"
