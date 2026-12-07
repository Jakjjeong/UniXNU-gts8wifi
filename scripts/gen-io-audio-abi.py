#!/usr/bin/env python3
"""Write io-audio-<build>.json, the class fixture of Gts8SpeakerDevice.cpp: the IOAudioFamily classes it derives from or uses, as a kernel
collection that keeps its symbols has them. Addresses, pointer-authentication diversities and instance sizes only; no Apple code.

    gen-io-audio-abi.py --kernelcache KC --sheng UniXNU-sheng --unixnu UniXNU --build BUILD

The collection reader is UniXNU-sheng's scripts/gen-board-abi.py. Run once per macOS build, on the host that has the kernelcache.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import sys

FAMILY = 'com.apple.iokit.IOAudioFamily'
SUBCLASSED = ('IOAudioDevice', 'IOAudioEngine')          # their vtables, slot for slot
USED = ('IOAudioStream', 'IOAudioLevelControl', 'IOAudioToggleControl')   # created and called: slots checked by diversity
# What the device calls besides virtual methods.
FUNCTIONS = ('__ZN19IOAudioLevelControl19createVolumeControlEiiiiijPKcjj', '__ZN20IOAudioToggleControl17createMuteControlEbjPKcjj')

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
for name in ('kernelcache', 'sheng', 'unixnu', 'build'):
    parser.add_argument('--' + name, required=True)
args = parser.parse_args()
spec = importlib.util.spec_from_file_location('board_abi', Path(args.sheng) / 'scripts/gen-board-abi.py')
board = importlib.util.module_from_spec(spec)
sys.argv = sys.argv[:1]
spec.loader.exec_module(board)
board.UNIXNU = Path(args.unixnu)
kc = board.Collection(Path(args.kernelcache))
symbols = kc.by_entry[FAMILY]
classes, bindings = {}, {}
for cls in SUBCLASSED + USED:
    _, slots = kc.vtable(FAMILY, cls)
    n = f'{len(cls)}{cls}'
    classes[cls] = {'instance_size': hex(kc.instance_size(FAMILY, cls))}
    if cls in SUBCLASSED:
        classes[cls]['slots'] = [[hex(t), hex(d)] for t, d in slots]
        bindings.update(kc.bindings(FAMILY, cls))
    else:
        classes[cls]['diversities'] = [hex(d) for _, d in slots]
for name in FUNCTIONS:
    bindings[name] = hex(symbols[name])
out = Path(__file__).resolve().with_name(f'io-audio-{args.build}.json')
out.write_text(json.dumps({'kernelcache_sha256': kc.sha256, 'collection_slide': '0x1f000000000', 'base_slots': kc.service_slots(),
                           'pure_target': hex(kc.pure()), 'classes': classes, 'bindings': bindings}, indent=1) + '\n')
print(out, {c: v['instance_size'] for c, v in classes.items()}, len(bindings), 'bindings')
