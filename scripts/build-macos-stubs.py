#!/usr/bin/env python3
"""Definitions the macOS stage-0 kernel needs that no selected component provides (CONFIG_XNU_EXTRA_LD_ARCHIVES).

macOS 27.3 (xnu-12377), gts8wifi stage 0 has no source storage, boot-process package or platform sleep code. The
profile's patches reference them; each definition here answers as absent:

  arm64_platform_sleep_hook        ArmCpu installs its PSCI sleep here when armcpu-sleep is on; a plain pointer (NULL).
  native_exit_trace                kern_exit.c's per-exit trace (sheng's BootProcess package); does nothing.
  gts8_deaths, gts8_exit_desc     the iPadOS boot progress's death records, read by the GPU report (Gts8GpuProbe.cpp); empty.
  native_gpu_dcvs, native_pmap_user_mappings, boot_log_export_put   the A730 driver's optional hooks: absent answers.
  native_keystore_probe            BootWatchdogPolicy.c (source storage) publishes the owned AppleKeyStore through it:
                                   the device package's KeyStoreProbe.cpp, built here with the AppleKeyStoreState class
                                   (NativeKeyStoreEvents, initialiser staged as on iPadOS). usermanagerd's boot task needs it.
(Stage 1: the source storage archive defines the owner root state, native_owner_root_accepted and _mount_device.)

Compiled with the kernel's own recipe (bsd_init.o's compile command), so the object matches the kernel's arm64e ABI.
"""
import json
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = r'''
#include <stdint.h>
typedef int gts8_boolean_t;
void (*arm64_platform_sleep_hook)(gts8_boolean_t boot_cpu);
void native_exit_trace(int pid, const char *name, int status) { (void)pid; (void)name; (void)status; }
/* The iPadOS boot progress (BootProgressCupid.c) records watched process deaths here; the GPU report (Gts8GpuProbe.cpp,
 * gts8-gpu-report) reads them. macOS has no such recorder: they stay empty. */
struct gts8_death { char name[16]; uint32_t exits, aborts, brks; int status; uint32_t ns; uint64_t code; uint32_t esr; uint64_t far, pc, lr; uint32_t besr; uint64_t bpc, blr; };
struct gts8_death gts8_deaths[3];
char gts8_exit_desc[3][120];
/* Optional hooks of the A730 driver (package/adreno, weak imports on iPadOS 17, where the arm64 link leaves them undefined; the
 * arm64e link does not): no GPU DCVS (level 0, heat safety), no pmap walk for user mappings of freed pages (none found), and no
 * boot log export of the render server's pieces (refused). */
volatile uint32_t native_gpu_dcvs[15];
unsigned int native_pmap_user_mappings(unsigned int pn, void **pmap, uint64_t *va, char *name) { (void)pn; (void)pmap; (void)va; (void)name; return 0; }
int boot_log_export_put(uint32_t generation, uint32_t total, uint32_t offset, const void *data, uint32_t size)
{ (void)generation; (void)total; (void)offset; (void)data; (void)size; return -1; }
'''
recipe = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json').read_text().strip().rstrip(','))
out = ROOT / 'build/gts8-macos-stubs'
out.mkdir(parents=True, exist_ok=True)
source = out / 'Gts8MacosStubs.c'
source.write_text(SOURCE)
obj = out / 'Gts8MacosStubs.o'
command, args, i = [], recipe['arguments'], 0
while i < len(args):
    value = args[i]
    if value == recipe['file']:
        command.append(str(source))
    elif value == '-o':
        command += ['-o', str(obj)]
        i += 1
    elif value in ('-MF', '-MJ'):
        i += 1
    elif value == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
        i += 1
    elif not value.startswith('-W') and value not in ('-MD', '-MP'):
        command.append(value)
    i += 1
subprocess.run(command, cwd=recipe['directory'], check=True)

# The AppleKeyStore stand-in (as build-gop-legacy-display.py does for iPadOS): KeyStoreProbe.cpp with the kernel's C++
# recipe, and the AppleKeyStoreState class with its module initialiser removed and globalised so the probe registers it.
record = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
                    .read_text().strip().rstrip(','))
keystore_sources = sorted(ROOT.glob('kits/*/KeyStoreProbe.cpp'))
if len(keystore_sources) != 1:
    raise SystemExit(f'expected one kits/*/KeyStoreProbe.cpp, found {keystore_sources}')
keystore_obj = out / 'KeyStoreProbe.o'
cxx, cargs, i, suppressions = [], record['arguments'], 0, []
while i < len(cargs):
    value = cargs[i]
    if value == record['file']:
        cxx.append(str(keystore_sources[0]))
    elif value == '-o':
        cxx += ['-o', str(keystore_obj)]
        i += 1
    elif value in ('-MF', '-MJ'):
        i += 1
    elif value == '-Xclang' and i + 1 < len(cargs) and cargs[i + 1].startswith('-W'):
        i += 1
    elif value.startswith('-Wno-'):
        suppressions.append(value)
    elif not value.startswith('-W') and value not in ('-MD', '-MP'):
        cxx.append(value)
    i += 1
cxx += ['-mgeneral-regs-only', '-I', str(record['directory']), '-I', str(ROOT / '.cache/xnu-work/osfmk')] + suppressions
subprocess.run(cxx, cwd=record['directory'], check=True)
subprocess.run(['python3', str(ROOT / 'scripts/build-arm-driver.py'), 'NativeKeyStoreEvents'], cwd=ROOT, check=True)
keystore_dir = ROOT / 'build/apple-key-store-state'
keystore_late = out / 'NativeKeyStoreEvents.late.o'
objcopy = shutil.which('llvm-objcopy')
if not objcopy:
    raise SystemExit('llvm-objcopy not found; the key store class needs its initialiser staged')
subprocess.run([objcopy, '--remove-section=__DATA,__mod_init_func',
                '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
                keystore_dir / 'NativeKeyStoreEvents.o', keystore_late], check=True)

archive = out / 'libGts8MacosStubs.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, obj, keystore_obj, keystore_late], check=True)
print(archive)
