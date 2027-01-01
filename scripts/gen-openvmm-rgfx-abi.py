#!/usr/bin/env python3
"""Write the fixture the reims-graphics Metal accelerator archive (drivers/OpenVmmRgfx) is bound against.

    gen-openvmm-rgfx-abi.py --kernelcache KC --build 26C5035r

Everything comes from the collection: the IOAccelerator vtable (targets and PAC diversities) from IOGraphicsFamily's
chained fixups, its instance size from the OSMetaClass constructor, and the symbol addresses of the entries the archive
imports (IOGraphicsFamily, IOSurface, IOPCIFamily) from their symbol tables (before the collection slide, as
gen-openvmm-pcie-abi.py records them).
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import struct
import sys

HERE = Path(__file__).resolve().parent
UNIXNU = Path(os.environ.get('UNIXNU_ROOT', HERE.parent.parent / 'UniXNU'))
sys.path.insert(0, str(UNIXNU / 'kits/XnuPrelink'))
from kc_image import Image  # noqa: E402

NATIVE_LINK_ADDRESS = 0xfffffff007004000
ENTRIES = ('com.apple.iokit.IOGraphicsFamily', 'com.apple.iokit.IOSurface', 'com.apple.iokit.IOPCIFamily')
CLASS_ENTRY = 'com.apple.iokit.IOGraphicsFamily'
CLASSES = ('IOAccelerator',)
CODE_SECTIONS = ('__text', '__text_startup', '__stub_helper')


class Collection:
    """A decompressed kernel collection: its fixups, the entries' symbols and the symbol sites of every entry."""

    def __init__(self, path):
        self.raw = path.read_bytes()
        self.sha256 = hashlib.sha256(self.raw).hexdigest()
        self.cache = Image(self.raw)
        self.slide = NATIVE_LINK_ADDRESS - self.cache.base
        self.fixups = self.cache.fixups()
        self.images, self.entry_symbols = {}, {}
        self.sites = {}
        for entry, (_, at) in self.cache.entries.items():
            image = Image(self.raw, at)
            self.images[entry] = image
            symbols = {}
            for address, found in image.symbols().items():
                for name in found:
                    symbols[name] = address
                self.sites.setdefault(address, []).extend(found)
            self.entry_symbols[entry] = symbols
        self.image = self.images[CLASS_ENTRY]
        self.kernel = self.images['com.apple.kernel']
        self.symbols = {}
        for entry in ENTRIES:
            for name, address in self.entry_symbols[entry].items():
                self.symbols.setdefault(name, address)
        self.pure = next(address for address, found in self.kernel.symbols().items()
                         if '___cxa_pure_virtual' in found)

    def vtable(self, cls):
        """First entry address and [(target, diversity, names)] of the class's vtable."""
        slots, start = [], self.symbols[f'__ZTV{len(cls)}{cls}'] + 16
        while True:
            site = start + 8 * len(slots)
            pointer = self.fixups.get(site)
            if not pointer or not pointer[1] or (slots and site in self.sites):
                break
            slots.append((pointer[0], pointer[3], self.sites.get(pointer[0], [])))
        return start, slots

    def instance_size(self, cls):
        """The size the class's OSMetaClass constructor passes (movz w3, #imm before OSMetaClass::OSMetaClass)."""
        code = self.image.read(self.symbols[f'__ZN{len(cls)}{cls}9MetaClassC2Ev'], 128)
        for i in range(0, len(code), 4):
            word = struct.unpack_from('<I', code, i)[0]
            if word & 0xffe0001f == 0x52800003:
                return (word >> 5) & 0xffff
        raise SystemExit(f'{cls}: no instance size')

    def data(self):
        """The entries' symbols that are not code."""
        out = set()
        for entry in ENTRIES:
            image = self.images[entry]
            for name, address in self.entry_symbols[entry].items():
                section = image.section(address)
                if section is None or section['name'] not in CODE_SECTIONS:
                    out.add(name)
        return sorted(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--kernelcache', type=Path, required=True)
    parser.add_argument('--build', required=True)
    args = parser.parse_args()
    kc = Collection(args.kernelcache)
    classes = {cls: {'vtable': hex(start), 'instance_size': hex(kc.instance_size(cls)),
                     'slots': [[hex(t), hex(d), n] for t, d, n in slots]}
               for cls in CLASSES for start, slots in (kc.vtable(cls),)}
    payload = {'abi': 'macos', 'build': args.build, 'kernelcache_sha256': kc.sha256,
               'collection_slide': hex(kc.slide), 'entries': list(ENTRIES), 'class_entry': CLASS_ENTRY,
               'pure': hex(kc.pure), 'classes': classes,
               'bindings': {name: hex(address) for name, address in sorted(kc.symbols.items())}, 'data': kc.data()}
    path = HERE / f'openvmm-rgfx-{args.build}.json'
    path.write_text(json.dumps(payload, indent=1) + '\n')
    print(f'wrote {path.name}: ' + ', '.join(f'{cls} {len(c["slots"])} slots' for cls, c in classes.items())
          + f', {len(payload["bindings"])} symbols ({len(payload["data"])} data), slide {hex(kc.slide)}')


if __name__ == '__main__':
    main()
