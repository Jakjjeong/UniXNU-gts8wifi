#!/usr/bin/env python3
"""Definitions the macOS stage-0 kernel needs that no selected component provides (CONFIG_XNU_EXTRA_LD_ARCHIVES).

macOS 27.3 (xnu-12377), gts8wifi stage 0 has no source storage, boot-process package or platform sleep code. The
profile's patches reference them; each definition here answers as absent:

  arm64_platform_sleep_hook        ArmCpu installs its PSCI sleep here when armcpu-sleep is on; a plain pointer (NULL).
  native_exit_trace                kern_exit.c's per-exit trace (sheng's BootProcess package); does nothing.
  native_keystore_probe            BootWatchdogPolicy.c (source storage) publishes the owned AppleKeyStore through it;
                                   the display archive's KeyStoreProbe.cpp is not built for macOS yet: nothing published.
(Stage 1: the source storage archive defines the owner root state, native_owner_root_accepted and _mount_device.)

Compiled with the kernel's own recipe (bsd_init.o's compile command), so the object matches the kernel's arm64e ABI.
"""
import json
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = r'''
#include <stdint.h>
typedef int gts8_boolean_t;
void (*arm64_platform_sleep_hook)(gts8_boolean_t boot_cpu);
void native_exit_trace(int pid, const char *name, int status) { (void)pid; (void)name; (void)status; }
void native_keystore_probe(void) { }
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
archive = out / 'libGts8MacosStubs.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, obj], check=True)
print(archive)
