#!/usr/bin/env python3
"""Galaxy Tab S8 built-in speakers, step 1 (gts8-aud=<bits>) for the macOS 27.3 kernel: build/gts8-audio/libGts8Audio.a, which the
kernel link force-loads (configs/gts8wifi_macos_defconfig).

  package/Gts8Audio.cpp       the four CS35L45 amplifiers' IDs over QUP0 SE4 I2C, the ADSP state from SMEM, an opt-in LPASS read
  package/QcomSmem.c/.h       SMEM partitions and items, from UniXNU-sheng
  package/QcomSmp2p.c/.h      the SMP2P item layout, from UniXNU-sheng
  package/SmmuBypass.h        the apps SMMU pass-through for the QUP wrapper's stream
  package/Gts8Adsp.cpp/.h     the audio DSP boot and GLINK (gts8-aud bit 16), from UniXNU-sheng's AdspProbe.cpp
  package/Gts8AdspFirmware.c  adsp.mdt/.bNN read in place from the NON-HLOS partition (FatVolume.c), or a joined file through VFS
  package/FatVolume.c, QcomMdt.c, QcomQmp.c, QcomGlink.c (+ .h), QcomScm.h: from UniXNU-sheng

  package/Gts8AudioGraph.cpp  the primary TDM AudioReach graph (gts8-aud bit 32); Gts8AudioReach.c/.h and ShengGpr.c/.h encode its packets
  package/Gts8AmpTone.cpp     the speaker test (gts8-aud bit 128, audible); Gts8Cs35l45.c/.h the amplifiers' registers, limits and tone

QcomRpmh.c is linked once, from the USB host's objects (scripts/build-gop-legacy-display-27.py); only its header is used here.

The flags are the kernel's own compile records (IOPlatformExpert.cpo for C++, bsd_init.o for C), as the Wi-Fi builder replays them.
No firmware is read or packed here.
"""
import hashlib
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/gts8-audio'
OUT.mkdir(parents=True, exist_ok=True)
RECORDS = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'


def require(value, why):
    if not value:
        raise SystemExit(why)


def record(path):
    return json.loads((RECORDS / path).read_text().strip().rstrip(','))


def replay(rec, src, dst, extra, warnings):
    cmd, args, i = [], rec['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rec['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            cmd.append(value)
        i += 1
    subprocess.run(cmd + warnings + list(extra), cwd=rec['directory'], check=True)


# The device package is linked into the tree as kits/<kit> (board.toml [board] kit).
found = {name: sorted(ROOT.glob(f'kits/*/{name}')) for name in
         ('Gts8Audio.cpp', 'QcomSmem.c', 'QcomSmem.h', 'QcomSmp2p.c', 'QcomSmp2p.h', 'SmmuBypass.h', 'Gts8Adsp.cpp', 'Gts8Adsp.h',
          'Gts8AdspFirmware.c', 'FatVolume.c', 'FatVolume.h', 'QcomMdt.c', 'QcomMdt.h', 'QcomQmp.c', 'QcomQmp.h', 'QcomGlink.c',
          'QcomGlink.h', 'QcomScm.h', 'QcomRpmh.h', 'Gts8AudioGraph.cpp', 'Gts8AudioReach.c', 'Gts8AudioReach.h', 'ShengGpr.c',
          'ShengGpr.h', 'Gts8AmpTone.cpp', 'Gts8AmpTone.h', 'Gts8Cs35l45.c', 'Gts8Cs35l45.h')}
for name, paths in found.items():
    require(len(paths) == 1, f'Expected one device package with {name}, found {paths}')
board = found['Gts8Audio.cpp'][0].parent
cxx, cc = record('iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'), record('bsd/DEVELOPMENT/bsd_init.o.json')
includes = ['-I', str(board), '-I', str(ROOT / '.cache/xnu-work/osfmk')]
strict = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
          '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-Wno-missing-designated-field-initializers',
          '-Wno-missing-field-initializers', '-Wno-deprecated-anon-enum-enum-conversion']
objects = []
for src in (found[n][0] for n in ('QcomSmem.c', 'QcomSmp2p.c', 'Gts8AdspFirmware.c', 'FatVolume.c', 'QcomMdt.c', 'QcomQmp.c', 'QcomGlink.c',
                                  'Gts8AudioReach.c', 'ShengGpr.c', 'Gts8Cs35l45.c')):
    obj = OUT / (src.stem + '.o')
    replay(cc, src, obj, includes, ['-Wall', '-Werror', '-Wno-unused-parameter'])
    objects.append(obj)
obj = OUT / 'Gts8Audio.o'
replay(cxx, found['Gts8Audio.cpp'][0], obj, includes + ['-mgeneral-regs-only'], strict)
objects.append(obj)
obj = OUT / 'Gts8Adsp.o'
replay(cxx, found['Gts8Adsp.cpp'][0], obj, includes + ['-mgeneral-regs-only'], strict)
objects.append(obj)
obj = OUT / 'Gts8AudioGraph.o'
replay(cxx, found['Gts8AudioGraph.cpp'][0], obj, includes + ['-mgeneral-regs-only'], strict)
objects.append(obj)
obj = OUT / 'Gts8AmpTone.o'
replay(cxx, found['Gts8AmpTone.cpp'][0], obj, includes + ['-mgeneral-regs-only'], strict)
objects.append(obj)

archive = OUT / 'libGts8Audio.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={str(p[0].relative_to(ROOT)): sha(p[0]) for p in found.values()},
    archive_sha256=sha(archive), objects=[o.name for o in objects]), indent=2) + '\n')
print(f'Gts8Audio: {len(objects)} objects from {board}')
print(archive)
