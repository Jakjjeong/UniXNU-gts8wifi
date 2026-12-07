"""Bind an object's subclasses of a prelinked family to the collection that holds it: every vtable entry must carry the original slot's
pointer-authentication diversity, every inherited family method is bound to the original entry of its slot, every other family import to the
fixture's address. The method is build-gop-legacy-display-27.py's for en0 (IONetworkingFamily); here for build-gts8-audio.py and the host
check (check-gts8-speakers.py)."""
import struct


def require(value, why):
    if not value:
        raise SystemExit(why)


def read_object(raw):
    """Symbols [(name, address, type)] and authenticated pointers {address: (symbol, word)} of an arm64e relocatable object."""
    magic, cpu, _, _, count = struct.unpack_from('<5I', raw)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    at, sections, table = 32, [], None
    for _ in range(count):
        command, size = struct.unpack_from('<2I', raw, at)
        if command == 0x19:
            for i in range(struct.unpack_from('<I', raw, at + 64)[0]):
                s = at + 72 + 80 * i
                sections.append(struct.unpack_from('<QQI', raw, s + 32) + struct.unpack_from('<2I', raw, s + 56))
        elif command == 2:
            table = at
        at += size
    symoff, nsyms, stroff, _ = struct.unpack_from('<4I', raw, table + 8)
    symbols = []
    for i in range(nsyms):
        name, kind, _, _, value = struct.unpack_from('<IBBHQ', raw, symoff + 16 * i)
        symbols.append((raw[stroff + name:raw.index(b'\0', stroff + name)].decode(), value, kind))
    pointers = {}
    for va, _, fileoff, reloff, nreloc in sections:
        for i in range(nreloc):
            offset, bits = struct.unpack_from('<2I', raw, reloff + 8 * i)
            if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:      # extern, 8 bytes, ARM64_RELOC_AUTHENTICATED_POINTER
                pointers[va + offset] = (symbols[bits & 0xffffff][0], struct.unpack_from('<Q', raw, fileoff + offset)[0])
    return symbols, pointers


def bind(raw, subclasses, abi):
    """{family symbol: address in the native link} for every family symbol the object needs. subclasses: {class: family base class}."""
    symbols, pointers = read_object(raw)
    slide, pure = int(abi['collection_slide'], 16), int(abi['pure_target'], 16)
    family = tuple(f'{p}{len(c)}{c}' for c in abi['classes'] for p in ('__ZN', '__ZNK', '__ZTV'))
    bindings = {n: int(v, 16) + slide for n, v in abi['bindings'].items()}
    inherited = set()
    for cls, base in subclasses.items():
        slots = [(int(t, 16), int(d, 16)) for t, d in abi['classes'][base]['slots']]
        vtable = f'__ZTV{len(cls)}{cls}'
        start = next(va for n, va, k in symbols if n == vtable and k != 1) + 16
        entries = [pointers.get(start + 8 * i) for i in range(len(slots) + 1)]
        require(all(entries[:-1]) and not entries[-1], f'{vtable}: exactly the {len(slots)} entries of {base}')
        own, overrides = (f'__ZN{len(cls)}{cls}', f'__ZNK{len(cls)}{cls}'), {}
        for i, (name, word) in enumerate(entries[:-1]):
            target, diversity = slots[i]
            require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and word >> 32 & 0xffff == diversity,
                    f'{vtable} slot {i} ({name}) signed with the original diversity {diversity:#x}')
            if name.startswith(own):
                overrides[name[len(own[0]) if name.startswith(own[0]) else len(own[1]):]] = target
            elif name.startswith(family):
                require(target != pure, f'{vtable} slot {i}: the abstract original method is implemented')
                require(bindings.setdefault(name, target + slide) == target + slide, f'{vtable} slot {i} ({name}) is the original entry')
                inherited.add(name)
            else:
                require(i < abi['base_slots'], f'{vtable} slot {i} ({name}) is one of IOService')
        prefix = (f'__ZN{len(base)}{base}', f'__ZNK{len(base)}{base}')
        for name, _, kind in symbols:                 # qualified calls of a base method the subclass overrides
            tail = next((name[len(p):] for p in prefix if name.startswith(p)), None)
            if kind == 1 and tail in overrides and overrides[tail] != pure:
                bindings.setdefault(name, overrides[tail] + slide)
    needed = inherited | {n for n, _, k in symbols if k == 1 and n.startswith(family)}
    missing = sorted(needed - set(bindings))
    require(not missing, 'Family imports without an address in the collection: ' + ', '.join(missing))
    return {n: bindings[n] for n in sorted(needed)}


PROBE = '''// Generated: an empty subclass of each family class the device only creates and calls, so that the compiler writes out its vtable.
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic ignored "-Wextra"
#pragma clang diagnostic ignored "-W#warnings"
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#include "Gts8IOAudio.h"
#define PROBE(base) class Probe##base : public base {OSDeclareDefaultStructors(Probe##base)}; OSDefineMetaClassAndStructors(Probe##base, base)
'''


def probe_source(abi):
    return PROBE + ''.join(f'PROBE({c})\n' for c, v in abi['classes'].items() if 'diversities' in v)


def check_called(raw, abi):
    """Calls go by slot number: each class of probe_source must have exactly the collection's slots, each with its diversity."""
    symbols, pointers = read_object(raw)
    for base in (c for c, v in abi['classes'].items() if 'diversities' in v):
        cls, want = 'Probe' + base, [int(d, 16) for d in abi['classes'][base]['diversities']]
        start = next(va for n, va, k in symbols if n == f'__ZTV{len(cls)}{cls}' and k != 1) + 16
        entries = [pointers.get(start + 8 * i) for i in range(len(want) + 1)]
        require(all(entries[:-1]) and not entries[-1], f'{base}: the headers give exactly its {len(want)} slots')
        for i, (name, word) in enumerate(entries[:-1]):
            require(word >> 32 & 0xffff == want[i], f'{base} slot {i} ({name}) has the original diversity {want[i]:#x}')


def assembly(bindings):
    """(stubs, absolute addresses): functions are reached through stubs in kernel text, data by its address."""
    text, addresses = '.text\n.p2align 2\n', ''
    for name, va in bindings.items():
        if name.endswith('10gMetaClassE') or name.startswith('__ZTV'):
            addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    return text, addresses
