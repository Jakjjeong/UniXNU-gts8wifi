#!/usr/bin/env python3
"""Galaxy Tab S8 Wi-Fi (gts8-wifi=<n>) for the macOS 27.3 kernel: build/gts8-wifi/libGts8Wifi.a, which the kernel link force-loads
(configs/gts8wifi_macos_defconfig).

  package/Gts8WifiProbe.cpp   SM8450 PCIe0 + QCA6490/WCN6855 bring-up: power, link, BAR0/MHI, the firmware download (kernel C++ flags)
  package/Gts8WifiPcie.h      the vendor PHY sequence and the SoC/chip register facts
  package/Gts8WifiFile.c      firmware from /private/var/db/gts8-wifi (kernel C flags)
  package/MhiBoot.c/.h        the MHI boot state machine (BHI + BHIe), from UniXNU-sheng

QcomRpmh.c (the RPMh request encoder) is linked once, from the USB host's objects (scripts/build-gop-legacy-display-27.py); the probe
only calls it. The flags are the kernel's own compile records (IOPlatformExpert.cpo for C++, bsd_init.o for C), as the display
builder replays them. No firmware is read or packed here.
"""
import hashlib
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/gts8-wifi'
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
         ('Gts8WifiProbe.cpp', 'Gts8WifiPcie.h', 'Gts8WifiFile.c', 'MhiBoot.c', 'MhiBoot.h', 'QcomRpmh.h', 'SmmuBypass.h')}
for name, paths in found.items():
    require(len(paths) == 1, f'Expected one device package with {name}, found {paths}')
board = found['Gts8WifiProbe.cpp'][0].parent
cxx, cc = record('iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'), record('bsd/DEVELOPMENT/bsd_init.o.json')
includes = ['-I', str(board), '-I', str(ROOT / '.cache/xnu-work/osfmk')]
strict = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
          '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-Wno-missing-designated-field-initializers',
          '-Wno-missing-field-initializers', '-Wno-deprecated-anon-enum-enum-conversion']
objects = []
for src in (found['MhiBoot.c'][0], found['Gts8WifiFile.c'][0]):
    obj = OUT / (src.stem + '.o')
    replay(cc, src, obj, includes, ['-Wall', '-Werror', '-Wno-unused-parameter'])
    objects.append(obj)
obj = OUT / 'Gts8WifiProbe.o'
replay(cxx, found['Gts8WifiProbe.cpp'][0], obj, includes + ['-mgeneral-regs-only'], strict)
objects.append(obj)

archive = OUT / 'libGts8Wifi.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={str(p[0].relative_to(ROOT)): sha(p[0]) for p in found.values()},
    archive_sha256=sha(archive), objects=[o.name for o in objects]), indent=2) + '\n')
print(f'Gts8Wifi: {len(objects)} objects from {board}')
print(archive)
