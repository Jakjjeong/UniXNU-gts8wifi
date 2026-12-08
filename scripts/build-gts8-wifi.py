#!/usr/bin/env python3
"""Galaxy Tab S8 Wi-Fi (gts8-wifi=<n>) for the macOS 27.3 kernel: build/gts8-wifi/libGts8Wifi.a, which the kernel link force-loads
(configs/gts8wifi_macos_defconfig).

  package/Gts8WifiProbe.cpp   SM8450 PCIe0 + QCA6490/WCN6855 bring-up: power, link, BAR0/MHI, the firmware download (kernel C++ flags)
  package/Gts8WifiPcie.h      the vendor PHY sequence and the SoC/chip register facts
  package/Gts8WifiFile.c      firmware from /private/var/db/gts8-wifi (kernel C flags)
  package/MhiBoot.c/.h        the MHI boot state machine (BHI + BHIe), from UniXNU-sheng
  package/Gts8WifiStack.cpp   gts8-wifi=5: the board's side of the driver module
  drivers/Ath11kWifi          turns UniXNU's Ath12kWifi module (cloned at MODULE_COMMIT) into one with Linux's ath11k; built in .cache/ath11k-wifi.
                              Its sources (Linux, the module's other pinned inputs) are fetched, never part of this repository.

QcomRpmh.c (the RPMh request encoder) is linked once, from the USB host's objects (scripts/build-gop-legacy-display-27.py); the probe
only calls it. The flags are the kernel's own compile records (IOPlatformExpert.cpo for C++, bsd_init.o for C), as the display
builder replays them. No firmware is read or packed here.
"""
import hashlib
import json
import os
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess
import sys

from kernel_target import TRIPLE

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
         ('Gts8WifiProbe.cpp', 'Gts8WifiPcie.h', 'Gts8WifiFile.c', 'MhiBoot.c', 'MhiBoot.h', 'QcomRpmh.h', 'SmmuBypass.h', 'Gts8WifiStack.cpp')}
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


# ---- the driver module ----
MODULE_URL, MODULE_COMMIT = 'https://github.com/UniXNU/Ath12kWifi.git', '61c3fac122ccfdc54c4adc70eae93c545918928c'
module = ROOT / '.cache/ath11k-wifi'


def git(*arguments):
    subprocess.run(['git', *map(str, arguments)], check=True)


if not (module / '.git').exists():
    git('clone', '-q', MODULE_URL, module)
git('-C', module, 'checkout', '-q', MODULE_COMMIT)
# The module names FreeBSD's headers by a branch that has moved on: the locked commit itself is fetched.
lock = json.loads((module / 'tools/source-lock.json').read_text())
for name in ('linux', 'freebsd'):
    source, directory = lock[name], module / 'deps' / name
    if not directory.exists():
        directory.mkdir(parents=True)
        git('-C', directory, 'init', '-q')
        git('-C', directory, 'remote', 'add', 'origin', source['url'])
        git('-C', directory, 'config', 'remote.origin.promisor', 'true')
        git('-C', directory, 'config', 'remote.origin.partialclonefilter', 'blob:none')
        git('-C', directory, 'sparse-checkout', 'set', '--no-cone', '--skip-checks', *source['paths'])
        git('-C', directory, 'fetch', '-q', '--depth', '1', '--filter=blob:none', 'origin', source['commit'])
        git('-C', directory, 'checkout', '-q', source['commit'])
subprocess.run(['bash', module / 'tools/fetch-sources.sh'], check=True)
subprocess.run(['bash', module / 'tools/prepare.sh'], check=True, stdout=subprocess.DEVNULL)
overlay = next((d for d in (board / 'drivers/Ath11kWifi', board.parent / 'drivers/Ath11kWifi', Path(os.environ.get('UNIXNU_DEVICE', '/nonexistent')) / 'drivers/Ath11kWifi',
                            board.resolve().parent / 'drivers/Ath11kWifi') if (d / 'setup.py').exists()), None)
require(overlay, f'drivers/Ath11kWifi not found near {board}')
subprocess.run([sys.executable, overlay / 'setup.py', module, '--prepare'], check=True)
clang = subprocess.check_output(['xcrun', '-f', 'clang'], text=True).strip()
resource = subprocess.check_output([clang, '-print-resource-dir'], text=True).strip() + '/include'
flags = ['-target', TRIPLE, '-mkernel', '-O2', '-g0', '-ffreestanding', '-fno-builtin', '-fno-common', '-fno-strict-aliasing', '-fwrapv',
         '-fno-stack-protector', '-Wno-incompatible-pointer-types', '-Wno-error', '-fno-delete-null-pointer-checks', '-mgeneral-regs-only',
         '-momit-leaf-frame-pointer', '-std=gnu11', '-w', '-DCONFIG_ATH11K_DEBUG', '-DCONFIG_CFG80211=1', '-DCONFIG_MAC80211=1',
         '-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0', '-DCONFIG_MAC80211_RC_DEFAULT=""', '-nostdinc', '-isystem', module / 'shim/libc', '-isystem', resource,
         '-include', 'lx_pci.h', '-include', 'lx_ath11k.h', '-I', module / 'shim11', '-I', module / 'shim/include', '-I', module / 'include',
         '-I', module / 'out/pinned', '-I', module / 'src', '-I', module / 'out']
trees = {'ath11k': 'ath11k-src', 'mhi': 'mhi-src', 'qmi': 'os-src', 'mac80211': 'mac80211', 'cfg80211': 'cfg80211', 'generated': '', 'crypto': 'crypto'}
raw, renamed = OUT / 'driver-raw', OUT / 'driver'
raw.mkdir(exist_ok=True)
renamed.mkdir(exist_ok=True)


def tree(*names):
    return [item for name in names for item in ('-I', module / 'out' / name)]


jobs = []
for line in (module / 'tools/sources-ath11k.txt').read_text().splitlines():
    line = line.strip()
    if not line or line.startswith('#'):
        continue
    kind, _, name = line.partition(':') if ':' in line else ('', '', line)
    source = module / 'out' / trees[kind] / name if kind else module / name
    crypto = ['-I', module / 'shim/crypto', *tree('crypto')]
    if name == 'src/nw_fils.c':
        extra = tree('mac80211')
    elif name == 'src/nw_crypto_mac80211.c':
        extra = crypto + tree('mac80211')
    elif name.startswith('src/nw_cfg80211_') or kind == 'generated':
        extra = tree('cfg80211')
    elif kind == 'crypto':
        extra = crypto + (['-Daes_siv_encrypt=nw_aes_siv_encrypt', '-Daes_siv_decrypt=nw_aes_siv_decrypt'] if name == 'aes-siv.c' else [])
    else:
        extra = tree(trees[kind]) if kind else tree('ath11k-src') if name.startswith('src') else []
    jobs.append((source, (kind + '_' if kind else '') + source.stem + '.o', extra))


def build(job):
    result = subprocess.run([clang, '-c', *map(str, job[2]), *map(str, flags), str(job[0]), '-o', str(raw / job[1])], capture_output=True, text=True)
    require(not result.returncode, f'{job[0]}:\n{result.stderr[:6000]}')


with ThreadPoolExecutor(8) as pool:
    list(pool.map(build, jobs))
# Linux's function names are common in a kernel: every global of the module gets the prefix nwk, except the calls the board uses.
keep = {'_nw_control_begin', '_nw_control_put', '_nw_control_decode'}
llvm = Path(subprocess.check_output(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
names = set()
for _, name, _ in jobs:
    for line in subprocess.check_output([llvm / 'llvm-nm', '-g', '--defined-only', raw / name], text=True).splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] not in keep and not parts[2].startswith('_nw_wifi_'):
            names.add(parts[2])
(OUT / 'driver-names.txt').write_text(''.join(f'{n} _nwk{n}\n' for n in sorted(names)))
for _, name, _ in jobs:
    subprocess.run([llvm / 'llvm-objcopy', f'--redefine-syms={OUT / "driver-names.txt"}', raw / name, renamed / name], check=True)
    objects.append(renamed / name)
obj = OUT / 'Gts8WifiStack.o'
replay(cxx, found['Gts8WifiStack.cpp'][0], obj, includes + ['-I', str(module / 'include'), '-mgeneral-regs-only'], strict)
objects.append(obj)
print(f'Gts8Wifi driver: {len(jobs)} objects from {MODULE_COMMIT[:7]}, {len(names)} names prefixed')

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
