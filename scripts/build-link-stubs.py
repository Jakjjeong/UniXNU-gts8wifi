#!/usr/bin/env python3
"""Definitions for weak_import hooks no selected component defines (CONFIG_XNU_EXTRA_LD_ARCHIVES).

The drivers test these hooks against NULL before calling them, but the static kernel link refuses to leave a
weak_import undefined, and an absolute-zero definition breaks the direct branch (out of range). Each hook is
therefore a real function whose answer takes the same path as the hook being absent:

  ml_static_mfree_prepare          RamBlock; only the macOS 27 profile's XNU patches define it. false = not
                                   prepared, so RamBlock keeps the seed pages.
  unixnu_armcpu_spi_mask_refuse    ShengUfs; not in this ArmCpu revision. kIOReturnUnsupported = UFS stays on
                                   completion polling (the interrupt enable is undone).
  native_keystore_probe            BootWatchdogPolicy.c; no owned AppleKeyStore (AppleKeyStoreState) on this board yet.
"""
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = r'''
#include <stdbool.h>
#include <stdint.h>
typedef int kern_return_t;
bool ml_static_mfree_prepare(uintptr_t address, uintptr_t size) { (void)address; (void)size; return false; }
kern_return_t unixnu_armcpu_spi_mask_refuse(uint32_t irq, bool masked) { (void)irq; (void)masked; return (kern_return_t)0xe00002c7; }
void native_keystore_probe(void) { }
'''
out = ROOT / 'build/link-stubs'
out.mkdir(parents=True, exist_ok=True)
source = out / 'LinkStubs.c'
source.write_text(SOURCE)
obj = out / 'LinkStubs.o'
subprocess.run(['xcrun', 'clang', '-target', 'arm64-apple-ios17.0', '-ffreestanding', '-fno-stack-protector',
                '-mkernel', '-Os', '-Wall', '-Werror', '-c', source, '-o', obj], check=True)
archive = out / 'libLinkStubs.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, obj], check=True)
print(archive)
