#!/usr/bin/env python3
"""Build the PCIe root bus driver of the OpenVMM guest as a late archive.

drivers/OpenVmmPcie/OpenVmmPcie.cpp of the device checkout derives from the IOPCIFamily classes of the kernel
collection through the copy of Apple's public IOPCIFamily headers next to it, compiled with the kernel's own driver
flags (IOPlatformExpert's compile record). The class constructors leave __mod_init_func; package/SourceStorage.cpp
runs them once IOPCIFamily is loaded. The family's functions are reached through owned stubs in kernel text (a
vtable signs and moves them like any native code) whose branches land on the original entries; its data symbols (the
base vtables and metaclasses) through GOT entries, which keep their absolute value. Original targets are fixed
collection addresses; XnuPrelink recomputes the BTI/B adapter displacement after placing native text.
openvmm-pcie-<build>.json (gen-openvmm-pcie-abi.py) holds them together with the vtables and their diversities,
which the compiled classes are checked against. configs/sheng_macos_4k_defconfig force-loads the archive.
"""
import json
import os
from pathlib import Path
import struct
import subprocess

from kernel_target import ARCH, IOS_VERSION, TRIPLE, check_object

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '26C5035r'
ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or ROOT)
OUT = ROOT / 'build/openvmm-pcie'
SRC = DEVICE / 'drivers/OpenVmmPcie'
FIXTURE = Path(__file__).resolve().with_name(f'openvmm-pcie-{BUILD}.json')
CLASSES = {'OpenVmmPcie': 'IOPCIHostBridge', 'OpenVmmPcieMSI': 'IOPCIMessagedInterruptController'}
GOT_LOAD = (5, 6)   # ARM64_RELOC_GOT_LOAD_PAGE21, ARM64_RELOC_GOT_LOAD_PAGEOFF12
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27':
    raise SystemExit('The collection classes are those of the arm64e macOS 27 kernel')
OUT.mkdir(parents=True, exist_ok=True)
abi = json.loads((FIXTURE if FIXTURE.is_file() else DEVICE / 'scripts' / FIXTURE.name).read_text())
slide = int(abi['collection_slide'], 16)


def require(condition, why):
    if not condition:
        raise SystemExit(why)


def run(cmd, **kw):
    return subprocess.check_output([str(part) for part in cmd], text=True, timeout=300, **kw)


# The driver, with the command IOPlatformExpert was compiled with and the warnings of the other archive builders.
record = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
                    .read_text().strip().rstrip(','))
obj, late, archive = (OUT / name for name in ('OpenVmmPcie.o', 'OpenVmmPcie.late.o', 'libOpenVmmPcie.late.a'))
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path']).strip()
cmd, args, i = [], record['arguments'], 0
while i < len(args):
    value = args[i]
    if value == record['file']:
        cmd.append(SRC / 'OpenVmmPcie.cpp')
    elif value == '-o':
        cmd += ['-o', obj]
        i += 1
    elif value in ('-MF', '-MT', '-MJ'):
        i += 1
    elif value == '-Xclang' and args[i + 1].startswith('-W'):
        i += 1
    elif not value.startswith('-W'):
        cmd.append(value)
    i += 1
cmd += ['-Os', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
        '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
        '-Wno-deprecated-declarations', '-Wno-unavailable-declarations', '-Wno-documentation',
        '-Wno-inconsistent-missing-override', '-Wno-shadow-field',   # Apple's public headers
        '-Wno-expansion-to-defined',   # IOPCIBridge.h's macro: only the Linux clang warns under -Wextra
        '-I', ROOT / '.cache/xnu-work/osfmk', '-I', SRC / 'abi',
        # The kernel's own headers come first; the SDK's are only what its record (-nostdlibinc) leaves out
        # (TargetConditionals.h of the public family headers).
        '-idirafter', f'{sdk}/usr/include']
(OUT / 'compile-command.json').write_text(json.dumps([str(part) for part in cmd], indent=2) + '\n')
result = subprocess.run([str(part) for part in cmd], cwd=record['directory'], text=True, capture_output=True, timeout=300)
(OUT / 'compile.log').write_text(result.stdout + result.stderr)
require(not result.returncode, result.stdout[-6000:] + result.stderr[-3000:])
check_object(obj.read_bytes(), 'OpenVmmPcie')
raw = obj.read_bytes()


def image(data):
    """Symbols [(name, value, kind)] and sections [(va, fileoff, reloc offset, reloc count)] of a relocatable object."""
    magic, _, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf, 'arm64 Mach-O object')
    commands, offset = [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset))
        offset += size
    at = next(at for command, at in commands if command == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, at + 8)
    symbols = []
    for index in range(count):
        ix, kind, _, _, value = struct.unpack_from('<IBBHQ', data, sy + index * 16)
        name = data[strings + ix:data.index(b'\0', strings + ix)]
        symbols.append((name.decode('latin-1'), value, kind))   # debug entries may hold bytes
    sections = []
    for command, at in commands:
        if command != 0x19:
            continue
        for index in range(struct.unpack_from('<I', data, at + 64)[0]):
            s = at + 72 + 80 * index
            va, _, fileoff = struct.unpack_from('<QQI', data, s + 32)
            sections.append((va, fileoff, *struct.unpack_from('<2I', data, s + 56)))
    return symbols, sections


def authenticated(symbols, sections):
    """{va: (symbol, addend)} of the signed pointers (ARM64_RELOC_AUTHENTICATED_POINTER)."""
    found = {}
    for va, fileoff, at, count in sections:
        for index in range(count):
            address, bits = struct.unpack_from('<2I', raw, at + index * 8)
            if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                found[va + address] = (symbols[bits & 0xffffff][0],
                                       struct.unpack_from('<Q', raw, fileoff + address)[0])
    return found


symbols, sections = image(raw)
signed = authenticated(symbols, sections)
defined = {name: value for name, value, kind in symbols if kind & 0x0e and not kind & 0xe0}
undefined = {name for name, _, kind in symbols if not kind & 0xee and name}

# Every slot of an owned vtable is signed as the original class signs it, and keeps the original entry unless the
# owned class overrides it; an abstract original slot must be overridden.
pure = int(abi['pure'], 16)
for own, base in CLASSES.items():
    spec = abi['classes'][base]
    mine = []
    while defined[f'__ZTV{len(own)}{own}'] + 16 + 8 * len(mine) in signed:
        mine.append(signed[defined[f'__ZTV{len(own)}{own}'] + 16 + 8 * len(mine)])
    require(len(mine) == len(spec['slots']), f'{own}: {len(mine)} vtable entries, {base} has {len(spec["slots"])}')
    for index, ((name, word), (target, diversity, names)) in enumerate(zip(mine, spec['slots'])):
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and word >> 32 & 0xffff == int(diversity, 16),
                f'{own} slot {index} ({name}) is not signed as {base} signs slot {index} (diversity {diversity})')
        if own in name:
            continue
        require(int(target, 16) != pure, f'{own} slot {index}: an abstract slot of {base} is not overridden')
        if names:   # an entry of the family itself; the slots below belong to the kernel's classes
            require(name in names, f'{own} slot {index}: {name} is not the original entry of {base} slot {index} '
                    f'({", ".join(names[:2])})')

# The family's symbols the object imports, bound to their addresses in the collection.
bound = {name: int(value, 16) + slide for name, value in abi['bindings'].items()}
imports = {name for name, value, kind in symbols if not kind & 0xee and name and name in bound}
left = {name for name in undefined if 'IOPCI' in name or 'IOAGPDevice' in name} - imports
require(not left, 'Original-class imports the fixture does not have: ' + ', '.join(sorted(left)))
got = set()
for _, _, at, count in sections:
    for index in range(count):
        _, bits = struct.unpack_from('<2I', raw, at + index * 8)
        if bits >> 27 & 1 and bits >> 28 in GOT_LOAD:
            got.add(symbols[bits & 0xffffff][0])
text, addresses = '.text\n.p2align 2\n', ''
for name in sorted(imports):
    if name in got:
        # Reached through a GOT entry: a plain pointer that the emitter does not move.
        addresses += f'.globl {name}\n.set {name}, {bound[name]:#x}\n'
    else:
        # The absolute target lives in the other object, so the branch stays a relocation the linker resolves.
        addresses += f'.globl {name}.original\n.set {name}.original, {bound[name]:#x}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
require(imports & set(abi['data']) == got & imports, 'GOT references do not match the fixture data symbols: '
        + ', '.join(sorted((imports & set(abi['data'])) ^ (got & imports))))
(OUT / 'bindings.S').write_text(text)
(OUT / 'addresses.S').write_text(addresses)
for stem in ('bindings', 'addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / f'{stem}.S', '-o', OUT / f'{stem}.o'])
llvm = Path(os.environ.get('UNIXNU_LLVM_BIN') or (run(['brew', '--prefix', 'llvm']).strip() + '/bin'))
subprocess.run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                '--globalize-symbol=__GLOBAL__sub_I_OpenVmmPcie.cpp', obj, late], check=True)
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, late, OUT / 'bindings.o', OUT / 'addresses.o'])
print(f'{archive.name}: {len(imports)} original symbols ({len(got & imports)} data), '
      + ', '.join(f'{own} {len(abi["classes"][base]["slots"])} slots' for own, base in CLASSES.items()))
