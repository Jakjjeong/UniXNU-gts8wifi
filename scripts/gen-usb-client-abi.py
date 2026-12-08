#!/usr/bin/env python3
"""Write usb-client-<build>.json: the addresses of the few IOUSBHostFamily and IONetworkingFamily functions that Gts8Ethernet.cpp's USB
tethering calls directly, from a kernel collection that keeps its symbols. Addresses only; no Apple code.

    gen-usb-client-abi.py --kernelcache KC --sheng UniXNU-sheng --unixnu UniXNU --build BUILD
"""
import argparse
import importlib.util
import json
from pathlib import Path
import sys

USB, NET = 'com.apple.iokit.IOUSBHostFamily', 'com.apple.iokit.IONetworkingFamily'
# name in Gts8Ethernet.cpp: (bundle, class whose vtable must hold it, symbol)
WANTED = {
    'gts8_usb_configuration': (USB, 'IOUSBHostInterface', '__ZN18IOUSBHostInterface26getConfigurationDescriptorEv'),
    'gts8_usb_copy_pipe': (USB, 'IOUSBHostInterface', '__ZN18IOUSBHostInterface8copyPipeEh'),
    'gts8_usb_request': (USB, 'IOUSBHostInterface', '__ZN18IOUSBHostInterface13deviceRequestERN11StandardUSB13DeviceRequestEPvRjj'),
    'gts8_usb_select': (USB, 'IOUSBHostInterface', '__ZN18IOUSBHostInterface22selectAlternateSettingEh'),
    'gts8_usb_reset': (USB, 'IOUSBHostDevice', '__ZN15IOUSBHostDevice5resetEv'),
    'gts8_usb_io': (USB, 'IOUSBHostPipe', '__ZN13IOUSBHostPipe2ioEP18IOMemoryDescriptorjRjj'),
    'gts8_usb_abort': (USB, 'IOUSBHostPipe', '__ZN13IOUSBHostPipe5abortEjiP9IOService'),
    'gts8_usb_clear_stall': (USB, 'IOUSBHostPipe', '__ZN13IOUSBHostPipe10clearStallEb'),
    'gts8_net_input': (NET, 'IOEthernetInterface', 'inputPacketEP6__mbufjjPv'),   # whichever class of the family implements it
}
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
bindings, symbols = {}, {}
for name, (bundle, cls, symbol) in WANTED.items():
    targets = {t for t, _ in kc.vtable(bundle, cls)[1]}
    found = [(n, v) for n, v in kc.by_entry[bundle].items() if n.endswith(symbol) and v in targets]
    if len(found) != 1:
        raise SystemExit(f'{name}: {found} in the vtable of {cls}')
    symbols[name], bindings[name] = found[0][0], hex(found[0][1])
out = Path(__file__).resolve().with_name(f'usb-client-{args.build}.json')
out.write_text(json.dumps({'kernelcache_sha256': kc.sha256, 'collection_slide': '0x1f000000000', 'symbols': symbols, 'bindings': bindings}, indent=1) + '\n')
print(out.read_text())
