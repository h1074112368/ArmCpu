#!/usr/bin/env python3
"""Build the reims-graphics Metal accelerator of the OpenVMM guest as a late archive.

drivers/OpenVmmRgfx/ of the device checkout ports the reims-vgpu guest kext's Metal accelerator (RgfxAccelerator and
its user client, context, lock and shared-texture sources, from steelbrain/reims-vgpu guest/kext/src) together with a
slim ReimsGraphics device core for OpenVmmPcie. The sources are compiled with the kernel's own driver flags
(IOPlatformExpert's compile record). The class constructors leave __mod_init_func; the exported entry points of
OpenVmmRgfx.cpp run them once IOGraphicsFamily is loaded. Collection-kext symbols the objects import (IOGraphicsFamily's
IOAccelerator, IOSurface's private KPI, IOPCIFamily's IOPCIDevice) are reached through owned stubs in kernel text or
GOT entries, as build-openvmm-pcie.py does; openvmm-rgfx-<build>.json (gen-openvmm-rgfx-abi.py) holds the addresses and
the IOAccelerator vtable diversities the compiled class is checked against. configs/sheng_macos_4k_defconfig
force-loads the archive.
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
OUT = ROOT / 'build/openvmm-rgfx'
SRC = DEVICE / 'drivers/OpenVmmRgfx'
FIXTURE = Path(__file__).resolve().with_name(f'openvmm-rgfx-{BUILD}.json')
CLASSES = {'RgfxAccelerator': 'IOAccelerator'}
SOURCES = (os.environ['RGFX_SOURCES'].split(',') if os.environ.get('RGFX_SOURCES') else
           ['OpenVmmRgfx.cpp', 'reims/ReimsGraphics.cpp',
            'reims/RgfxAccelerator.cpp', 'reims/RgfxAcceleratorContexts.cpp', 'reims/RgfxAcceleratorLocks.cpp',
            'reims/RgfxAcceleratorUserClient.cpp', 'reims/RgfxAcceleratorUserClientContexts.cpp',
            'reims/RgfxAcceleratorUserClientWindow.cpp', 'reims/RgfxSharedTextures.cpp'])
# Original-family symbols the objects may import and the fixture must bind.
FAMILY_PREFIXES = ('IOPCI', 'IOAGPDevice', 'IOAccelerator', '_ZN13IOAccelerator', '_ZNK13IOAccelerator', '_ZTV13IOAccelerator',
                   'IOSurface', '_ZN9IOSurface', '_ZNK9IOSurface', '_ZN13IOSurfaceRoot', '_ZNK13IOSurfaceRoot',
                   '_ZN20IOSurfaceDeviceCache', '_ZNK20IOSurfaceDeviceCache')
# Symbols libAdreno740.a already binds for the same collection classes (build-adreno740-accelerator.py force-loaded);
# emitting them again would be a duplicate definition at the kernel link.
ALREADY_BOUND = {'__ZN13IOAcceleratorC2EPK11OSMetaClass', '__ZN13IOAcceleratorD2Ev', '__ZN13IOAccelerator10gMetaClassE',
                 # Bound by libOpenVmmPcie.late.a's addresses.S (build-openvmm-pcie.py), force-loaded in the same kernel.
                 '__ZN11IOPCIDevice9metaClassE'}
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


record = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
                    .read_text().strip().rstrip(','))
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path']).strip()


def compile_command(source: Path, obj: Path):
    cmd, args, i = [], record['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == record['file']:
            cmd.append(source)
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
    cmd += ['-Os', '-Wall', '-Wextra', '-Wno-error', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
            '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
            '-Wno-deprecated-declarations', '-Wno-unavailable-declarations', '-Wno-documentation',
            '-Wno-inconsistent-missing-override', '-Wno-shadow-field',   # Apple's public headers
            '-Wno-expansion-to-defined',   # IOPCIBridge.h's macro: only the Linux clang warns under -Wextra
            '-Wno-unused-function', '-Wno-unused-variable', '-Wno-missing-field-initializers', '-Wno-sign-compare',
            '-include', SRC / 'RgfxKernelPrefix.h',
            '-I', ROOT / '.cache/xnu-work/osfmk', '-I', SRC, '-I', SRC / 'reims', '-I', SRC / 'abi',
            '-I', DEVICE / 'drivers/OpenVmmPcie/abi',
            # The kernel's own headers come first; the SDK's are only what its record (-nostdlibinc) leaves out
            # (TargetConditionals.h of the public family headers).
            '-idirafter', f'{sdk}/usr/include']
    return cmd


def image(data):
    """Symbols [(name, value, kind)], sections [(va, fileoff, reloc offset, reloc count, sectname)] and the mach header."""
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
    sections, names = [], set()
    for command, at in commands:
        if command != 0x19:
            continue
        for index in range(struct.unpack_from('<I', data, at + 64)[0]):
            s = at + 72 + 80 * index
            va, _, fileoff = struct.unpack_from('<QQI', data, s + 32)
            sectname = data[s:s + 16].split(b'\0')[0].decode()
            segname = data[s + 16:s + 32].split(b'\0')[0].decode()
            names.add((segname, sectname))
            sections.append((va, fileoff, *struct.unpack_from('<2I', data, s + 56), sectname))
    return symbols, sections, names


def authenticated(raw, symbols, sections):
    """{va: (symbol, addend)} of the signed pointers (ARM64_RELOC_AUTHENTICATED_POINTER)."""
    found = {}
    for va, fileoff, at, count, _ in sections:
        for index in range(count):
            address, bits = struct.unpack_from('<2I', raw, at + index * 8)
            if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                found[va + address] = (symbols[bits & 0xffffff][0],
                                       struct.unpack_from('<Q', raw, fileoff + address)[0])
    return found


pure = int(abi['pure'], 16)
bound = {name: int(value, 16) + slide for name, value in abi['bindings'].items() if name not in ALREADY_BOUND}
compiled, imports, got, undefined_all, defined = [], set(), set(), set(), {}
init_symbols = []
for rel in SOURCES:
    source = SRC / rel
    stem = Path(rel).stem
    obj, late = OUT / f'{stem}.o', OUT / f'{stem}.late.o'
    cmd = compile_command(source, obj)
    (OUT / f'compile-command-{stem}.json').write_text(json.dumps([str(part) for part in cmd], indent=2) + '\n')
    result = subprocess.run([str(part) for part in cmd], cwd=record['directory'], text=True, capture_output=True, timeout=300)
    (OUT / f'compile-{stem}.log').write_text(result.stdout + result.stderr)
    require(not result.returncode, f'{rel}:\n' + result.stdout[-6000:] + result.stderr[-3000:])
    raw = obj.read_bytes()
    check_object(raw, stem)
    symbols, sections, section_names = image(raw)
    signed = authenticated(raw, symbols, sections)
    defined_here = {name: value for name, value, kind in symbols if kind & 0x0e and not kind & 0xe0}
    defined.update(defined_here)
    undefined = {name for name, _, kind in symbols if not kind & 0xee and name}
    undefined_all |= undefined
    imports |= undefined & set(bound)
    for _, _, at, count, _ in sections:
        for index in range(count):
            _, bits = struct.unpack_from('<2I', raw, at + index * 8)
            if bits >> 27 & 1 and bits >> 28 in GOT_LOAD:
                got.add(symbols[bits & 0xffffff][0])
    for own, base in CLASSES.items():
        vtable = f'__ZTV{len(own)}{own}'
        if vtable not in defined_here:
            continue
        spec = abi['classes'][base]
        mine = []
        while defined_here[vtable] + 16 + 8 * len(mine) in signed:
            mine.append(signed[defined_here[vtable] + 16 + 8 * len(mine)])
        require(len(mine) == len(spec['slots']), f'{own}: {len(mine)} vtable entries, {base} has {len(spec["slots"])}')
        for index, ((name, word), (target, diversity, names)) in enumerate(zip(mine, spec['slots'])):
            require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and word >> 32 & 0xffff == int(diversity, 16),
                    f'{own} slot {index} ({name}) is not signed as {base} signs slot {index} (diversity {diversity})')
            # Every kext-built class holds OSMetaClassBase's reserved stub at slot 16 where the collection's IOAccelerator
            # (built as part of IOGraphicsFamily) holds OSMetaClassBase::Dispatch(IORPC); the subclass's vtable inherits
            # IOService's slot, which is what a real kext subclass has too (ioaccelerator-base-abi: libkern_entries [16]).
            if index == 16 and name == '__ZN15OSMetaClassBase25_RESERVEDOSMetaClassBase3Ev' and names and \
                    '__ZN15OSMetaClassBase8DispatchE5IORPC' in names:
                continue
            if own in name:
                continue
            require(int(target, 16) != pure, f'{own} slot {index}: an abstract slot of {base} is not overridden')
            if names:   # an entry of the family itself; the slots below belong to the kernel's classes
                require(name in names, f'{own} slot {index}: {name} is not the original entry of {base} slot {index} '
                        f'({", ".join(names[:2])})')
    init = sorted(name for name in defined_here if name.startswith('__GLOBAL__sub_I_'))
    init_symbols += init
    objcopy = ['llvm-objcopy']
    if ('__DATA', '__mod_init_func') in section_names:
        objcopy.append('--remove-section=__DATA,__mod_init_func')
    for name in init:
        objcopy.append(f'--globalize-symbol={name}')
    llvm = Path(os.environ.get('UNIXNU_LLVM_BIN') or (run(['brew', '--prefix', 'llvm']).strip() + '/bin'))
    subprocess.run([llvm / 'llvm-objcopy', *objcopy[1:], obj, late], check=True)
    compiled.append((stem, self_init := init))

# The imports must all have a binding, and an imported data symbol must be reached through a GOT entry.
left = {name for name in undefined_all if name.startswith(FAMILY_PREFIXES)} - imports - ALREADY_BOUND
require(not left, 'Original-class imports the fixture does not have: ' + ', '.join(sorted(left)))
require((imports & set(abi['data'])) == (got & imports), 'GOT references do not match the fixture data symbols: '
        + ', '.join(sorted((imports & set(abi['data'])) ^ (got & imports))))
text, addresses = '.text\n.p2align 2\n', ''
for name in sorted(imports):
    if name in got:
        addresses += f'.globl {name}\n.set {name}, {bound[name]:#x}\n'
    else:
        addresses += f'.globl {name}.original\n.set {name}.original, {bound[name]:#x}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(OUT / 'bindings.S').write_text(text)
(OUT / 'addresses.S').write_text(addresses)
(OUT / 'init-symbols.txt').write_text('\n'.join(init_symbols) + '\n')
for stem in ('bindings', 'addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / f'{stem}.S', '-o', OUT / f'{stem}.o'])
archive = OUT / 'libOpenVmmRgfx.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, *[OUT / f'{stem}.late.o' for stem, _ in compiled], OUT / 'bindings.o',
     OUT / 'addresses.o'])
print(f'{archive.name}: {len(compiled)} objects, {len(imports)} original symbols ({len(got & imports)} data), '
      + ', '.join(f'{own} {len(abi["classes"][base]["slots"])} slots' for own, base in CLASSES.items())
      + f', init symbols: {init_symbols or "none"}')
