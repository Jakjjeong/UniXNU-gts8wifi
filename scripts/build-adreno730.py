#!/usr/bin/env python3
"""Adreno 730 bring-up archive for the Galaxy Tab S8: build/adreno740/libAdreno740.a (the name scripts/build-xnu-4k-baseline.sh
force-loads for CONFIG_XNU_NATIVE_ADRENO), after UniXNU-alioth's build-adreno650.py.

Objects: the ArmSmmu4K and AdrenoFirmware kits (selected components, so the tree has them under kits/); from UniXNU's
drivers/Adreno740 the GMU's SMMU context and memory and what they stand on (copied into package/adreno: GmuContext, GmuMemory,
Memory, Pool, Cpu, Vm, SmmuContext, SmmuMemory); package/adreno/Gts8Gmu.c (sheng's ShengGmu.c for the A730); the board probe
package/Gts8GpuProbe.cpp (gts8_gpu_probe, called from the touch start with gts8-gpu=<mode>); and Gts8GpuFirmware.c, generated
here from the tablet's own GMU image (GTS8_GPU_FIRMWARE, default ~/tabs8-fw/gpu; vendor firmware never enters Git)."""
import json
import os, re, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
c_recipe = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json').read_text().strip().rstrip(','))
osfmk_recipe = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/thread.o.json').read_text().strip().rstrip(','))
cxx_recipe = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
out = ROOT / 'build/adreno740'
out.mkdir(parents=True, exist_ok=True)
KITS = ROOT / 'kits'
# The board package: kits/<board kit> in the assembled tree, package/ in the device repository.
BOARD = next((p.parent for p in sorted(KITS.glob('*/Gts8GpuProbe.cpp'))), ROOT / 'package')
ADRENO = BOARD / 'adreno'
firmware_dir = Path(os.environ.get('GTS8_GPU_FIRMWARE', str(Path.home() / 'tabs8-fw/gpu')))
gmu_image = firmware_dir / 'gmu_gen70000.bin'
external = os.environ.get('GTS8_GPU_FIRMWARE_EXTERNAL') == '1'
if not external:
    if not gmu_image.is_file():
        sys.exit('missing ' + str(gmu_image) + ' (pull /vendor/firmware/gmu_gen70000.bin from the tablet; set GTS8_GPU_FIRMWARE)')
    sqe_image = firmware_dir / 'a730_sqe.fw'
    if not sqe_image.is_file():
        sys.exit('missing ' + str(sqe_image) + ' (pull /vendor/firmware/a730_sqe.fw from the tablet)')
fw_c = out / 'Gts8GpuFirmware.c'
def array(name, blob):
    rows = ',\n'.join(','.join('0x%02x' % b for b in blob[i:i + 24]) for i in range(0, len(blob), 24))
    return ('__attribute__((aligned(16))) const uint8_t %s[%d] = {\n%s\n};\nconst uint32_t %s_size = %d;\n'
            % (name, len(blob), rows, name, len(blob)))
if external:
    # GTS8_GPU_FIRMWARE_EXTERNAL=1 (a build away from the tablet's files): no embedded firmware; the probe takes it from the boot
    # payload's GPU addon (scripts/addon-add-firmware.py on the build host).
    fw_c.write_text('#include <stdint.h>\n' + ''.join('const uint8_t %s[1] = {0};\nconst uint32_t %s_size = 0;\n' % (n, n)
                    for n in ('gts8_gmu_firmware', 'gts8_sqe_firmware', 'gts8_zap_firmware')))
else:
    fw_c.write_text('/* Generated from the tablet\'s gmu_gen70000.bin and a730_sqe.fw by build-adreno730.py. Do not commit. */\n'
                    '#include <stdint.h>\n' + array('gts8_gmu_firmware', gmu_image.read_bytes()) + array('gts8_sqe_firmware', sqe_image.read_bytes())
                    + array('gts8_zap_firmware', (firmware_dir / 'a730_zap.elf').read_bytes()))

# ArmSmmu4K: the board's copy (package/ArmSmmu4K) with the SM8450 stream-match mask (ArmSmmu4KSmrMask).
SMMU = BOARD / 'ArmSmmu4K'
sources = sorted(SMMU.glob('ArmSmmu4K*.c'))
sources += [KITS / 'AdrenoFirmware' / (n + '.c') for n in ('AdrenoFirmware', 'AdrenoHfi', 'AdrenoHfiStartup', 'AdrenoHfiVotes')]
sources += [ADRENO / (n + '.cpp') for n in ('NativeAdrenoGmuContext', 'NativeAdrenoGmuMemory', 'NativeAdrenoMemory', 'NativeAdrenoPool', 'NativeAdrenoCpu',
                                            'NativeAdrenoVm', 'NativeAdrenoSmmuContext', 'NativeAdrenoSmmuMemory',
                                            'NativeAdrenoGpuContext', 'NativeAdrenoRing', 'NativeAdrenoCpInit', 'NativeAdrenoPreempt',
                                            'NativeAdrenoSubmit', 'NativeAdrenoTimer', 'NativeAdrenoUserClient', 'NativeAdrenoPublish',
                                            'NativeAdrenoIrq')]
sources += [KITS / 'AdrenoPM4' / 'AdrenoPM4.c']
sources += [ADRENO / 'Gts8ThreadPeek.c', ADRENO / 'Gts8Gmu.c', ADRENO / 'ShengGmuCommandDb.c', ADRENO / 'Gts8GmuVotes.c', BOARD / 'Gts8GpuProbe.cpp', fw_c]
missing = [str(s) for s in sources if not s.is_file()]
if missing:
    sys.exit('missing sources: ' + ', '.join(missing))

objects = []
for source in sources:
    recipe = osfmk_recipe if source.name == 'Gts8ThreadPeek.c' else c_recipe if source.suffix == '.c' else cxx_recipe
    obj = out / (source.stem + ('.kit.o' if source.suffix == '.c' else '.o'))
    command, i = [], 0
    args = recipe['arguments']
    while i < len(args):
        value = args[i]
        if value == recipe['file']:
            command.append(str(source))
        elif value == '-o':
            command += ['-o', str(obj)]
            i += 1
        elif value in ('-MF', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            command.append(value)
        i += 1
    command += ['-I', str(SMMU), '-I', str(KITS / 'AdrenoFirmware'), '-I', str(KITS / 'AdrenoPM4'), '-I', str(ADRENO), '-I', str(BOARD),
                '-I', str(ROOT / '.cache/xnu-work/osfmk'),
                '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-incompatible-sysroot', '-Wno-c99-designator',
                '-Wno-missing-field-initializers', '-Wno-missing-designated-field-initializers', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier']
    result = subprocess.run(command, cwd=recipe['directory'], capture_output=True, text=True)
    if result.returncode:
        sys.exit(str(source) + ':\n' + result.stderr[-3000:])
    objects.append(obj)
archive = out / 'libAdreno740.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)

# The staged AGXAccelerator (alioth build-adreno650.py): derives from the original IOAcceleratorES, which this kernel does not
# build, so its three base symbols are bound to the audited 21H461 addresses (scripts/data/ioaccelerator-base-abi.json, the
# same iPad7,1 kernelcache as ours), and its initializer is taken out of __mod_init_func so the probe runs it after IOGPUFamily.
plan = json.loads((ROOT / 'scripts/data/ioaccelerator-base-abi.json').read_text())
bindings = {
    '__ZN15IOAcceleratorESC2EPK11OSMetaClass': int(plan['protected_compatible_constructor_aliases'][0], 16),
    '__ZN15IOAcceleratorESD2Ev': int(plan['nondeleting_destructor'], 16),
    '__ZN15IOAcceleratorES10gMetaClassE': int(plan['metaclass'], 16),
}
compiler = cxx_recipe['arguments'][0]
accel_obj = out / 'NativeAdrenoAccelerator.o'
command, i = [], 0
args = cxx_recipe['arguments']
while i < len(args):
    value = args[i]
    if value == cxx_recipe['file']:
        command.append(str(ADRENO / 'NativeAdrenoAccelerator.cpp'))
    elif value == '-o':
        command += ['-o', str(accel_obj)]
        i += 1
    elif value in ('-MF', '-MJ'):
        i += 1
    elif value == '-Xclang' and args[i + 1].startswith('-W'):
        i += 1
    elif not value.startswith('-W') and value not in ('-MD', '-MP'):
        command.append(value)
    i += 1
command += ['-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(ADRENO), '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
            '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator', '-Wno-reorder-init-list',
            '-Wno-deprecated-enum-enum-conversion', '-Wno-overloaded-virtual', '-Wno-missing-designated-field-initializers']
result = subprocess.run(command, cwd=cxx_recipe['directory'], capture_output=True, text=True)
if result.returncode:
    sys.exit('NativeAdrenoAccelerator.cpp:\n' + result.stderr[-2500:])
asm = out / 'original-bindings.S'
asm.write_text(''.join('.globl %s\n.set %s, %#x\n' % (n, n, a) for n, a in sorted(bindings.items())))
bind_obj = out / 'original-bindings.o'
subprocess.run([compiler, '-c', '--target=arm64-apple-ios17.0', '-o', str(bind_obj), str(asm)], check=True)
late = out / 'NativeAdrenoAccelerator.late.o'
subprocess.run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                '--globalize-symbol=__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp', str(accel_obj), str(late)], check=True)
subprocess.run(['llvm-ar', 'rcs', str(archive), str(late), str(bind_obj)], check=True)
nm = subprocess.run(['xcrun', 'nm', '-gP', archive], capture_output=True, text=True, check=True).stdout.splitlines()
defined = {f.split()[0] for f in nm if len(f.split()) > 1 and f.split()[1] in 'TSDBC'}
undefined = {f.split()[0] for f in nm if len(f.split()) > 1 and f.split()[1] == 'U'}
gaps = sorted(s for s in undefined - defined if re.search(r'NativeAdreno|native_adreno|ArmSmmu4K|AdrenoHfi|AdrenoFirmware|ShengGmu|gts8_', s) and 'native_gop' not in s and s not in ('_gts8_deaths', '_gts8_exit_desc', '_gts8_panic_imem', '_gts8_panic_seconds'))
if gaps:
    sys.exit('symbols used but not built here: ' + ', '.join(gaps))
for need in ('_gts8_gpu_probe', '_NativeAdrenoGmuContextBringup', '_ShengGmuLoadAndStartHfi', '_gts8_gmu_firmware'):
    if need not in defined:
        sys.exit('missing definition ' + need)
print('PASS: %d A730 bring-up objects archived (%s)' % (len(objects), archive))
