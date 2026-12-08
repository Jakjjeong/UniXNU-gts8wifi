#!/usr/bin/env python3
"""Bind the owned GOP backend to the original IOMobileFramebufferLegacy of the macOS 27.3 (26C5035r) collection, for gts8wifi.

UniXNU-sheng's scripts/build-gop-legacy-display-27.py trimmed to the display path. The class ABI (vtable targets and diversities,
instance size, field offsets, original bindings) comes from the reviewed fixture legacy-display-26C5035r.json (copied from
UniXNU-sheng). The kernel is arm64e: every vtable entry of the owned subclass must carry the diversity the original callers
authenticate with, so every original slot is declared under a name whose discriminator is that slot's diversity. Original code is
bound at its fileset address plus the collection slide; no original instruction or vtable is changed. The archive holds:

  drivers/GopFramebuffer/NativeLegacyDisplay.cpp           the owned backend (this repository's gts8 copy)
  drivers/GopFramebuffer/NativeGOPPresenter.cpp            the owned presenter
  package/LegacyDisplayProbe27.cpp                         the board half (hooks and the two entries), kits/<kit>/ in the tree
  build/native-legacy-display/LegacyDisplaySupport27.cpp   generated support (default surface, absent boot progress)
  package/Gts8Ethernet.cpp                                 en0 (IOEthernetController, net-ether-26C5035r.json), ethernet=1
  drivers/ShengHidInput/NativeHidInput.cpp                 the touch screen's HID device (hid-device-26C5035r.json)
  package/Gts8TouchProbe.cpp, package/HidInputProbe27.cpp the touch controller and the HID start
  package/Gts8BluetoothProbe.cpp, package/Gts8QbtBoot.c    Bluetooth (bluetooth=1) over UniXNU/QcaBluetooth (qbt_core, qbt_geni, btqca,
                                                           and qbt_tty: /dev/cu.BLTH for macOS's bluetoothd)
  package/Gts8UsbHost.cpp, package/QcomRpmh.c             USB-C host (gts8-usb=1): AppleUSBXHCI subclass (usb-xhci-26C5035r.json), the
                                                           MAX77705's VBUS boost, the DWC3 and its USB 2 PHY
  package/Gts8Backlight.cpp, Gts8BacklightSysctl.c       panel brightness (gts8-bl): DCS 0x51 over DSI, the AppleARMBacklight service
                                                           for CoreBrightness, sysctl kern.gts8_bright
  package/Gts8Keys.cpp                                     volume and power keys (gts8-keys) over SPMI, into NativeHidInput's buttons device

sheng's keyboard, USB device mode, Wi-Fi, sheng's Bluetooth, video, audio DSP, battery, backlight, GPU power and AES objects are
not built. The key store (KeyStoreProbe.cpp, NativeKeyStoreEvents) stays in scripts/build-macos-stubs.py, whose KeyStoreProbe.cpp
also defines boot_progress_ext. The iPadOS 17 build keeps scripts/build-gop-legacy-display.py and package/LegacyDisplayProbe.cpp.
"""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from kernel_target import ARCH, IOS_VERSION, TRIPLE
# The OS profile's build selects the class fixtures: the reviewed iPadOS 27 ones, or the macOS 27.3 ones that
# gen-board-abi.py writes from the symbols of the macOS collection.
BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
MACOS = os.environ.get('UNIXNU_XNU_TARGET') == 'macosx'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or (BUILD, MACOS) != ('26C5035r', True):
    raise SystemExit('This gts8wifi Legacy display builder supports arm64e macOS 27.3 (26C5035r) only.')
ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
ABI_PATH = Path(__file__).resolve().with_name(f'legacy-display-{BUILD}.json')
abi = json.loads(ABI_PATH.read_text())
# IOService's vtable length in this kernel and the pure-virtual target of the collection: fixed for iPadOS 27, recorded
# in the fixture for macOS.
BASE = abi.get('base_slots', 168)
slide = int(abi['collection_slide'], 16)
# Original targets are fixed collection addresses. XnuPrelink recomputes the
# BTI/B adapter displacement after placing native text; no prior build is needed.
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
D, R, N = abi['display'], abi['request'], abi.get('notify', {})


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with the fixed key, modulo 0xffff, plus one."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)
    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


# Prototypes of the original slots the owned backend overrides or calls; every other slot is an opaque dispatch target.
PROTOTYPES = {
    'isMainDisplay': 'bool isMainDisplay()', 'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
    'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
    'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)', 'startHardware': 'bool startHardware()',
    'kickSwapQueue': 'void kickSwapQueue()', 'completeCurrentSwap': 'void completeCurrentSwap()',
    'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
    'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
    'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
    'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
    # Slot 366: swap_wait_gated calls it (this only, result logged) after a swap waited 5 s, then cancels its own queue (slot 367).
    'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
    # Slot 316 initializes optional family state and returns void; x0 is not an IOSurface result.
    'create_default_fb_surface': 'void create_default_fb_surface()'}
# A macOS fixture carries its own prototypes (the reference labels plus the family hooks it implements).
PROTOTYPES = abi.get('prototypes', PROTOTYPES)
by_slot = {slot: name for name, slot in abi['methods'].items()}
PURE_TARGET = int(abi['pure_target'], 16) if 'pure_target' in abi else slots[214][0]
pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
renames = []
for base, (name, suffix) in abi['names'].items():
    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
# The macOS family's swap request and notification fields (gen-board-abi.py); the iPadOS header has none of them.
MACOS_CONSTANTS = ('#define NATIVE_LEGACY_MACOS 1\n'
    f"static constexpr unsigned kLegacyCurrentSwap={D['current']};\n"
    f"static constexpr unsigned kRequestDropReasons={R.get('drop_reasons', 0)},kRequestSwapInfoA={R.get('swap_info_a', 0)},kRequestSwapInfoB={R.get('swap_info_b', 0)};\n"
    f"static constexpr unsigned kLegacySwapInfoTime={D.get('swap_info_time', 0)},kLegacySwapInfoHeld={D.get('swap_info_held', 0)};\n"
    f"static constexpr unsigned kNotifyAsyncReference={N.get('async_reference', 0)},kNotifyMask={N.get('mask', 0)},kNotifyLastTime={N.get('last_time', 0)};\n"
    ) if MACOS else ''
header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original iPadOS 27 (24A446) class, generated from {ABI_PATH.name}. Each original slot is declared
// under a name whose pointer-authentication discriminator is the original slot's diversity (the names below), so original
// callers authenticate the owned subclass's entries. Only qualified base prototypes may be called from source.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
{MACOS_CONSTANTS}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  // Transfer the factory reference to the family; its stop path releases this field.
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 // Tail queue: head {D['head']}, tail pointer {D['tail']}, each request's next {R['next']} and previous-link {R['prev']}; the head moves
 // to the current-swap slot {D['current']} for the original completion body.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(BASE, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')



def macho(data):
    """Load commands, segments and sections of an arm64e relocatable object."""
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
image = macho(raw)
st = next(p for c, p, _ in image['commands'] if c == 2)
sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for i in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
    symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
entries = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                # extern, 8 bytes, ARM64_RELOC_AUTHENTICATED_POINTER
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', raw, sec['fileoff'] + offset)[0]
                    entries[sec['va'] + offset] = (symbols[bits & 0xffffff][0], word)
compiled = [entries.get(vtable + 16 + i * 8) for i in range(len(slots))]
require(all(compiled) and vtable + 16 + len(slots) * 8 not in entries, f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
family = range(*(int(x, 16) for x in abi['family_text'])) if 'family_text' in abi else range(0xfffffe000a27c000, 0xfffffe000a29a000)
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < BASE and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

asm = OUT / 'original-bindings.S'
# Absolute symbols get no fixup: a pointer to one is neither signed nor moved. Every original function is therefore reached through
# an owned stub in kernel text (the vtable signs and moves it like any native code), whose branch lands on the original. Data
# symbols are reached through GOT entries, which keep their absolute value.
DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    target = f'{va:#x}'
    if name in DATA:
        # Reached through GOT entries: plain pointers that the emitter does not move.
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        # The absolute target lives in the other object, so the branch stays a relocation the linker resolves.
        addresses += f'.globl {name}.original\n.set {name}.original, {target}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
asm.write_text(text)
(OUT / 'original-addresses.S').write_text(addresses)
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-addresses.S', '-o', OUT / 'original-addresses.o'])
llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
late = OUT / 'NativeLegacyDisplay.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

# The board probe and the owned support code, compiled with the kernel's own C++ flags.
r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
# The device package is linked into the tree as kits/<kit> (board.toml [board] kit).
probes = sorted(ROOT.glob('kits/*/LegacyDisplayProbe27.cpp'))
require(len(probes) == 1, f'Expected one device package with LegacyDisplayProbe27.cpp, found {probes}')
source = probes[0]


def compile_cpp(src, dst, extra=()):
    cmd, args, i = [], r['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == r['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-I', str(ROOT / '.cache/xnu-work/osfmk'), *extra]
    run(cmd, cwd=r['directory'])


compile_cpp(source, OUT / 'LegacyDisplayProbe27.o')
support = OUT / 'LegacyDisplaySupport27.cpp'
support.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-gop-legacy-display-27.py (gts8wifi). The 26C5035r IOSurface has no allocation-size getter: bound the copy by the
// surface's memory descriptor instead. No boot progress animation runs on this macOS build: the scanout is always free and no pulse
// anchors to the framebuffer. boot_progress_ext is defined by KeyStoreProbe.cpp (scripts/build-macos-stubs.py).
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("gts8-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("gts8-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
extern "C" int boot_progress_prepare_scanout(void) {return 1;}
extern "C" void boot_progress_cancel_scanout(void) {}
extern "C" void boot_progress_stage(const char *) {}
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}
// Touch on macOS: the iPadOS link stubs' HID counters (read by the touch diagnostic) and no USB console. The hardware buttons'
// native_buttons_set_sink is package/Gts8Keys.cpp's.
extern "C" {volatile unsigned gts8_hid_obs_count[8];volatile int gts8_hid_obs_last[8];}
extern "C" size_t qcom_usb_debug_write(const void *,size_t size) {return size;}
''')
compile_cpp(support, OUT / 'LegacyDisplaySupport27.o')
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop = ROOT / 'build/native-gop-presenter'
gop_late = gop / 'NativeGOPPresenter.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp',
     gop / 'NativeGOPPresenter.o', gop_late])
def object_symbols(data):
    commands = macho(data)['commands']
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    """[(symbol, signed word)] of the first count entries of vtable name (authenticated pointer relocations)."""
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0],
                                                       struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)]


# en0 (sheng's ETH section): the board's Ethernet controller (Gts8Ethernet.cpp), an IOEthernetController of the original
# IONetworkingFamily compiled with the macOS SDK's public family headers (after the kernel's own, so only IOKit/network comes from
# there). Its vtable must be the collection's slot for slot (net-ether-<build>.json, copied from UniXNU-sheng): every entry signed
# with the original diversity, every inherited entry bound to the original target, every family import bound to the collection's
# symbol. It gives IOTimeSyncFamily the MAC that clocksyncd's clock identifier needs.
ETH_OUT = OUT / 'ethernet'
ETH_OUT.mkdir(parents=True, exist_ok=True)
eth_abi_path = Path(__file__).resolve().with_name(f'net-ether-{BUILD}.json')
eth_abi = json.loads(eth_abi_path.read_text())
require(eth_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'Ethernet fixture of the same collection')
eth_sources = sorted(ROOT.glob('kits/*/Gts8Ethernet.cpp'))
require(len(eth_sources) == 1, f'Expected one device package with Gts8Ethernet.cpp, found {eth_sources}')
eth_source = eth_sources[0]
macsdk = run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()
# The SDK declares IONetworkController's reserved slots 2-5 unused; the shipped family uses them (outputStart,
# setInputPacketPollingEnable, pollInputPackets, networkInterfaceNotification). Apple's published IONetworkingFamily headers
# declare them under __PRIVATE_SPI__, so those headers, as IOKit/network, come first.
ionet = ROOT / '.cache/IONetworkingFamily-188'
if not (ionet / 'IONetworkController.h').is_file():
    subprocess.run(['git', 'clone', '-q', '--depth', '1', '--branch', 'IONetworkingFamily-188',
                    'https://github.com/apple-oss-distributions/IONetworkingFamily.git', str(ionet)], check=True)
ionet_include = ETH_OUT / 'include/IOKit'
ionet_include.mkdir(parents=True, exist_ok=True)
if not (ionet_include / 'network').exists():
    (ionet_include / 'network').symlink_to(ionet)
# The family's instance sizes as the collection has them: the source asserts the SDK headers give the same.
compile_cpp(eth_source, ETH_OUT / 'Gts8Ethernet.o',
            ('-I', str(ETH_OUT / 'include'), '-idirafter', f'{macsdk}/System/Library/Frameworks/Kernel.framework/Headers',
             f'-DGTS8_ETHERNET_CONTROLLER_SIZE={eth_abi["instance_size"]}',
             f'-DGTS8_ETHERNET_INTERFACE_SIZE={eth_abi["interface_instance_size"]}'))
eth_raw = (ETH_OUT / 'Gts8Ethernet.o').read_bytes()
eth_found = object_symbols(eth_raw)
eth_pure = int(eth_abi['pure_target'], 16)
eth_bindings = {n: int(v, 16) + slide for n, v in eth_abi['bindings'].items()}
eth_family = tuple(f'{len(c)}{c}' for c in ('IONetworkController', 'IOEthernetController', 'IONetworkMedium', 'IONetworkInterface',
                                           'IOEthernetInterface', 'IOOutputQueue'))
eth_used = {n for n, _, k in eth_found if k == 1 and any(c in n for c in eth_family)}


def family_vtable(cls, base, family_slots):
    """Check the vtable of cls, a subclass of the family's class base, against base's slots in the collection."""
    vt = f'__ZTV{len(cls)}{cls}'
    own = (f'__ZN{len(cls)}{cls}', f'__ZNK{len(cls)}{cls}')
    entries = object_vtable(eth_raw, eth_found, vt, len(family_slots) + 1)
    require(all(entries[:len(family_slots)]) and not entries[len(family_slots)], f'{vt}: exactly the {len(family_slots)} {base} entries')
    override_slot = {}
    for i, (name, word) in enumerate(entries[:len(family_slots)]):
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == family_slots[i][1],
                f'{vt} slot {i} ({name}) signed with the original diversity {family_slots[i][1]:#x}')
        if name.startswith(own):
            override_slot[name[len(own[0]) if name.startswith(own[0]) else len(own[1]):]] = i
        elif any(c in name for c in eth_family):
            require(family_slots[i][0] != eth_pure, f'{vt} slot {i}: the abstract original slot is implemented')
            require(eth_bindings.setdefault(name, family_slots[i][0] + slide) == family_slots[i][0] + slide,
                    f'{vt} slot {i} ({name}) is the original entry')
        else:
            # The kernel's own classes (OSObject, IOService): the kernel defines these, the link resolves them.
            require(i < BASE, f'{vt} slot {i} ({name}) is a kernel method within the IOService slots')
    for name in sorted(eth_used - set(eth_bindings)):
        # A qualified call of a base method the family class does not override itself (IOEthernetController::start is
        # IONetworkController's): the original entry of the slot this class overrides with the same method.
        tail = next((name[len(q):] for q in (f'__ZN{len(base)}{base}', f'__ZNK{len(base)}{base}') if name.startswith(q)), None)
        if tail in override_slot:
            eth_bindings[name] = family_slots[override_slot[tail]][0] + slide
    eth_used.update(e[0] for e in entries[:len(family_slots)] if not e[0].startswith(own) and any(c in e[0] for c in eth_family))
    return vt


eth_slots = [(int(t, 16), int(d, 16)) for t, d in eth_abi['slots']]
eth_vt = family_vtable('Gts8Ethernet', 'IOEthernetController', eth_slots)
# Wi-Fi's interface (gts8-wifi=5)
family_vtable('ShengWifiInterface', 'IOEthernetInterface', [(int(t, 16), int(d, 16)) for t, d in eth_abi['interface_slots']])
missing = sorted(eth_used - set(eth_bindings))
require(not missing, 'Ethernet imports bound to the collection: ' + ', '.join(missing))
eth_text, eth_addresses = '.text\n.p2align 2\n', ''
for name in sorted(eth_used):
    va = eth_bindings[name]
    if name.endswith('10gMetaClassE') or name.startswith('__ZTV'):
        eth_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        eth_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        eth_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
# USB tethering (Gts8Rndis.h): a few methods of IOUSBHostFamily and the interface's inputPacket, called by address.
usb_client = json.loads(Path(__file__).resolve().with_name(f'usb-client-{BUILD}.json').read_text())
require(usb_client['kernelcache_sha256'] == abi['kernelcache_sha256'], 'USB client fixture of the same collection')
for name, va in usb_client['bindings'].items():
    eth_addresses += f'.globl _{name}.original\n.set _{name}.original, {int(va, 16) + int(usb_client["collection_slide"], 16):#x}\n'
    eth_text += f'.globl _{name}\n_{name}:\n bti c\n b _{name}.original\n'
(ETH_OUT / 'eth-bindings.S').write_text(eth_text)
(ETH_OUT / 'eth-addresses.S').write_text(eth_addresses)
for stem in ('eth-bindings', 'eth-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', ETH_OUT / (stem + '.S'), '-o', ETH_OUT / (stem + '.o')])
eth_late = ETH_OUT / 'Gts8Ethernet.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_Gts8Ethernet.cpp',
     ETH_OUT / 'Gts8Ethernet.o', eth_late])
eth_objects = [eth_late, ETH_OUT / 'eth-bindings.o', ETH_OUT / 'eth-addresses.o']
print(f'Ethernet: {len(eth_used)} original bindings, {eth_vt} matches the original {len(eth_slots)} diversities')

# Touch (sheng's HID section, with this board's touch probe): NativeHidInput (drivers/ShengHidInput, this repository's copy) compiled
# against the public IOHIDFamily headers of the profile's pin (-DNATIVE_HID_SOURCE_API=1, as build-sheng-source-drivers.py does), so
# every IOHIDDevice virtual keeps its real name and pointer-authentication discriminator, and linked against the original IOHIDDevice
# of this collection (hid-device-<build>.json, copied from UniXNU-sheng): every vtable entry signed with the original diversity, every
# IOHIDDevice method the class does not override bound to the original entry of its slot. The touch controller (Gts8TouchProbe.cpp,
# -DGTS8_TOUCH_MACOS=1: no panic-twrp, no GPU start) and the macOS HID start (HidInputProbe27.cpp) with the kernel's C++ flags.
HID_OUT = OUT / 'hid'
HID_OUT.mkdir(exist_ok=True)
HID_PIN = ('IOHIDFamily-2238.120.5', 'e31e90a24c27ad6cbe981650d12a1a4124065b03')
hid_source_tree = ROOT / 'refer/IOHIDFamily'
if not (hid_source_tree / 'IOHIDFamily/IOHIDDevice.h').is_file():
    hid_source_tree = ROOT / f'.cache/{HID_PIN[0]}'
    if not (hid_source_tree / 'IOHIDFamily/IOHIDDevice.h').is_file():
        subprocess.run(['git', 'clone', '-q', '--depth', '1', '--branch', HID_PIN[0],
                        'https://github.com/apple-oss-distributions/IOHIDFamily.git', str(hid_source_tree)], check=True)
head = subprocess.run(['git', '-C', str(hid_source_tree), 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
require(head == HID_PIN[1], f'IOHIDFamily source {hid_source_tree} is {head}, not the profile pin {HID_PIN[1]}')
hid_include = HID_OUT / 'include'
for source_dir, relative in ((hid_source_tree / 'IOHIDFamily', 'IOKit/hid'), (hid_source_tree / 'IOHIDSystem/IOKit/hidsystem', 'IOKit/hidsystem')):
    destination = hid_include / relative
    destination.mkdir(parents=True, exist_ok=True)
    for path in sorted(source_dir.glob('*.h')):
        (destination / path.name).write_bytes(path.read_bytes())
macsdk_hid = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip())
(hid_include / 'TargetConditionals.h').write_bytes((macsdk_hid / 'usr/include/TargetConditionals.h').read_bytes())
# The device repository's drivers/ShengHidInput (not a selected component: its own build is the iPadOS 17 binary-ABI one): beside the
# package that the tree links as kits/<kit>, or UNIXNU_DEVICE.
_device_roots = [Path(os.environ['UNIXNU_DEVICE'])] if os.environ.get('UNIXNU_DEVICE') else []
_device_roots += [s.resolve().parent.parent for s in sorted(ROOT.glob('kits/*/HidInputProbe27.cpp'))]
hid_device_source = next((d / 'drivers/ShengHidInput/NativeHidInput.cpp' for d in _device_roots
                          if (d / 'drivers/ShengHidInput/NativeHidInput.cpp').is_file()), None)
require(hid_device_source, f'drivers/ShengHidInput/NativeHidInput.cpp not found in {_device_roots}')
hid_cmd, hid_args, i = [r['arguments'][0], '-I', str(hid_include), '-idirafter',
                        str(macsdk_hid / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers')], r['arguments'], 1
while i < len(hid_args):
    value = hid_args[i]
    if value == r['file']:
        hid_cmd.append(str(hid_device_source))
    elif value == '-o':
        hid_cmd += ['-o', str(HID_OUT / 'NativeHidInput.o')]
        i += 1
    elif value in ('-MF', '-MT', '-MQ', '-MJ'):
        i += 1
    elif value in ('-MD', '-MMD', '-MP'):
        pass
    elif value == '-Xclang' and hid_args[i + 1].startswith('-W'):
        i += 1
    elif not value.startswith('-W'):
        hid_cmd.append(value)
    i += 1
hid_cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
            '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier', '-mgeneral-regs-only',
            '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-DNATIVE_HID_SOURCE_API=1']
(HID_OUT / 'NativeHidInput.command.json').write_text(json.dumps(hid_cmd, indent=2) + '\n')
run(hid_cmd, cwd=r['directory'])
hid_abi_path = Path(__file__).resolve().with_name(f'hid-device-{BUILD}.json')
hid_abi = json.loads(hid_abi_path.read_text())
require(hid_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'HID fixture of the same collection')
hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi['slots']]
hid_pure = {i for i, (t, _) in enumerate(hid_slots) if t == PURE_TARGET}
hid_bindings = {n: int(v, 16) + slide for n, v in hid_abi['bindings'].items()}
by_diversity = {}
for i, (_, d) in enumerate(hid_slots):
    by_diversity.setdefault(d, []).append(i)
hid_raw = (HID_OUT / 'NativeHidInput.o').read_bytes()
hid_found = object_symbols(hid_raw)
hid_vtables = [n for n, _, k in hid_found if n.startswith('__ZTV') and k != 1 and '9MetaClassE' not in n]
slot_of = {}
# An original method in the owned vtable is bound to the original entry of that slot (a base-class override signs with the discriminator
# of the introducing IOService declaration, so its own name does not identify the slot); any other import by the slot whose discriminator
# its name has.
for vt_name in hid_vtables:
    for i, entry in enumerate(object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))):
        if entry and '11IOHIDDevice' in entry[0]:
            require(slot_of.setdefault(entry[0], i) == i, f'{entry[0]}: one slot in every owned vtable')
for name in sorted({n for n, _, k in hid_found if k == 1 and '11IOHIDDevice' in n} - set(hid_bindings)):
    if name in slot_of:
        slot = slot_of[name]
    else:
        matches = by_diversity.get(discriminator(name[1:]), [])
        require(len(matches) == 1, f'{name}: one original IOHIDDevice slot with its discriminator')
        slot = matches[0]
    require(slot not in hid_pure, f'{name}: not an abstract original slot')
    hid_bindings[name] = hid_slots[slot][0] + slide
for vt_name in hid_vtables:
    entries = object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))
    require(all(entries), f'{vt_name}: at least the {len(hid_slots)} IOHIDDevice entries')
    for i, (name, word) in enumerate(entries):
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == hid_slots[i][1],
                f'{vt_name} slot {i} ({name}) signed with the original diversity {hid_slots[i][1]:#x}')
        if '11IOHIDDevice' in name:
            require(hid_bindings.get(name) == hid_slots[i][0] + slide, f'{vt_name} slot {i} ({name}) is the original entry')
HID_DATA = {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'}
hid_text, hid_addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(hid_bindings.items()):
    if name in HID_DATA:
        hid_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        hid_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        hid_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(HID_OUT / 'hid-bindings.S').write_text(hid_text)
(HID_OUT / 'hid-addresses.S').write_text(hid_addresses)
for stem in ('hid-bindings', 'hid-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', HID_OUT / (stem + '.S'), '-o', HID_OUT / (stem + '.o')])
hid_late = HID_OUT / 'NativeHidInput.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeHidInput.cpp',
     HID_OUT / 'NativeHidInput.o', hid_late])
touch_sources = {stem: sorted(ROOT.glob(f'kits/*/{stem}.cpp')) for stem in ('Gts8TouchProbe', 'HidInputProbe27')}
for stem, found in touch_sources.items():
    require(len(found) == 1, f'Expected one device package with {stem}.cpp, found {found}')
compile_cpp(touch_sources['Gts8TouchProbe'][0], HID_OUT / 'Gts8TouchProbe.o',
            ('-mgeneral-regs-only', '-DGTS8_TOUCH_MACOS=1', '-Wno-missing-designated-field-initializers', '-Wno-missing-field-initializers',
             '-Wno-deprecated-anon-enum-enum-conversion',
             '-I', str(touch_sources['Gts8TouchProbe'][0].parent)))
compile_cpp(touch_sources['HidInputProbe27'][0], HID_OUT / 'HidInputProbe27.o')
hid_objects = [hid_late, HID_OUT / 'hid-bindings.o', HID_OUT / 'hid-addresses.o', HID_OUT / 'Gts8TouchProbe.o', HID_OUT / 'HidInputProbe27.o']
print(f'HID: {len(hid_bindings)} original IOHIDDevice bindings, vtables {hid_vtables} match the original diversities')

# Bluetooth (bluetooth=1): the board probe (Gts8BluetoothProbe.cpp: QCA6490 power, QUP wrapper 2 SE5 UART, firmware from the payload
# addon, the board's address, the radio IOService) over UniXNU/QcaBluetooth at its pin (not a UniXNU submodule: QCA_BLUETOOTH_DIR, the
# device's drivers/QcaBluetooth, or a clone under .cache): qbt_core.c, qbt_geni.c, the Linux btqca.c its tools/prepare-linux.py stages
# (hash-locked), qbt_tty.c (macOS's front end: the serial device /dev/cu.BLTH bluetoothd's H4 transport opens; iPadOS would take
# qbt_transport.c) and, in place of qbt_linux.c, Gts8QbtBoot.c (the same adapter with a WCN6855 start). The C sources take the
# kernel's C flags (bsd_init.o).
BT_OUT = OUT / 'bluetooth'
BT_OUT.mkdir(exist_ok=True)
QBT_PIN = 'a47409377c4f'
bt_component = Path(os.environ['QCA_BLUETOOTH_DIR']) if os.environ.get('QCA_BLUETOOTH_DIR') else next(
    (d / 'drivers/QcaBluetooth' for d in _device_roots if (d / 'drivers/QcaBluetooth/include/qbt.h').is_file()), ROOT / f'.cache/QcaBluetooth-{QBT_PIN}')
if not (bt_component / 'include/qbt.h').is_file():
    subprocess.run(['git', 'clone', '-q', 'https://github.com/UniXNU/QcaBluetooth.git', str(bt_component)], check=True)
    subprocess.run(['git', '-C', str(bt_component), 'checkout', '-q', QBT_PIN], check=True)
bt_head = subprocess.run(['git', '-C', str(bt_component), 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
require(bt_head.startswith(QBT_PIN), f'QcaBluetooth {bt_component} is {bt_head}, not the pin {QBT_PIN}')
subprocess.run([sys.executable, str(bt_component / 'tools/prepare-linux.py')], check=True)
bt_sources = {stem: sorted(ROOT.glob(f'kits/*/{stem}')) for stem in ('Gts8BluetoothProbe.cpp', 'Gts8QbtBoot.c', 'Gts8QbtBoot.h')}
for stem, found in bt_sources.items():
    require(len(found) == 1, f'Expected one device package with {stem}, found {found}')
bt_board = bt_sources['Gts8BluetoothProbe.cpp'][0].parent
bt_includes = [x for d in (bt_component / 'include', bt_component / 'src', bt_component / 'shim', bt_component / 'out/linux', bt_board)
               for x in ('-I', str(d))]
bt_c = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json').read_text().strip().rstrip(','))


def compile_c(src, dst, extra=()):
    cmd, args, i = [], bt_c['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == bt_c['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            cmd.append(value)
        i += 1
    # The locked Linux and component sources are built as they are: no warnings as errors.
    run(cmd + ['-w', *extra], cwd=bt_c['directory'])


bt_c_sources = [bt_component / 'src/qbt_core.c', bt_component / 'src/qbt_geni.c', bt_component / 'out/linux/btqca.c',
                bt_component / 'src/qbt_tty.c', bt_sources['Gts8QbtBoot.c'][0]]
bt_objects = []
for source in bt_c_sources:
    compile_c(source, BT_OUT / (source.stem + '.o'), bt_includes)
    bt_objects.append(BT_OUT / (source.stem + '.o'))
compile_cpp(bt_sources['Gts8BluetoothProbe.cpp'][0], BT_OUT / 'Gts8BluetoothProbe.o',
            ('-mgeneral-regs-only', '-Wno-missing-designated-field-initializers', '-Wno-missing-field-initializers',
             '-Wno-deprecated-anon-enum-enum-conversion', *bt_includes))
bt_objects.append(BT_OUT / 'Gts8BluetoothProbe.o')
print(f'Bluetooth: QcaBluetooth {bt_head[:12]} from {bt_component}, {len(bt_objects)} objects')

# USB-C host (gts8-usb=1): package/Gts8UsbHost.cpp, Gts8UsbXhci a subclass of the original AppleUSBXHCI of this collection
# (usb-xhci-<build>.json, copied from UniXNU-sheng: sheng's QcomDwc3 host section without the device role). Every vtable entry must be
# signed with the original diversity; every slot the original overrides below IOService's end must reach the original override; every
# AppleUSBXHCI import is bound to the collection's address. package/QcomRpmh.c (sheng) votes a USB rail that reads off.
USB_OUT = OUT / 'usb-host'
USB_OUT.mkdir(exist_ok=True)
xhci_abi_path = Path(__file__).resolve().with_name(f'usb-xhci-{BUILD}.json')
xhci_abi = json.loads(xhci_abi_path.read_text())
require(xhci_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'xHCI fixture of the same collection')
xhci_slots = [(int(t, 16), int(d, 16)) for t, d in xhci_abi['slots']]
xhci_methods = {int(k): v for k, v in xhci_abi['methods'].items()}
xhci_names = {int(k): v for k, v in xhci_abi['macros'].items()}
xhci_header = """// Generated from the reviewed AppleUSBXHCI fixture; opaque private storage only.
#pragma once
#include <IOKit/IOService.h>
"""
for slot, macro in xhci_names.items():
    xhci_header += f'#define {macro} {xhci_methods[slot]["name"]}\n'
xhci_header += f"""class AppleUSBXHCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXHCI)
 unsigned char originalPrivate[{xhci_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool didTerminate(IOService *,IOOptionBits,bool *) override;
 void systemWillShutdown(IOOptionBits) override;
 void registerService(IOOptionBits options=0) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool open(IOService *,IOOptionBits options=0,void *arg=nullptr) override;
 void close(IOService *,IOOptionBits options=0) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool terminate(IOOptionBits options=0) override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 bool attach(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn message(UInt32,IOService *,void *arg=nullptr) override;
 void PMstop() override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
"""
XHCI_BASE = xhci_abi.get('base_slots', 168)
for i in range(XHCI_BASE, len(xhci_slots)):
    m = xhci_methods[i]
    xhci_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]});\n'
xhci_header += f'}};\nstatic_assert(sizeof(AppleUSBXHCI)=={xhci_abi["instance_size"]},"Original controller instance size");\n'
(USB_OUT / 'OriginalUsbXhciABI.h').write_text(xhci_header)
usb_sources = {stem: sorted(ROOT.glob(f'kits/*/{stem}')) for stem in ('Gts8UsbHost.cpp', 'QcomRpmh.c', 'QcomRpmh.h')}
for stem, found in usb_sources.items():
    require(len(found) == 1, f'Expected one device package with {stem}, found {found}')
usb_board = usb_sources['Gts8UsbHost.cpp'][0].parent
compile_c(usb_sources['QcomRpmh.c'][0], USB_OUT / 'QcomRpmh.o', ('-I', str(usb_board)))
compile_cpp(usb_sources['Gts8UsbHost.cpp'][0], USB_OUT / 'Gts8UsbHost.o', ('-I', str(USB_OUT), '-I', str(usb_board), '-mgeneral-regs-only'))
usb_raw = (USB_OUT / 'Gts8UsbHost.o').read_bytes()
usb_found = object_symbols(usb_raw)
xhci_bindings = {n: int(v, 16) + slide for n, v in xhci_abi['bindings'].items()}
xhci_vt = '__ZTV11Gts8UsbXhci'
xhci_entries = object_vtable(usb_raw, usb_found, xhci_vt, len(xhci_slots))
require(all(xhci_entries), f'{xhci_vt}: at least the {len(xhci_slots)} AppleUSBXHCI entries')
for i, (name, word) in enumerate(xhci_entries):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == xhci_slots[i][1],
            f'{xhci_vt} slot {i} ({name}) signed with the original diversity {xhci_slots[i][1]:#x}')
    if '12AppleUSBXHCI' in name:
        require(xhci_bindings.setdefault(name, xhci_slots[i][0] + slide) == xhci_slots[i][0] + slide, f'{name}: one original address')
    elif not name.startswith(('__ZN11Gts8UsbXhci', '__ZNK11Gts8UsbXhci')):
        require(i < XHCI_BASE, f'{xhci_vt} slot {i} ({name}) is inherited from IOService')
# Targets below the kernel's text are the original's overrides in its kexts: the subclass must reach them, not IOService's.
kernel_text = range(*(int(x, 16) for x in xhci_abi['kernel_text']))
for i in sorted(i for i, (t, _) in enumerate(xhci_slots[:XHCI_BASE]) if t not in kernel_text and i not in (0, 1, 7)):
    require('12AppleUSBXHCI' in xhci_entries[i][0] or 'Gts8UsbXhci' in xhci_entries[i][0],
            f'{xhci_vt} slot {i} ({xhci_entries[i][0]}) reaches the original override')
xhci_slot_by_diversity = {d: i for i, (_, d) in enumerate(xhci_slots)}
for name in sorted({n for n, _, k in usb_found if k == 1 and '12AppleUSBXHCI' in n} - set(xhci_bindings)):
    slot = xhci_slot_by_diversity.get(discriminator(name[1:]))
    require(slot is not None, f'{name}: an original concrete AppleUSBXHCI slot')
    xhci_bindings[name] = xhci_slots[slot][0] + slide
USB_DATA = {'__ZN12AppleUSBXHCI10gMetaClassE', '__ZTV12AppleUSBXHCI'}
usb_text, usb_addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(xhci_bindings.items()):
    if name in USB_DATA:
        usb_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        usb_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        usb_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(USB_OUT / 'usb-bindings.S').write_text(usb_text)
(USB_OUT / 'usb-addresses.S').write_text(usb_addresses)
for stem in ('usb-bindings', 'usb-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', USB_OUT / (stem + '.S'), '-o', USB_OUT / (stem + '.o')])
usb_late = USB_OUT / 'Gts8UsbHost.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_Gts8UsbHost.cpp',
     USB_OUT / 'Gts8UsbHost.o', usb_late])
usb_objects = [usb_late, USB_OUT / 'usb-bindings.o', USB_OUT / 'usb-addresses.o', USB_OUT / 'QcomRpmh.o']
print(f'USB host: {len(xhci_bindings)} original AppleUSBXHCI bindings, {xhci_vt} matches the original {len(xhci_slots)} diversities')

# Panel brightness (gts8-bl, on by default): package/Gts8Backlight.cpp sends DCS 0x51 over DSI0/DSI1 and publishes the
# AppleARMBacklight-conforming service CoreBrightness drives; package/Gts8BacklightSysctl.c is kern.gts8_bright. The service's class
# is registered late (its static initializer leaves __mod_init_func); the late probe starts it (gts8_backlight_start).
BL_OUT = OUT / 'backlight'
BL_OUT.mkdir(exist_ok=True)
bl_sources = {stem: sorted(ROOT.glob(f'kits/*/{stem}')) for stem in ('Gts8Backlight.cpp', 'Gts8BacklightSysctl.c', 'Gts8Keys.cpp')}
for stem, found in bl_sources.items():
    require(len(found) == 1, f'Expected one device package with {stem}, found {found}')
compile_cpp(bl_sources['Gts8Backlight.cpp'][0], BL_OUT / 'Gts8Backlight.o', ('-mgeneral-regs-only',))
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_Gts8Backlight.cpp',
     BL_OUT / 'Gts8Backlight.o', BL_OUT / 'Gts8Backlight.late.o'])
compile_c(bl_sources['Gts8BacklightSysctl.c'][0], BL_OUT / 'Gts8BacklightSysctl.o')
# The hardware buttons (gts8-keys): PMIC PON and GPIO 6 read over SPMI, sent through NativeHidInput's buttons-only device.
compile_cpp(bl_sources['Gts8Keys.cpp'][0], BL_OUT / 'Gts8Keys.o', ('-mgeneral-regs-only',))
bl_objects = [BL_OUT / 'Gts8Backlight.late.o', BL_OUT / 'Gts8BacklightSysctl.o', BL_OUT / 'Gts8Keys.o']

archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, late, OUT / 'original-bindings.o', OUT / 'original-addresses.o', OUT / 'LegacyDisplayProbe27.o',
     OUT / 'LegacyDisplaySupport27.o', gop_late, *eth_objects, *hid_objects, *bt_objects, *usb_objects, *bl_objects])
sources = [ROOT / 'drivers/GopFramebuffer' / name for name in (
    'NativeLegacyDisplay.cpp', 'NativeLegacyRequest.h', 'NativeGOPPresenter.cpp', 'NativeGOPWire.h', 'NativeGpuTrace.h',
    'NativeHalfCodes.h', 'NativeLatchSchedule.h', 'NativeScanReturn.h', 'NativeSnapshotPin.h', 'NativeTimedPresent.h')]
sources += [source, ROOT / 'scripts' / ABI_PATH.name, eth_source, eth_abi_path]
sources += [hid_device_source, hid_abi_path, *touch_sources['Gts8TouchProbe'], *touch_sources['HidInputProbe27']]
sources += [*bt_sources['Gts8BluetoothProbe.cpp'], *bt_sources['Gts8QbtBoot.c'], *bt_sources['Gts8QbtBoot.h'], *bt_c_sources[:4]]
sources += [*usb_sources['Gts8UsbHost.cpp'], *usb_sources['QcomRpmh.c'], *usb_sources['QcomRpmh.h'], xhci_abi_path]
sources += [*bl_sources['Gts8Backlight.cpp'], *bl_sources['Gts8BacklightSysctl.c'], *bl_sources['Gts8Keys.cpp']]


def source_name(path):
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={source_name(p): sha(p) for p in sources}, generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    kernelcache_sha256=abi['kernelcache_sha256'], compiled_object_sha256=sha(obj), archive_sha256=sha(archive),
    bindings={n: hex(v) for n, v in bindings.items()}, virtual_entries=len(slots), owned_entries=owned,
    inherited_native_entries=native, original_bindings='fixed-collection-addresses', original_instructions_modified=False), indent=2) + '\n')
print(f'Built the owned Legacy backend on the {BUILD} class: {len(owned)} owned, {len(native)} native, {len(bindings)} original bindings')
