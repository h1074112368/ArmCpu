/* IOAccelerator: the base class IOGraphicsFamily defines in the kernel collection (macOS 27.3 26C5035r).
 * Same shape as the original: an abstract IOService of 136 bytes with no overrides beyond the destructors and
 * getMetaClass; drivers/OpenVmmRgfx's build script checks a subclass's vtable against the collection's. */
#ifndef _IOKIT_IOACCELERATOR_H
#define _IOKIT_IOACCELERATOR_H
#include <IOKit/IOService.h>
class IOAccelerator : public IOService {
    OSDeclareAbstractStructors(IOAccelerator)
};
#define kIOAccelIndexKey "IOAccelIndex"
static_assert(sizeof(IOService) == 136 && sizeof(IOAccelerator) == 136, "IOAccelerator extent");
#endif
