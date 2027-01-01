/* Included first in every OpenVmmRgfx translation unit (build-openvmm-rgfx.py's -include), as drivers/OpenVmmPcie/
 * OpenVmmPcie.cpp does before <IOKit/pci/IOPCIPrivate.h>: the family's public headers annotate declarations for
 * platforms (bridgeos) that the kernel's bundled Availability.h has no table for; the declarations are the same
 * without the annotations, and the SDK's <os/availability.h> only adds Swift ones on top of the same macros. */
#ifndef RGFX_KERNEL_PREFIX_H
#define RGFX_KERNEL_PREFIX_H
#include <Availability.h>
#define __OS_AVAILABILITY__
#undef API_DEPRECATED_WITH_REPLACEMENT
#define API_DEPRECATED_WITH_REPLACEMENT(...)
#endif
