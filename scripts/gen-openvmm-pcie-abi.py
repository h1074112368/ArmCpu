#!/usr/bin/env python3
"""Write the fixture of the IOPCIFamily kext that build-openvmm-pcie.py binds the kernel's PCIe driver to.

    gen-openvmm-pcie-abi.py --kernelcache KC --build 26C5035r

Everything comes from the collection: each class's vtable (targets and PAC diversities) from its chained fixups,
the instance sizes from the classes' OSMetaClass constructors, the symbol addresses from the kext's symbol table
(before the collection slide, as gen-board-abi.py records them).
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
ENTRY = 'com.apple.iokit.IOPCIFamily'
CLASSES = ('IOPCIHostBridge', 'IOPCIMessagedInterruptController')
CODE_SECTIONS = ('__text', '__text_startup', '__stub_helper')


class Collection:
    """A decompressed kernel collection: its fixups, the family's symbols and the symbol sites of every entry."""

    def __init__(self, path):
        self.raw = path.read_bytes()
        self.sha256 = hashlib.sha256(self.raw).hexdigest()
        self.cache = Image(self.raw)
        self.slide = NATIVE_LINK_ADDRESS - self.cache.base
        self.fixups = self.cache.fixups()
        self.sites, self.family = {}, {}
        for entry, (_, at) in self.cache.entries.items():
            image = Image(self.raw, at)
            if entry == ENTRY:
                self.image = image
            elif entry == 'com.apple.kernel':
                self.kernel = image
            for address, found in image.symbols().items():
                self.sites.setdefault(address, []).extend(found)
                if entry == ENTRY:
                    self.family[address] = list(found)
        self.symbols = {name: address for address, found in self.family.items() for name in found}
        self.pure = next(address for address, found in self.kernel.symbols().items()
                         if '___cxa_pure_virtual' in found)

    def vtable(self, cls):
        """First entry address and [(target, diversity, names in the family)] of the class's vtable."""
        slots, start = [], self.symbols[f'__ZTV{len(cls)}{cls}'] + 16
        while True:
            site = start + 8 * len(slots)
            pointer = self.fixups.get(site)
            if not pointer or not pointer[1] or (slots and site in self.sites):
                break
            slots.append((pointer[0], pointer[3], self.family.get(pointer[0], [])))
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
        """The family's symbols that are not code."""
        return sorted(name for name, address in self.symbols.items()
                      if (section := self.image.section(address)) is None or section['name'] not in CODE_SECTIONS)

    def personalities(self):
        """The family's IOKit personalities, from the collection's prelink information dictionary (padded XML).."""
        section = next(s for s in self.cache.sections if s['name'] == '__info')
        raw = self.cache.read(section['va'], section['size'])
        info = plistlib.loads(raw[:raw.rindex(b'</plist>') + len(b'</plist>')])
        return next(entry.get('IOKitPersonalities') or {} for entry in info['_PrelinkInfoDictionary']
                    if entry['CFBundleIdentifier'] == ENTRY)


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
               'collection_slide': hex(kc.slide), 'entry': ENTRY, 'pure': hex(kc.pure), 'classes': classes,
               'bindings': {name: hex(address) for name, address in sorted(kc.symbols.items())}, 'data': kc.data()}
    path = HERE / f'openvmm-pcie-{args.build}.json'
    path.write_text(json.dumps(payload, indent=1) + '\n')
    print(f'wrote {path.name}: ' + ', '.join(f'{cls} {len(c["slots"])} slots' for cls, c in classes.items())
          + f', {len(payload["bindings"])} symbols ({len(payload["data"])} data), slide {hex(kc.slide)}')
    for key, item in kc.personalities().items():
        if isinstance(item, dict):
            print('personality', key, {k: hex(v) if isinstance(v, int) else v for k, v in item.items()
                                       if k in ('IOClass', 'IOProviderClass', 'IOPCIClassMatch', 'IOPCIMatch',
                                                'IONameMatch', 'CFBundleIdentifierKernel')})


if __name__ == '__main__':
    main()
